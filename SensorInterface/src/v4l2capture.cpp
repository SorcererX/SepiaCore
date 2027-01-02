#include "v4l2capture.h"
#include "v4l2camera.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <jpeglib.h>
#include <map>
#include <mutex>
#include <sepia/writer.h>
#include <stdexcept>
#include <sys/time.h>
#include <thread>

namespace
{
    // How long the camera's thread waits for a frame at a time, so it notices stop() and changes.
    constexpr int sm_waitMs = 100;
    // Buffers the device fills; a few, so a frame waiting for its turn does not hold the camera up.
    constexpr unsigned sm_buffers = 4;
    // How often a camera that cannot stream (unplugged, busy) is tried again.
    constexpr auto sm_retry = std::chrono::seconds( 1 );

    const std::string sm_formatCategory = "Image format";

    std::string fourccText( uint32_t a_fourcc )
    {
        std::string text;
        for( int i = 0; i < 4; i++ )
        {
            const char c = static_cast< char >( ( a_fourcc >> ( 8 * i ) ) & 0xff );
            if( c != ' ' && c != 0 )
            {
                text += c;
            }
        }

        return text;
    }

    // The stream's format for a device's: decoded and YUV formats become RGB24; 0 when not supported.
    uint32_t streamFormat( uint32_t a_format, int* a_bytes = nullptr )
    {
        int bytes = 0;
        uint32_t out = 0;
        switch( a_format )
        {
            case V4L2_PIX_FMT_MJPEG:
            case V4L2_PIX_FMT_JPEG:
            case V4L2_PIX_FMT_YUYV:
            case V4L2_PIX_FMT_UYVY:
            case V4L2_PIX_FMT_RGB24:
            case V4L2_PIX_FMT_BGR24:
                out = V4L2_PIX_FMT_RGB24;
                bytes = 3;
                break;
            case V4L2_PIX_FMT_GREY:
            case V4L2_PIX_FMT_SBGGR8:
            case V4L2_PIX_FMT_SGBRG8:
            case V4L2_PIX_FMT_SGRBG8:
            case V4L2_PIX_FMT_SRGGB8:
                out = a_format;
                bytes = 1;
                break;
            case V4L2_PIX_FMT_Y16:
            case V4L2_PIX_FMT_SBGGR16:
            case V4L2_PIX_FMT_SGBRG16:
            case V4L2_PIX_FMT_SGRBG16:
            case V4L2_PIX_FMT_SRGGB16:
                out = a_format;
                bytes = 2;
                break;
            default:
                break;
        }

        if( a_bytes )
        {
            *a_bytes = bytes;
        }

        return out;
    }

    // A feature name from a control's ("Exposure Time, Absolute": "ExposureTimeAbsolute").
    // The role of a pan, tilt, zoom or focus control, for clients' own controls, or of one for captures' metadata.
    camera_msgs::FeatureRole roleOf( uint32_t a_id )
    {
        switch( a_id )
        {
            case V4L2_CID_PAN_SPEED:
                return camera_msgs::PAN_SPEED;
            case V4L2_CID_TILT_SPEED:
                return camera_msgs::TILT_SPEED;
            case V4L2_CID_ZOOM_CONTINUOUS:
                return camera_msgs::ZOOM_SPEED;
            case V4L2_CID_PAN_ABSOLUTE:
                return camera_msgs::PAN_POSITION;
            case V4L2_CID_TILT_ABSOLUTE:
                return camera_msgs::TILT_POSITION;
            case V4L2_CID_ZOOM_ABSOLUTE:
                return camera_msgs::ZOOM_POSITION;
            case V4L2_CID_EXPOSURE_ABSOLUTE:
                return camera_msgs::EXPOSURE_TIME;
            case V4L2_CID_GAIN:
                return camera_msgs::GAIN;
            case V4L2_CID_FOCUS_ABSOLUTE:
                return camera_msgs::FOCUS_POSITION;
            case V4L2_CID_FOCUS_AUTO:
                return camera_msgs::FOCUS_AUTO;
            default:
                return camera_msgs::NO_ROLE;
        }
    }

    std::string featureName( const char* a_name )
    {
        std::string name;
        bool upper = true;
        for( const char* c = a_name; *c; c++ )
        {
            if( std::isalnum( static_cast< unsigned char >( *c ) ) )
            {
                name += upper ? static_cast< char >( std::toupper( static_cast< unsigned char >( *c ) ) ) : *c;
                upper = false;
            }
            else
            {
                upper = true;
            }
        }

        return name;
    }

    std::string sizeName( const V4L2Camera::Size& a_size )
    {
        return std::to_string( a_size.m_width ) + "x" + std::to_string( a_size.m_height );
    }

    std::string intervalName( const V4L2Camera::Interval& a_interval )
    {
        return std::to_string( a_interval.m_numerator ) + "/" + std::to_string( a_interval.m_denominator );
    }

    std::string intervalDisplay( const V4L2Camera::Interval& a_interval )
    {
        char text[ 32 ];
        const double fps = a_interval.m_numerator ? double( a_interval.m_denominator ) / a_interval.m_numerator : 0.0;
        std::snprintf( text, sizeof( text ), fps == double( int( fps ) ) ? "%.0f fps" : "%.1f fps", fps );
        return text;
    }

