#include <araviscamera.h>
#include <algorithm>
#include <arv.h>
#include <mutex>
#include <set>
#include <stdexcept>

namespace
{
    void throwIfError( GError* a_error )
    {
        if( a_error )
        {
            std::string message = a_error->message;
            g_clear_error( &a_error );
            throw std::runtime_error( message );
        }
    }

    // Clears an error that only makes a value unknown.
    bool failed( GError*& a_error )
    {
        if( a_error )
        {
            g_clear_error( &a_error );
            return true;
        }

        return false;
    }

    // The result of a call that reports errors in a_error: false if it failed. The error is always cleared, so the
    // next call can be given a_error again (Aravis refuses an error that is already set, and the call is skipped).
    // Not "call && !failed( error )": a false result would leave the error set.
    bool holds( gboolean a_result, GError*& a_error )
    {
        return !failed( a_error ) && a_result;
    }

    // Aravis' device list is one for the process and not thread safe: updating it (getList) and opening a camera by
    // its ID, which reads it, take turns.
    std::mutex& deviceListMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::string text( const char* a_text )
    {
        return a_text ? a_text : "";
    }

    camera_msgs::Visibility visibility( ArvGcVisibility a_visibility )
    {
        switch( a_visibility )
        {
            case ARV_GC_VISIBILITY_EXPERT:
                return camera_msgs::EXPERT;
            case ARV_GC_VISIBILITY_GURU:
                return camera_msgs::GURU;
            default:
                return camera_msgs::BEGINNER;
        }
    }

    // Fills the feature's type, range and value from the node; false if the node is not a feature we show.
    bool describe( ArvGcNode* a_node, camera_msgs::Feature& a_feature, bool a_readValue )
    {
        GError* error = nullptr;
        if( ARV_IS_GC_ENUMERATION( a_node ) )
        {
            auto* enumeration = ARV_GC_ENUMERATION( a_node );
            a_feature.set_type( camera_msgs::ENUMERATION );
            for( const GSList* item = arv_gc_enumeration_get_entries( enumeration ); item; item = item->next )
            {
                auto* entry = ARV_GC_FEATURE_NODE( item->data );
                const bool implemented = holds( arv_gc_feature_node_is_implemented( entry, &error ), error );
                const bool available = holds( arv_gc_feature_node_is_available( entry, &error ), error );
                if( !implemented || !available || arv_gc_feature_node_get_visibility( entry ) == ARV_GC_VISIBILITY_INVISIBLE )
                {
                    continue;
                }

                camera_msgs::EnumEntry* out = a_feature.add_entries();
                out->set_name( text( arv_gc_feature_node_get_name( entry ) ) );
                const std::string display = text( arv_gc_feature_node_get_display_name( entry ) );
                out->set_display_name( display.empty() ? out->name() : display );
            }

            if( a_readValue )
            {
                const char* value = arv_gc_enumeration_get_string_value( enumeration, &error );
                if( !failed( error ) )
                {
                    a_feature.set_string_value( text( value ) );
                }
            }
        }
        else if( ARV_IS_GC_COMMAND( a_node ) )
        {
            a_feature.set_type( camera_msgs::COMMAND );
        }
        else if( ARV_IS_GC_BOOLEAN( a_node ) )
        {
            a_feature.set_type( camera_msgs::BOOLEAN );
            if( a_readValue )
            {
                const gboolean value = arv_gc_boolean_get_value( ARV_GC_BOOLEAN( a_node ), &error );
                a_feature.set_bool_value( !failed( error ) && value );
            }
        }
        else if( ARV_IS_GC_INTEGER( a_node ) )
        {
            auto* integer = ARV_GC_INTEGER( a_node );
            a_feature.set_type( camera_msgs::INTEGER );
            a_feature.set_unit( text( arv_gc_integer_get_unit( integer ) ) );
            const gint64 minimum = arv_gc_integer_get_min( integer, &error );
            a_feature.set_int_min( failed( error ) ? INT64_MIN : minimum );
            const gint64 maximum = arv_gc_integer_get_max( integer, &error );
            a_feature.set_int_max( failed( error ) ? INT64_MAX : maximum );
            const gint64 increment = arv_gc_integer_get_inc( integer, &error );
            a_feature.set_int_increment( failed( error ) ? 1 : increment );
            if( a_readValue )
            {
                const gint64 value = arv_gc_integer_get_value( integer, &error );
                a_feature.set_int_value( failed( error ) ? 0 : value );
            }
        }
        else if( ARV_IS_GC_FLOAT( a_node ) )
        {
            auto* number = ARV_GC_FLOAT( a_node );
            a_feature.set_type( camera_msgs::FLOAT );
            a_feature.set_unit( text( arv_gc_float_get_unit( number ) ) );
            const double minimum = arv_gc_float_get_min( number, &error );
            a_feature.set_float_min( failed( error ) ? -1e300 : minimum );
            const double maximum = arv_gc_float_get_max( number, &error );
            a_feature.set_float_max( failed( error ) ? 1e300 : maximum );
            const double increment = arv_gc_float_get_inc( number, &error );
            a_feature.set_float_increment( failed( error ) ? 0.0 : increment );
            a_feature.set_float_precision( static_cast< int32_t >( arv_gc_float_get_display_precision( number ) ) );
            if( a_readValue )
            {
                const double value = arv_gc_float_get_value( number, &error );
                a_feature.set_float_value( failed( error ) ? 0.0 : value );
            }
        }
        else if( ARV_IS_GC_STRING( a_node ) )
        {
            a_feature.set_type( camera_msgs::STRING );
            if( a_readValue )
            {
                const char* value = arv_gc_string_get_value( ARV_GC_STRING( a_node ), &error );
                if( !failed( error ) )
                {
                    a_feature.set_string_value( text( value ) );
                }
            }
        }
        else
        {
            return false;
        }

        return true;
    }