    camera_msgs::Feature feature( const std::string& a_name, const std::string& a_display, const std::string& a_description,
                                  const std::string& a_category, camera_msgs::FeatureType a_type, bool a_writable,
                                  camera_msgs::Visibility a_visibility = camera_msgs::BEGINNER )
    {
        camera_msgs::Feature out;
        out.set_name( a_name );
        out.set_display_name( a_display );
        out.set_description( a_description );
        out.set_category( a_category );
        out.set_type( a_type );
        out.set_visibility( a_visibility );
        out.set_readable( a_type != camera_msgs::COMMAND );
        out.set_writable( a_writable );
        out.set_available( true );
        return out;
    }

    void addEntry( camera_msgs::Feature& a_feature, const std::string& a_name, const std::string& a_display )
    {
        camera_msgs::EnumEntry* entry = a_feature.add_entries();
        entry->set_name( a_name );
        entry->set_display_name( a_display );
    }

    // libjpeg's errors end the decoding instead of the program.
    struct JpegError
    {
        jpeg_error_mgr m_manager;
        std::jmp_buf m_jump;
        char m_message[ JMSG_LENGTH_MAX ];
    };

    void jpegExit( j_common_ptr a_info )
    {
        auto* error = reinterpret_cast< JpegError* >( a_info->err );
        ( *a_info->err->format_message )( a_info, error->m_message );
        std::longjmp( error->m_jump, 1 );
    }

    // ITU-R BT.601 (limited range, as webcams send) to RGB, for one pixel.
    inline void yuvToRgb( int a_y, int a_u, int a_v, uint8_t* a_out )
    {
        const int c = 298 * ( a_y - 16 );
        const int d = a_u - 128;
        const int e = a_v - 128;
        a_out[ 0 ] = static_cast< uint8_t >( std::clamp( ( c + 409 * e + 128 ) >> 8, 0, 255 ) );
        a_out[ 1 ] = static_cast< uint8_t >( std::clamp( ( c - 100 * d - 208 * e + 128 ) >> 8, 0, 255 ) );
        a_out[ 2 ] = static_cast< uint8_t >( std::clamp( ( c + 516 * d + 128 ) >> 8, 0, 255 ) );
    }
}

class V4L2Capture::Camera : public FeatureCamera
{
public:
    Camera( V4L2Capture* a_capture, std::size_t a_index, const std::string& a_device )
        : m_capture( a_capture )
        , m_index( a_index )
        , m_device( std::make_unique< V4L2Camera >( a_device ) )
        , m_streamName( "V4L2_" + std::to_string( a_index ) )
    {
        m_path = a_device;
        m_card = m_device->card();
        m_driver = m_device->driver();
        m_busInfo = m_device->busInfo();
        m_serial = m_device->serial();
        // Room for the largest frame of any format the stream carries.
        const std::pair< uint32_t, uint32_t > room = describeLocked();
        // The device's current format if the stream carries it, else the first that it does.
        const v4l2_pix_format current = m_device->format();
        if( !streamFormat( current.pixelformat ) )
        {
            const V4L2Camera::Size first = m_device->sizes( m_formats.front().pixelformat ).front();
            m_device->setFormat( m_formats.front().pixelformat, first );
            chooseInterval( {} );
        }

        rememberFormatLocked();
        m_writer = std::make_unique< sepia::Writer >( m_streamName, 1, room.first, room.second, 8 );
        m_writer->setRemoveOnExit( true );
        // Started at once, like the other interfaces' cameras that stream on their own.
        m_acquiring = true;
    }

    ~Camera() override
    {
        std::lock_guard< std::mutex > lock( m_mutex );
        if( m_device )
        {
            m_device->stop();
        }
    }

    // The camera as it was found: also while it is unplugged.
    camera_msgs::CameraEntry entry() const override
    {
        camera_msgs::CameraEntry entry;
        entry.set_name( m_card );
        entry.set_model( m_card );
        entry.set_serial_number( m_serial.empty() ? m_busInfo : m_serial );
        entry.set_stream_name( m_streamName );
        entry.set_image_index( 0 );
        return entry;
    }