    // The enumeration that switches a feature's automatic control (GainAuto for Gain, ...), if the camera has one.
    ArvGcEnumeration* autoNode( ArvGc* a_genicam, const std::string& a_name )
    {
        std::string name = a_name + "Auto";
        if( a_name == "ExposureTime" || a_name == "ExposureTimeAbs" )
        {
            name = "ExposureAuto";
        }
        else if( a_name == "BalanceRatio" || a_name == "BalanceRatioAbs" )
        {
            name = "BalanceWhiteAuto";
        }

        ArvGcNode* node = arv_gc_get_node( a_genicam, name.c_str() );
        if( !node || !ARV_IS_GC_ENUMERATION( node ) )
        {
            return nullptr;
        }

        GError* error = nullptr;
        auto* feature = ARV_GC_FEATURE_NODE( node );
        const bool usable = holds( arv_gc_feature_node_is_implemented( feature, &error ), error ) &&
                            holds( arv_gc_feature_node_is_available( feature, &error ), error );
        return usable ? ARV_GC_ENUMERATION( node ) : nullptr;
    }

    // Whether automatic control is on: anything but Off (Continuous, Once while it runs).
    bool isAuto( ArvGcEnumeration* a_auto )
    {
        GError* error = nullptr;
        const char* value = arv_gc_enumeration_get_string_value( a_auto, &error );
        return !failed( error ) && value && std::string( value ) != "Off";
    }