    void features( camera_msgs::Features& a_out, bool a_volatileOnly ) override
    {
        std::lock_guard< std::mutex > lock( m_mutex );
        camera_msgs::Feature video = feature( "Video", "Video", "Captures and publishes frames", "Capture", camera_msgs::BOOLEAN, true );
        video.set_bool_value( m_acquiring );
        video.set_is_volatile( true );
        *a_out.add_features() = video;
        camera_msgs::Feature frames = feature( "FramesDelivered", "Frames delivered", "Frames published since SensorInterface started",
                                               "Capture", camera_msgs::INTEGER, false );
        frames.set_int_value( m_frameNumber );
        frames.set_is_volatile( true );
        *a_out.add_features() = frames;
        camera_msgs::Feature status = feature( "Status", "Status", "Why frames are not published, if they are not", "Capture",
                                               camera_msgs::STRING, false );
        status.set_string_value( m_problem.empty() ? "OK" : m_problem );
        status.set_is_volatile( true );
        // The device's own features, while it is there (all or none of them, if it goes meanwhile).
        if( m_device )
        {
            camera_msgs::Features device;
            try
            {
                if( !a_volatileOnly )
                {
                    addFormatFeatures( device );
                }

                for( const v4l2_query_ext_ctrl& control : m_controls )
                {
                    if( !a_volatileOnly || control.type != V4L2_CTRL_TYPE_BUTTON )
                    {
                        *device.add_features() = controlFeature( control );
                    }
                }
            }
            catch( const std::exception& a_error )
            {
                device.clear_features();
                failedLocked( a_error );
                status.set_string_value( m_problem );
            }

            *a_out.add_features() = status;
            for( const camera_msgs::Feature& feature : device.features() )
            {
                *a_out.add_features() = feature;
            }
        }
        else
        {
            *a_out.add_features() = status;
        }

        if( !a_volatileOnly )
        {
            const auto info = [ & ]( const std::string& a_name, const std::string& a_display, const std::string& a_description, const std::string& a_value )
            {
                camera_msgs::Feature out = feature( a_name, a_display, a_description, "Device information", camera_msgs::STRING, false,
                                                    camera_msgs::EXPERT );
                out.set_string_value( a_value );
                *a_out.add_features() = out;
            };

            info( "DeviceNode", "Device", "The video device it is opened as", m_path );
            info( "Card", "Card", "The device's name, as its driver gives it", m_card );
            info( "Driver", "Driver", "The kernel driver", m_driver );
            info( "BusInfo", "Bus", "Where the device is connected", m_busInfo );
            info( "SerialNumber", "Serial number", "The USB device's serial number, if it has one", m_serial );
        }
    }

    void set( const camera_msgs::SetFeature& a_msg, Done a_done ) override
    {
        std::string error;
        {
            std::lock_guard< std::mutex > lock( m_mutex );
            const bool wasStreaming = m_device && m_device->streaming();
            try
            {
                apply( a_msg );
                rememberLocked( a_msg );
            }
            catch( const std::exception& a_error )
            {
                error = a_error.what();
                failedLocked( a_error );
            }

            restartIf( wasStreaming, error );
        }

        notify();
        a_done( error );
    }

    // All under one lock: streaming, if stopped for one of them, starts again after the last.
    void setAll( const camera_msgs::SetFeatures& a_msg, Done a_done ) override
    {
        std::string error;
        {
            std::lock_guard< std::mutex > lock( m_mutex );
            const bool wasStreaming = m_device && m_device->streaming();
            for( const camera_msgs::SetFeature& setting : a_msg.features() )
            {
                try
                {
                    apply( setting );
                    rememberLocked( setting );
                }
                catch( const std::exception& a_error )
                {
                    error = setting.name() + ": " + a_error.what();
                    failedLocked( a_error );
                    break;
                }
            }

            restartIf( wasStreaming, error );
        }

        notify();
        a_done( error );
    }

    void run()
    {
        m_thread = std::thread( [ this ]
        { loop(); } );
    }

    void join()
    {
        if( m_thread.joinable() )
        {
            m_thread.join();
        }

        std::lock_guard< std::mutex > lock( m_mutex );
        if( m_device )
        {
            m_device->stop();
        }
    }

private:
    // Reads the formats the stream can carry and the controls; the room the stream needs (bytes as width x
    // height) for the largest frame.
    std::pair< uint32_t, uint32_t > describeLocked()
    {
        m_formats.clear();
        m_controls.clear();
        m_classes.clear();
        std::size_t largest = 0;
        std::pair< uint32_t, uint32_t > room( 1, 1 );
        for( const v4l2_fmtdesc& format : m_device->formats() )
        {
            int bytes = 0;
            if( !streamFormat( format.pixelformat, &bytes ) )
            {
                continue;
            }

            m_formats.push_back( format );
            for( const V4L2Camera::Size& size : m_device->sizes( format.pixelformat ) )
            {
                const std::size_t frame = std::size_t( size.m_width ) * size.m_height * bytes;
                if( frame > largest )
                {
                    largest = frame;
                    room = { size.m_width, size.m_height * bytes };
                }
            }
        }

        if( m_formats.empty() )
        {
            throw std::runtime_error( m_path + ": no pixel format the stream can carry" );
        }

        // The controls, by feature name; their class names for the categories.
        for( const v4l2_query_ext_ctrl& control : m_device->controls() )
        {
            if( control.type == V4L2_CTRL_TYPE_CTRL_CLASS )
            {
                m_classes[ V4L2_CTRL_ID2CLASS( control.id ) ] = control.name;
            }
            else if( !( control.flags & V4L2_CTRL_FLAG_DISABLED ) && supported( control ) )
            {
                m_controls.push_back( control );
            }
        }

        return room;
    }

    // The format, size and frame rate to set again when the camera comes back.
    void rememberFormatLocked()
    {
        const v4l2_pix_format format = m_device->format();
        m_wantFormat = format.pixelformat;
        m_wantSize = { format.width, format.height };
        m_wantInterval = m_device->interval();
    }