    void addCategory( ArvGc* a_genicam, const char* a_name, const std::string& a_category, std::set< std::string >& a_seen,
                      camera_msgs::Features& a_out, bool a_volatileOnly, const std::function< bool( camera_msgs::Feature& ) >& a_filter )
    {
        if( !a_name || !a_seen.insert( a_name ).second )
        {
            return;
        }

        ArvGcNode* node = arv_gc_get_node( a_genicam, a_name );
        if( !node || !ARV_IS_GC_FEATURE_NODE( node ) )
        {
            return;
        }

        auto* feature = ARV_GC_FEATURE_NODE( node );
        GError* error = nullptr;
        const bool implemented = holds( arv_gc_feature_node_is_implemented( feature, &error ), error );
        if( !implemented || arv_gc_feature_node_get_visibility( feature ) == ARV_GC_VISIBILITY_INVISIBLE )
        {
            return;
        }

        if( ARV_IS_GC_CATEGORY( node ) )
        {
            // Features go under their innermost category; Root itself has no name of its own.
            std::string category = text( arv_gc_feature_node_get_display_name( feature ) );
            if( category.empty() )
            {
                category = a_name;
            }

            if( std::string( a_name ) == "Root" )
            {
                category = "Other";
            }

            for( const GSList* item = arv_gc_category_get_features( ARV_GC_CATEGORY( node ) ); item; item = item->next )
            {
                addCategory( a_genicam, static_cast< const char* >( item->data ), category, a_seen, a_out, a_volatileOnly, a_filter );
            }

            return;
        }

        camera_msgs::Feature out;
        out.set_name( a_name );
        const std::string display = text( arv_gc_feature_node_get_display_name( feature ) );
        out.set_display_name( display.empty() ? a_name : display );
        std::string description = text( arv_gc_feature_node_get_description( feature ) );
        if( description.empty() )
        {
            description = text( arv_gc_feature_node_get_tooltip( feature ) );
        }

        out.set_description( description );
        out.set_category( a_category );
        out.set_visibility( visibility( arv_gc_feature_node_get_visibility( feature ) ) );
        const ArvGcAccessMode access = arv_gc_feature_node_get_actual_access_mode( feature );
        out.set_readable( access == ARV_GC_ACCESS_MODE_RO || access == ARV_GC_ACCESS_MODE_RW );
        out.set_writable( access == ARV_GC_ACCESS_MODE_WO || access == ARV_GC_ACCESS_MODE_RW );
        out.set_available( holds( arv_gc_feature_node_is_available( feature, &error ), error ) );
        // Only a cheap guess is possible: GenICam does not say which values change by themselves.
        const bool isNumber = ARV_IS_GC_INTEGER( node ) || ARV_IS_GC_FLOAT( node );
        bool isVolatile = isNumber && !ARV_IS_GC_ENUMERATION( node ) && out.readable() && !out.writable();
        if( ArvGcEnumeration* automatic = isNumber ? autoNode( a_genicam, a_name ) : nullptr )
        {
            // Under automatic control the value changes by itself.
            out.set_auto_available( true );
            out.set_is_auto( isAuto( automatic ) );
            isVolatile = true;
        }

        out.set_is_volatile( isVolatile );
        if( a_volatileOnly && !isVolatile )
        {
            return;
        }

        if( !describe( node, out, out.available() && out.readable() ) || !a_filter( out ) )
        {
            return;
        }

        *a_out.add_features() = std::move( out );
    }
}

AravisCamera::AravisCamera( const std::string& a_device )
{
    GError* error = nullptr;
    {
        std::lock_guard< std::mutex > lock( deviceListMutex() );
        m_camera = arv_camera_new( a_device.c_str(), &error );
    }

    if( !ARV_IS_CAMERA( m_camera ) )
    {
        if( m_camera )
        {
            g_object_unref( m_camera );
        }

        m_camera = nullptr;
        throwIfError( error );
        throw std::runtime_error( "cannot open " + a_device );
    }
}

AravisCamera::~AravisCamera()
{
    if( m_camera )
    {
        if( m_lostHandler )
        {
            g_signal_handler_disconnect( arv_camera_get_device( m_camera ), m_lostHandler );
        }

        g_object_unref( m_camera );
    }
}

void AravisCamera::controlLost( void*, void* a_self )
{
    auto* self = static_cast< AravisCamera* >( a_self );
    if( self->m_lost )
    {
        self->m_lost();
    }
}

void AravisCamera::onControlLost( std::function< void() > a_lost )
{
    ArvDevice* device = arv_camera_get_device( m_camera );
    if( m_lostHandler )
    {
        g_signal_handler_disconnect( device, m_lostHandler );
        m_lostHandler = 0;
    }

    m_lost = std::move( a_lost );
    if( m_lost )
    {
        m_lostHandler = g_signal_connect( device, "control-lost", G_CALLBACK( &AravisCamera::controlLost ), this );
    }
}

void AravisCamera::setBool( const std::string& a_feature, const bool a_value )
{
    GError* error = nullptr;
    arv_camera_set_boolean( m_camera, a_feature.c_str(), a_value, &error );
    throwIfError( error );
}

bool AravisCamera::getBool( const std::string& a_feature )
{
    GError* error = nullptr;
    const gboolean value = arv_camera_get_boolean( m_camera, a_feature.c_str(), &error );
    throwIfError( error );
    return value;
}

void AravisCamera::setFloat( const std::string& a_feature, double a_value )
{
    GError* error = nullptr;
    arv_camera_set_float( m_camera, a_feature.c_str(), a_value, &error );
    throwIfError( error );
}

double AravisCamera::getFloat( const std::string& a_feature )
{
    GError* error = nullptr;
    const double value = arv_camera_get_float( m_camera, a_feature.c_str(), &error );
    throwIfError( error );
    return value;
}

void AravisCamera::setEnum( const std::string& a_feature, const std::string& a_value )
{
    GError* error = nullptr;
    arv_camera_set_string( m_camera, a_feature.c_str(), a_value.c_str(), &error );
    throwIfError( error );
}

std::string AravisCamera::getEnum( const std::string& a_feature )
{
    GError* error = nullptr;
    // Owned by Aravis: not freed here.
    const char* value = arv_camera_get_string( m_camera, a_feature.c_str(), &error );
    throwIfError( error );
    return text( value );
}

void AravisCamera::setInt( const std::string& a_feature, int64_t a_value )
{
    GError* error = nullptr;
    arv_camera_set_integer( m_camera, a_feature.c_str(), a_value, &error );
    throwIfError( error );
}

int64_t AravisCamera::getInt( const std::string& a_feature )
{
    GError* error = nullptr;
    const int64_t value = arv_camera_get_integer( m_camera, a_feature.c_str(), &error );
    throwIfError( error );
    return value;
}

void AravisCamera::executeCommand( const std::string& a_feature )
{
    GError* error = nullptr;
    arv_camera_execute_command( m_camera, a_feature.c_str(), &error );
    throwIfError( error );
}

void AravisCamera::startAcquisition()
{
    GError* error = nullptr;
    m_binning = 0;
    if( arv_camera_is_binning_available( m_camera, nullptr ) )
    {
        gint x = 0;
        gint y = 0;
        arv_camera_get_binning( m_camera, &x, &y, &error );
        // Only the same binning both ways is one number; else unknown.
        m_binning = !error && x > 0 && x == y ? x : 0;
        g_clear_error( &error );
    }

    arv_camera_start_acquisition( m_camera, &error );
    throwIfError( error );
}

void AravisCamera::stopAcquisition()
{
    GError* error = nullptr;
    arv_camera_stop_acquisition( m_camera, &error );
    throwIfError( error );
}

std::string AravisCamera::vendor()
{
    GError* error = nullptr;
    const char* value = arv_camera_get_vendor_name( m_camera, &error );
    return failed( error ) ? "" : text( value );
}

std::string AravisCamera::model()
{
    GError* error = nullptr;
    const char* value = arv_camera_get_model_name( m_camera, &error );
    return failed( error ) ? "" : text( value );
}

std::string AravisCamera::serialNumber()
{
    GError* error = nullptr;
    const char* value = arv_camera_get_device_serial_number( m_camera, &error );
    return failed( error ) ? "" : text( value );
}

std::size_t AravisCamera::payload()
{
    GError* error = nullptr;
    const guint value = arv_camera_get_payload( m_camera, &error );
    throwIfError( error );
    return value;
}

void AravisCamera::maxSize( int& a_width, int& a_height )
{
    GError* error = nullptr;
    gint sensorWidth = 0;
    gint sensorHeight = 0;
    arv_camera_get_sensor_size( m_camera, &sensorWidth, &sensorHeight, &error );
    failed( error );
    gint minimum = 0;
    gint maxWidth = 0;
    gint maxHeight = 0;
    arv_camera_get_width_bounds( m_camera, &minimum, &maxWidth, &error );
    failed( error );
    arv_camera_get_height_bounds( m_camera, &minimum, &maxHeight, &error );
    failed( error );
    a_width = std::max( sensorWidth, maxWidth );
    a_height = std::max( sensorHeight, maxHeight );
}

void AravisCamera::addFeatures( camera_msgs::Features& a_out, bool a_volatileOnly,
                                const std::function< bool( camera_msgs::Feature& ) >& a_filter )
{
    ArvGc* genicam = arv_device_get_genicam( arv_camera_get_device( m_camera ) );
    std::set< std::string > seen;
    addCategory( genicam, "Root", "Other", seen, a_out, a_volatileOnly, a_filter );
}

bool AravisCamera::isLocked( const std::string& a_feature )
{
    ArvGcNode* node = arv_gc_get_node( arv_device_get_genicam( arv_camera_get_device( m_camera ) ), a_feature.c_str() );
    if( !node || !ARV_IS_GC_FEATURE_NODE( node ) )
    {
        return false;
    }

    GError* error = nullptr;
    const bool locked = arv_gc_feature_node_is_locked( ARV_GC_FEATURE_NODE( node ), &error );
    return !failed( error ) && locked;
}

bool AravisCamera::isCommand( const std::string& a_feature )
{
    ArvGcNode* node = arv_gc_get_node( arv_device_get_genicam( arv_camera_get_device( m_camera ) ), a_feature.c_str() );
    return node && ARV_IS_GC_COMMAND( node );
}