    // A control set by a client, to set again when the camera comes back (UVC cameras forget theirs): the last
    // value of each, in the order they were last set (automatic modes before the values they free).
    void rememberLocked( const camera_msgs::SetFeature& a_msg )
    {
        const std::string& name = a_msg.name();
        if( name == "Video" || name == "PixelFormat" || name == "FrameSize" || name == "FrameRate" )
        {
            return;
        }

        const auto control = std::find_if( m_controls.begin(), m_controls.end(), [ & ]( const v4l2_query_ext_ctrl& a_control )
        { return featureName( a_control.name ) == name; } );
        if( control == m_controls.end() || control->type == V4L2_CTRL_TYPE_BUTTON )
        {
            return;
        }

        m_settings.erase( std::remove_if( m_settings.begin(), m_settings.end(), [ & ]( const camera_msgs::SetFeature& a_setting )
        { return a_setting.name() == name; } ),
                          m_settings.end() );
        m_settings.push_back( a_msg );
    }

    // After a device error: an unplugged camera is closed (the thread looks for it again).
    void failedLocked( const std::exception& a_error )
    {
        const auto* error = dynamic_cast< const V4L2Camera::Error* >( &a_error );
        if( !m_device || !error || !error->gone() )
        {
            return;
        }

        m_device->stop();
        m_device.reset();
        setProblemLocked( "disconnected, waiting for it to come back" );
        m_notify = true;
    }

    // Opens the camera again if it is back (as the same USB serial number, or at the same place without one), with
    // the format and the controls it had.
    void reconnectLocked()
    {
        for( const std::string& node : V4L2Camera::nodes() )
        {
            if( !V4L2Camera::isCapture( node ) )
            {
                continue;
            }

            try
            {
                auto candidate = std::make_unique< V4L2Camera >( node );
                const bool same = m_serial.empty() ? candidate->busInfo() == m_busInfo && candidate->card() == m_card : candidate->serial() == m_serial;
                if( !same )
                {
                    continue;
                }

                m_device = std::move( candidate );
                m_path = node;
                describeLocked();
                m_device->setFormat( m_wantFormat, m_wantSize );
                chooseInterval( m_wantInterval );
                for( const camera_msgs::SetFeature& setting : m_settings )
                {
                    try
                    {
                        apply( setting );
                    }
                    catch( const std::exception& a_error )
                    {
                        std::cerr << "V4L2: " << node << ": " << setting.name() << " not set again: " << a_error.what() << std::endl;
                    }
                }

                // Some cameras change controls as they start streaming the first time (the C910 its exposure time):
                // set once more after the first frame.
                m_setAgain = true;
                std::cout << "V4L2: " << m_card << " is back as " << node << std::endl;
                m_problem.clear();
                m_notify = true;
                return;
            }
            catch( const std::exception& a_error )
            {
                // Still coming up (udev sets the node's permissions a moment later), or not it: tried again.
                if( m_device )
                {
                    m_device.reset();
                }
            }
        }
    }

    // Tells the clients that the features changed (outside m_mutex: they are read under it).
    void notify()
    {
        bool notify = false;
        {
            std::lock_guard< std::mutex > lock( m_mutex );
            notify = m_notify;
            m_notify = false;
        }

        if( notify )
        {
            changed();
        }
    }

    static bool supported( const v4l2_query_ext_ctrl& a_control )
    {
        switch( a_control.type )
        {
            case V4L2_CTRL_TYPE_INTEGER:
            case V4L2_CTRL_TYPE_INTEGER64:
            case V4L2_CTRL_TYPE_BOOLEAN:
            case V4L2_CTRL_TYPE_MENU:
            case V4L2_CTRL_TYPE_INTEGER_MENU:
            case V4L2_CTRL_TYPE_BUTTON:
            case V4L2_CTRL_TYPE_STRING:
                return true;
            default:
                // Arrays and compound controls (e.g. regions of interest) have no generic form.
                return false;
        }
    }

    // The fastest frame interval of the current format and size, or a_wanted if it has it.
    void chooseInterval( const V4L2Camera::Interval& a_wanted )
    {
        const v4l2_pix_format format = m_device->format();
        const std::vector< V4L2Camera::Interval > intervals = m_device->intervals( format.pixelformat, { format.width, format.height } );
        if( intervals.empty() )
        {
            return;
        }

        V4L2Camera::Interval interval = intervals.front();
        for( const V4L2Camera::Interval& offered : intervals )
        {
            if( uint64_t( offered.m_numerator ) * a_wanted.m_denominator == uint64_t( a_wanted.m_numerator ) * offered.m_denominator &&
                a_wanted.m_denominator != 0 )
            {
                interval = offered;
            }
        }

        m_device->setInterval( interval );
    }