void AravisCamera::setFeature( const camera_msgs::SetFeature& a_msg )
{
    ArvGcNode* node = arv_gc_get_node( arv_device_get_genicam( arv_camera_get_device( m_camera ) ), a_msg.name().c_str() );
    if( !node || !ARV_IS_GC_FEATURE_NODE( node ) )
    {
        throw std::runtime_error( "no feature " + a_msg.name() );
    }

    GError* error = nullptr;
    ArvGcEnumeration* automatic = autoNode( arv_device_get_genicam( arv_camera_get_device( m_camera ) ), a_msg.name() );
    if( a_msg.set_auto() )
    {
        if( !automatic )
        {
            throw std::runtime_error( a_msg.name() + " has no automatic control" );
        }

        arv_gc_enumeration_set_string_value( automatic, a_msg.is_auto() ? "Continuous" : "Off", &error );
        throwIfError( error );
        return;
    }

    // A value typed in takes over from automatic control, which would otherwise refuse it.
    if( automatic && isAuto( automatic ) )
    {
        arv_gc_enumeration_set_string_value( automatic, "Off", &error );
        throwIfError( error );
    }

    if( ARV_IS_GC_ENUMERATION( node ) )
    {
        arv_gc_enumeration_set_string_value( ARV_GC_ENUMERATION( node ), a_msg.string_value().c_str(), &error );
    }
    else if( ARV_IS_GC_COMMAND( node ) )
    {
        arv_gc_command_execute( ARV_GC_COMMAND( node ), &error );
    }
    else if( ARV_IS_GC_BOOLEAN( node ) )
    {
        arv_gc_boolean_set_value( ARV_GC_BOOLEAN( node ), a_msg.bool_value(), &error );
    }
    else if( ARV_IS_GC_INTEGER( node ) )
    {
        arv_gc_integer_set_value( ARV_GC_INTEGER( node ), a_msg.int_value(), &error );
    }
    else if( ARV_IS_GC_FLOAT( node ) )
    {
        arv_gc_float_set_value( ARV_GC_FLOAT( node ), a_msg.float_value(), &error );
    }
    else if( ARV_IS_GC_STRING( node ) )
    {
        arv_gc_string_set_value( ARV_GC_STRING( node ), a_msg.string_value().c_str(), &error );
    }
    else
    {
        throw std::runtime_error( a_msg.name() + " cannot be set" );
    }

    throwIfError( error );
}

// disableUsbStream() is only right for Aravis 0.8, where a stream is stopped when it is destroyed and its stream
// interface enabled again only by a new stream. Aravis 0.9 and later stop the stream, in the same order, on every
// acquisition stop and enable it again at every start: there, it would have to run before each stopAcquisition().
#if ARAVIS_CHECK_VERSION( 0, 9, 0 )
#error "Aravis 0.9 or later: move the disableUsbStream() workaround before stopAcquisition(), or drop it if fixed"
#endif

void AravisCamera::disableUsbStream()
{
    if( !arv_camera_is_uv_device( m_camera ) )
    {
        return;
    }

    // USB3 Vision registers: ABRM's SBRM address, SBRM's SIRM address, SIRM's control register.
    constexpr guint64 sm_abrmSbrmAddress = 0x01d8;
    constexpr guint64 sm_sbrmSirmAddress = 0x0020;
    constexpr guint64 sm_sirmControl = 0x0004;
    ArvDevice* device = arv_camera_get_device( m_camera );
    guint64 sbrm = 0;
    guint64 sirm = 0;
    guint32 control = 0;
    GError* error = nullptr;
    if( arv_device_read_memory( device, sm_abrmSbrmAddress, sizeof( sbrm ), &sbrm, &error ) &&
        arv_device_read_memory( device, sbrm + sm_sbrmSirmAddress, sizeof( sirm ), &sirm, &error ) )
    {
        arv_device_write_memory( device, sirm + sm_sirmControl, sizeof( control ), &control, &error );
    }

    g_clear_error( &error );
}

std::vector< std::string > AravisCamera::getList()
{
    std::lock_guard< std::mutex > lock( deviceListMutex() );
    arv_update_device_list();
    std::vector< std::string > list;
    for( unsigned int id = 0; id < arv_get_n_devices(); id++ )
    {
        list.push_back( text( arv_get_device_id( id ) ) );
    }

    return list;
}