    void addFormatFeatures( camera_msgs::Features& a_out )
    {
        const v4l2_pix_format current = m_device->format();
        camera_msgs::Feature format = feature( "PixelFormat", "Pixel format",
                                               "What the device sends; Motion-JPEG and YUV are decoded to RGB for the stream", sm_formatCategory,
                                               camera_msgs::ENUMERATION, true );
        for( const v4l2_fmtdesc& offered : m_formats )
        {
            addEntry( format, fourccText( offered.pixelformat ), reinterpret_cast< const char* >( offered.description ) );
        }

        format.set_string_value( fourccText( current.pixelformat ) );
        *a_out.add_features() = format;

        camera_msgs::Feature size = feature( "FrameSize", "Frame size", "Width and height in pixels; the sizes depend on the pixel format",
                                             sm_formatCategory, camera_msgs::ENUMERATION, true );
        for( const V4L2Camera::Size& offered : m_device->sizes( current.pixelformat ) )
        {
            addEntry( size, sizeName( offered ), sizeName( offered ) );
        }

        size.set_string_value( sizeName( { current.width, current.height } ) );
        *a_out.add_features() = size;

        const std::vector< V4L2Camera::Interval > intervals = m_device->intervals( current.pixelformat, { current.width, current.height } );
        if( !intervals.empty() )
        {
            camera_msgs::Feature rate = feature( "FrameRate", "Frame rate",
                                                 "Frames per second; the rates depend on the pixel format and size (a long exposure lowers it)",
                                                 sm_formatCategory, camera_msgs::ENUMERATION, true );
            for( const V4L2Camera::Interval& offered : intervals )
            {
                addEntry( rate, intervalName( offered ), intervalDisplay( offered ) );
            }

            rate.set_string_value( intervalName( m_device->interval() ) );
            *a_out.add_features() = rate;
        }
    }

    camera_msgs::Feature controlFeature( const v4l2_query_ext_ctrl& a_control )
    {
        // The flags change (e.g. exposure time inactive while automatic): read again.
        v4l2_query_ext_ctrl control = a_control;
        for( const v4l2_query_ext_ctrl& now : m_device->controls() )
        {
            if( now.id == a_control.id )
            {
                control = now;
            }
        }

        const auto category = m_classes.find( V4L2_CTRL_ID2CLASS( control.id ) );
        const bool writable = !( control.flags & ( V4L2_CTRL_FLAG_READ_ONLY ) ) && control.type != V4L2_CTRL_TYPE_STRING;
        camera_msgs::FeatureType type = camera_msgs::INTEGER;
        switch( control.type )
        {
            case V4L2_CTRL_TYPE_BOOLEAN:
                type = camera_msgs::BOOLEAN;
                break;
            case V4L2_CTRL_TYPE_MENU:
            case V4L2_CTRL_TYPE_INTEGER_MENU:
                type = camera_msgs::ENUMERATION;
                break;
            case V4L2_CTRL_TYPE_BUTTON:
                type = camera_msgs::COMMAND;
                break;
            case V4L2_CTRL_TYPE_STRING:
                type = camera_msgs::STRING;
                break;
            default:
                break;
        }

        camera_msgs::Feature out = feature( featureName( control.name ), control.name, "", category != m_classes.end() ? category->second : "Controls",
                                            type, writable );
        out.set_native_id( static_cast< int32_t >( control.id ) );
        out.set_role( roleOf( control.id ) );
        if( control.id == V4L2_CID_EXPOSURE_ABSOLUTE )
        {
            // V4L2's unit for it.
            out.set_unit( "× 100 µs" );
        }

        out.set_available( !( control.flags & V4L2_CTRL_FLAG_INACTIVE ) );
        // Automatic modes change others (gain, exposure time) and other programs (v4l2-ctl) can set any: all are
        // read again with the volatile features.
        out.set_is_volatile( type != camera_msgs::COMMAND );
        out.set_readable( type != camera_msgs::COMMAND && !( control.flags & V4L2_CTRL_FLAG_WRITE_ONLY ) );
        out.set_has_default( type != camera_msgs::COMMAND && type != camera_msgs::STRING );
        int64_t value = 0;
        if( out.readable() && type != camera_msgs::STRING )
        {
            try
            {
                value = m_device->control( control );
            }
            catch( const std::exception& )
            {
                out.set_readable( false );
            }
        }

        switch( type )
        {
            case camera_msgs::INTEGER:
                out.set_int_value( value );
                out.set_int_min( control.minimum );
                out.set_int_max( control.maximum );
                out.set_int_increment( static_cast< int64_t >( control.step ) );
                out.set_int_default( control.default_value );
                break;
            case camera_msgs::BOOLEAN:
                out.set_bool_value( value != 0 );
                out.set_bool_default( control.default_value != 0 );
                break;
            case camera_msgs::ENUMERATION:
                for( const v4l2_querymenu& entry : m_device->menu( control ) )
                {
                    const std::string display = control.type == V4L2_CTRL_TYPE_INTEGER_MENU ? std::to_string( entry.value )
                                                                                            : std::string( reinterpret_cast< const char* >( entry.name ) );
                    addEntry( out, std::to_string( entry.index ), display );
                    if( int64_t( entry.index ) == value )
                    {
                        out.set_string_value( std::to_string( entry.index ) );
                    }

                    if( int64_t( entry.index ) == control.default_value )
                    {
                        out.set_string_default( std::to_string( entry.index ) );
                    }
                }

                break;
            case camera_msgs::STRING:
                try
                {
                    out.set_string_value( m_device->stringControl( control ) );
                }
                catch( const std::exception& )
                {
                    out.set_readable( false );
                }

                break;
            default:
                break;
        }

        return out;
    }

    // Under m_mutex. Format changes stop streaming; restartIf() starts it again.
    void apply( const camera_msgs::SetFeature& a_msg )
    {
        const std::string& name = a_msg.name();
        if( name == "Video" )
        {
            m_acquiring = a_msg.bool_value();
            if( !m_acquiring && m_device )
            {
                m_device->stop();
            }

            return;
        }

        if( !m_device )
        {
            throw std::runtime_error( "the camera is disconnected" );
        }

        if( name == "PixelFormat" || name == "FrameSize" || name == "FrameRate" )
        {
            const v4l2_pix_format current = m_device->format();
            const V4L2Camera::Interval interval = m_device->interval();
            m_device->stop();
            if( name == "PixelFormat" )
            {
                const auto offered = std::find_if( m_formats.begin(), m_formats.end(), [ & ]( const v4l2_fmtdesc& a_format )
                { return fourccText( a_format.pixelformat ) == a_msg.string_value(); } );
                if( offered == m_formats.end() )
                {
                    throw std::runtime_error( "no pixel format " + a_msg.string_value() );
                }

                // The same size if the format has it, else the nearest in pixels.
                const std::vector< V4L2Camera::Size > sizes = m_device->sizes( offered->pixelformat );
                V4L2Camera::Size size = sizes.front();
                const double pixels = double( current.width ) * current.height;
                for( const V4L2Camera::Size& candidate : sizes )
                {
                    if( std::abs( double( candidate.m_width ) * candidate.m_height - pixels ) < std::abs( double( size.m_width ) * size.m_height - pixels ) )
                    {
                        size = candidate;
                    }
                }

                m_device->setFormat( offered->pixelformat, size );
                chooseInterval( interval );
            }
            else if( name == "FrameSize" )
            {
                V4L2Camera::Size size;
                if( std::sscanf( a_msg.string_value().c_str(), "%ux%u", &size.m_width, &size.m_height ) != 2 )
                {
                    throw std::runtime_error( "no frame size " + a_msg.string_value() );
                }

                m_device->setFormat( current.pixelformat, size );
                chooseInterval( interval );
            }
            else
            {
                V4L2Camera::Interval wanted;
                if( std::sscanf( a_msg.string_value().c_str(), "%u/%u", &wanted.m_numerator, &wanted.m_denominator ) != 2 || wanted.m_denominator == 0 )
                {
                    throw std::runtime_error( "no frame rate " + a_msg.string_value() );
                }

                m_device->setInterval( wanted );
            }

            rememberFormatLocked();
            return;
        }

        const auto control = std::find_if( m_controls.begin(), m_controls.end(), [ & ]( const v4l2_query_ext_ctrl& a_control )
        { return featureName( a_control.name ) == name; } );
        if( control == m_controls.end() )
        {
            throw std::runtime_error( "no feature " + name );
        }

        int64_t value = a_msg.int_value();
        switch( control->type )
        {
            case V4L2_CTRL_TYPE_BOOLEAN:
                value = a_msg.bool_value() ? 1 : 0;
                break;
            case V4L2_CTRL_TYPE_MENU:
            case V4L2_CTRL_TYPE_INTEGER_MENU:
                value = std::stoll( a_msg.string_value() );
                break;
            case V4L2_CTRL_TYPE_BUTTON:
                value = 0;
                break;
            case V4L2_CTRL_TYPE_STRING:
                throw std::runtime_error( name + " cannot be set" );
            default:
                break;
        }

        // Some drivers refuse a control while streaming (grabbed): set with streaming stopped.
        v4l2_query_ext_ctrl now = *control;
        for( const v4l2_query_ext_ctrl& queried : m_device->controls() )
        {
            if( queried.id == control->id )
            {
                now = queried;
            }
        }

        if( now.flags & V4L2_CTRL_FLAG_GRABBED )
        {
            m_device->stop();
        }

        m_device->setControl( now, value );
    }

    // Under m_mutex: streams again after a change that stopped it, if wanted (the camera's thread would too, but
    // the answer then tells whether it could).
    void restartIf( bool a_wasStreaming, std::string& a_error )
    {
        if( !a_wasStreaming || !m_acquiring || !m_device || m_device->streaming() )
        {
            return;
        }

        try
        {
            m_device->start( sm_buffers );
            m_problem.clear();
        }
        catch( const std::exception& a_restartError )
        {
            m_problem = a_restartError.what();
            a_error += ( a_error.empty() ? "" : "; " ) + std::string( "streaming did not restart: " ) + a_restartError.what();
        }
    }

    void loop()
    {
        auto lastTry = std::chrono::steady_clock::now() - sm_retry;
        while( !m_capture->m_terminate )
        {
            notify();
            bool streaming = false;
            {
                std::lock_guard< std::mutex > lock( m_mutex );
                const bool due = std::chrono::steady_clock::now() - lastTry >= sm_retry;
                if( !m_device && due )
                {
                    lastTry = std::chrono::steady_clock::now();
                    reconnectLocked();
                }
                else if( m_device && m_acquiring && !m_device->streaming() && due )
                {
                    lastTry = std::chrono::steady_clock::now();
                    try
                    {
                        m_device->start( sm_buffers );
                        m_problem.clear();
                    }
                    catch( const std::exception& a_error )
                    {
                        setProblemLocked( a_error.what() );
                        failedLocked( a_error );
                    }
                }

                streaming = m_device && m_device->streaming();
            }

            if( !streaming )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds( sm_waitMs ) );
                continue;
            }

            // Outside the lock: settings can change meanwhile (the buffers are checked again under it).
            if( !m_device->wait( sm_waitMs ) )
            {
                continue;
            }

            std::lock_guard< std::mutex > lock( m_mutex );
            if( !m_device )
            {
                continue;
            }

            V4L2Camera::Frame frame;
            try
            {
                if( !m_device->dequeue( frame ) )
                {
                    continue;
                }

                publishLocked( frame );
                m_device->release( frame );
                if( m_setAgain )
                {
                    m_setAgain = false;
                    for( const camera_msgs::SetFeature& setting : m_settings )
                    {
                        try
                        {
                            apply( setting );
                        }
                        catch( const std::exception& a_setError )
                        {
                            std::cerr << "V4L2: " << m_path << ": " << setting.name() << " not set again: " << a_setError.what() << std::endl;
                        }
                    }
                }
            }
            catch( const std::exception& a_error )
            {
                // Started again after a while; an unplugged camera is looked for.
                setProblemLocked( a_error.what() );
                m_device->stop();
                failedLocked( a_error );
            }
        }
    }

    void setProblemLocked( const std::string& a_problem )
    {
        if( a_problem != m_problem )
        {
            std::cerr << "V4L2: " << m_path << ": " << a_problem << std::endl;
        }

        m_problem = a_problem;
    }

    // Converts the frame into the stream and publishes it, under m_mutex.
    void publishLocked( const V4L2Camera::Frame& a_frame )
    {
        const v4l2_pix_format format = m_device->format();
        int bytes = 0;
        const uint32_t fourcc = streamFormat( format.pixelformat, &bytes );
        uint32_t width = format.width;
        uint32_t height = format.height;
        if( !fourcc || !m_writer->setSize( 0, width, height, bytes * 8 ) )
        {
            setProblemLocked( "the frame does not fit the stream" );
            return;
        }

        auto* out = reinterpret_cast< uint8_t* >( m_writer->getAddress( 0 ) );
        const uint32_t stride = format.bytesperline;
        switch( format.pixelformat )
        {
            case V4L2_PIX_FMT_MJPEG:
            case V4L2_PIX_FMT_JPEG:
                if( !decodeJpeg( a_frame, out, width, height ) )
                {
                    return;
                }

                break;
            case V4L2_PIX_FMT_YUYV:
            case V4L2_PIX_FMT_UYVY:
            {
                // Two pixels in four bytes: Y0 U Y1 V, or U Y0 V Y1.
                const bool yuyv = format.pixelformat == V4L2_PIX_FMT_YUYV;
                for( uint32_t y = 0; y < height; y++ )
                {
                    const uint8_t* in = a_frame.m_data + std::size_t( y ) * stride;
                    uint8_t* row = out + std::size_t( y ) * width * 3;
                    for( uint32_t x = 0; x + 1 < width; x += 2, in += 4 )
                    {
                        const int y0 = yuyv ? in[ 0 ] : in[ 1 ];
                        const int u = yuyv ? in[ 1 ] : in[ 0 ];
                        const int y1 = yuyv ? in[ 2 ] : in[ 3 ];
                        const int v = yuyv ? in[ 3 ] : in[ 2 ];
                        yuvToRgb( y0, u, v, row + x * 3 );
                        yuvToRgb( y1, u, v, row + x * 3 + 3 );
                    }
                }

                break;
            }
            case V4L2_PIX_FMT_BGR24:
                for( uint32_t y = 0; y < height; y++ )
                {
                    const uint8_t* in = a_frame.m_data + std::size_t( y ) * stride;
                    uint8_t* row = out + std::size_t( y ) * width * 3;
                    for( uint32_t x = 0; x < width; x++ )
                    {
                        row[ x * 3 ] = in[ x * 3 + 2 ];
                        row[ x * 3 + 1 ] = in[ x * 3 + 1 ];
                        row[ x * 3 + 2 ] = in[ x * 3 ];
                    }
                }

                break;
            default:
            {
                // As it comes, row by row (the device's rows may be padded).
                const std::size_t row = std::size_t( width ) * bytes;
                if( a_frame.m_size < std::size_t( stride ) * ( height - 1 ) + row )
                {
                    setProblemLocked( "frame smaller than its size" );
                    return;
                }

                for( uint32_t y = 0; y < height; y++ )
                {
                    std::memcpy( out + y * row, a_frame.m_data + std::size_t( y ) * stride, row );
                }

                break;
            }
        }

        timeval now{};
        gettimeofday( &now, nullptr );
        sepia::Stream::image_header_t* header = m_writer->getHeader( 0 );
        header->fourcc = fourcc;
        header->channels = bytes == 3 ? 3 : 1;
        header->frame_number = ++m_frameNumber;
        header->frame_counter = m_frameNumber;
        header->tv_sec = static_cast< uint32_t >( now.tv_sec );
        header->tv_usec = static_cast< uint32_t >( now.tv_usec );
        // Webcams scale the sensor's image: its place on the sensor is not known.
        header->offset_x = 0;
        header->offset_y = 0;
        header->binning = 0;
        header->bit_depth = bytes == 2 ? 0u : 8u;
        header->bit_shift = 0;
        m_writer->update();
        if( !m_problem.empty() )
        {
            m_problem.clear();
        }
    }

    bool decodeJpeg( const V4L2Camera::Frame& a_frame, uint8_t* a_out, uint32_t a_width, uint32_t a_height )
    {
        jpeg_decompress_struct info{};
        JpegError error{};
        info.err = jpeg_std_error( &error.m_manager );
        error.m_manager.error_exit = jpegExit;
        // Warnings (e.g. a frame cut short) are not worth a line per frame.
        error.m_manager.output_message = []( j_common_ptr ) {
        };

        if( setjmp( error.m_jump ) )
        {
            jpeg_destroy_decompress( &info );
            setProblemLocked( std::string( "Motion-JPEG frame not decoded: " ) + error.m_message );
            return false;
        }

        jpeg_create_decompress( &info );
        // UVC cameras often leave out the Huffman tables: libjpeg-turbo then uses the standard ones.
        jpeg_mem_src( &info, a_frame.m_data, static_cast< unsigned long >( a_frame.m_size ) );
        jpeg_read_header( &info, TRUE );
        info.out_color_space = JCS_RGB;
        info.dct_method = JDCT_ISLOW;
        jpeg_start_decompress( &info );
        if( info.output_width != a_width || info.output_height != a_height || info.output_components != 3 )
        {
            jpeg_destroy_decompress( &info );
            setProblemLocked( "Motion-JPEG frame of another size than the format" );
            return false;
        }

        while( info.output_scanline < info.output_height )
        {
            JSAMPROW row = a_out + std::size_t( info.output_scanline ) * a_width * 3;
            jpeg_read_scanlines( &info, &row, 1 );
        }

        jpeg_finish_decompress( &info );
        jpeg_destroy_decompress( &info );
        return true;
    }

    V4L2Capture* m_capture;
    std::size_t m_index;
    // Under m_mutex: the device, and what the threads share about it.
    std::mutex m_mutex;
    // Null while the camera is unplugged.
    std::unique_ptr< V4L2Camera > m_device;
    std::string m_streamName;
    // The camera as it was found, to find it again (its node may change).
    std::string m_path;
    std::string m_card;
    std::string m_driver;
    std::string m_busInfo;
    std::string m_serial;
    uint32_t m_wantFormat = 0;
    V4L2Camera::Size m_wantSize;
    V4L2Camera::Interval m_wantInterval;
    std::vector< camera_msgs::SetFeature > m_settings;
    // The features changed by themselves (the camera went or came back): the clients are told.
    bool m_notify = false;
    // The settings are set again after the first frame since the camera came back.
    bool m_setAgain = false;
    std::unique_ptr< sepia::Writer > m_writer;
    std::vector< v4l2_fmtdesc > m_formats;
    std::vector< v4l2_query_ext_ctrl > m_controls;
    std::map< uint32_t, std::string > m_classes;
    bool m_acquiring = false;
    uint32_t m_frameNumber = 0;
    std::string m_problem;
    std::thread m_thread;
};

V4L2Capture::V4L2Capture( int a_cameras )
    : m_cameraCount( a_cameras )
{
}

V4L2Capture::~V4L2Capture()
{
    stop();
    join();
}

void V4L2Capture::start()
{
    // /dev/video0, 1, ... in order; UVC cameras also have metadata nodes, which do not capture.
    for( const std::string& device : V4L2Camera::nodes() )
    {
        if( m_cameraCount > 0 && static_cast< int >( m_cameras.size() ) >= m_cameraCount )
        {
            break;
        }

        if( !V4L2Camera::isCapture( device ) )
        {
            continue;
        }

        try
        {
            m_cameras.push_back( std::make_unique< Camera >( this, m_cameras.size(), device ) );
            const camera_msgs::CameraEntry entry = m_cameras.back()->entry();
            std::cout << "V4L2: " << entry.name() << " (" << device << ") on stream " << entry.stream_name() << std::endl;
        }
        catch( const std::exception& a_error )
        {
            std::cerr << "V4L2: " << a_error.what() << std::endl;
        }
    }

    if( m_cameras.empty() )
    {
        std::cerr << "V4L2: no camera could be opened." << std::endl;
    }

    for( const auto& camera : m_cameras )
    {
        camera->run();
    }
}

void V4L2Capture::stop()
{
    m_terminate = true;
}

void V4L2Capture::join()
{
    for( const auto& camera : m_cameras )
    {
        camera->join();
    }
}

bool V4L2Capture::isTerminated()
{
    return m_terminate;
}

std::vector< FeatureCamera* > V4L2Capture::featureCameras()
{
    std::vector< FeatureCamera* > cameras;
    for( const auto& camera : m_cameras )
    {
        cameras.push_back( camera.get() );
    }

    return cameras;
}
