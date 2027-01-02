#include <araviscamera.h>
#include <araviscapture.h>
#include <arv.h>
#include <sepia/pixelformat.h>
#include <sepia/writer.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace
{
    // Frames in the stream's ring buffer, and Aravis buffers per camera.
    constexpr uint32_t sm_streamBuffers = 16;
    // Memory for the Aravis buffers of all cameras: as many buffers as fit, but at least 2 and at most 16 per camera.
    // USB3 Vision buffers count against Linux's limit for all USB programs together (usbcore.usbfs_memory_mb,
    // often 16 or 256 MB, shared with e.g. ZWO's SDK); past it every frame arrives incomplete.
    constexpr std::size_t sm_aravisMemory = 128u << 20;
    // Incomplete frames in a row before Status explains it.
    constexpr uint64_t sm_incompleteWarning = 10;
    // How long a camera's image waits for the other cameras' before the frame is published without them.
    constexpr auto sm_frameTimeout = std::chrono::seconds( 1 );
    // Aravis' wait for a buffer, so the thread notices stop() and changes.
    // How often the camera's thread looks for a received image.
    constexpr std::chrono::milliseconds sm_popInterval{ 2 };
    // How often a camera that was lost (unplugged) is looked for.
    constexpr std::chrono::seconds sm_reconnectInterval{ 2 };

    // The pixel formats the stream can carry, as V4L2's fourccs. Unpacked 10 to 14 bit values are shifted to the
    // top of 16 bits, as ZWO's RAW16 and V4L2's 16 bit formats are, unless the camera's ShiftBits is off; packed
    // formats are not supported.
    struct PixelFormat
    {
        const char* m_name;
        const char* m_alias;
        ArvPixelFormat m_arv;
        uint32_t m_fourcc;
        int m_bytes;
        int m_shift;
    };

    const PixelFormat sm_formats[] = {
        { "Mono8", "", ARV_PIXEL_FORMAT_MONO_8, V4L2_PIX_FMT_GREY, 1, 0 },
        { "Mono10", "", ARV_PIXEL_FORMAT_MONO_10, V4L2_PIX_FMT_Y16, 2, 6 },
        { "Mono12", "", ARV_PIXEL_FORMAT_MONO_12, V4L2_PIX_FMT_Y16, 2, 4 },
        { "Mono14", "", ARV_PIXEL_FORMAT_MONO_14, V4L2_PIX_FMT_Y16, 2, 2 },
        { "Mono16", "", ARV_PIXEL_FORMAT_MONO_16, V4L2_PIX_FMT_Y16, 2, 0 },
        { "BayerRG8", "", ARV_PIXEL_FORMAT_BAYER_RG_8, V4L2_PIX_FMT_SRGGB8, 1, 0 },
        { "BayerGR8", "", ARV_PIXEL_FORMAT_BAYER_GR_8, V4L2_PIX_FMT_SGRBG8, 1, 0 },
        { "BayerGB8", "", ARV_PIXEL_FORMAT_BAYER_GB_8, V4L2_PIX_FMT_SGBRG8, 1, 0 },
        { "BayerBG8", "", ARV_PIXEL_FORMAT_BAYER_BG_8, V4L2_PIX_FMT_SBGGR8, 1, 0 },
        { "BayerRG10", "", ARV_PIXEL_FORMAT_BAYER_RG_10, V4L2_PIX_FMT_SRGGB16, 2, 6 },
        { "BayerGR10", "", ARV_PIXEL_FORMAT_BAYER_GR_10, V4L2_PIX_FMT_SGRBG16, 2, 6 },
        { "BayerGB10", "", ARV_PIXEL_FORMAT_BAYER_GB_10, V4L2_PIX_FMT_SGBRG16, 2, 6 },
        { "BayerBG10", "", ARV_PIXEL_FORMAT_BAYER_BG_10, V4L2_PIX_FMT_SBGGR16, 2, 6 },
        { "BayerRG12", "", ARV_PIXEL_FORMAT_BAYER_RG_12, V4L2_PIX_FMT_SRGGB16, 2, 4 },
        { "BayerGR12", "", ARV_PIXEL_FORMAT_BAYER_GR_12, V4L2_PIX_FMT_SGRBG16, 2, 4 },
        { "BayerGB12", "", ARV_PIXEL_FORMAT_BAYER_GB_12, V4L2_PIX_FMT_SGBRG16, 2, 4 },
        { "BayerBG12", "", ARV_PIXEL_FORMAT_BAYER_BG_12, V4L2_PIX_FMT_SBGGR16, 2, 4 },
        { "BayerRG16", "", ARV_PIXEL_FORMAT_BAYER_RG_16, V4L2_PIX_FMT_SRGGB16, 2, 0 },
        { "BayerGR16", "", ARV_PIXEL_FORMAT_BAYER_GR_16, V4L2_PIX_FMT_SGRBG16, 2, 0 },
        { "BayerGB16", "", ARV_PIXEL_FORMAT_BAYER_GB_16, V4L2_PIX_FMT_SGBRG16, 2, 0 },
        { "BayerBG16", "", ARV_PIXEL_FORMAT_BAYER_BG_16, V4L2_PIX_FMT_SBGGR16, 2, 0 },
        { "RGB8", "RGB8Packed", ARV_PIXEL_FORMAT_RGB_8_PACKED, V4L2_PIX_FMT_RGB24, 3, 0 },
        { "BGR8", "BGR8Packed", ARV_PIXEL_FORMAT_BGR_8_PACKED, V4L2_PIX_FMT_BGR24, 3, 0 },
    };

    const PixelFormat* findFormat( ArvPixelFormat a_format )
    {
        for( const PixelFormat& format : sm_formats )
        {
            if( format.m_arv == a_format )
            {
                return &format;
            }
        }

        return nullptr;
    }

    const PixelFormat* findFormat( const std::string& a_name )
    {
        for( const PixelFormat& format : sm_formats )
        {
            if( a_name == format.m_name || a_name == format.m_alias )
            {
                return &format;
            }
        }

        return nullptr;
    }

    // GenICam features the capture handles itself: acquisition is started and stopped with its "Video" feature.
    const std::set< std::string > sm_hidden = { "AcquisitionStart", "AcquisitionStop", "AcquisitionAbort", "AcquisitionMode",
                                                "TLParamsLocked" };

    camera_msgs::Feature captureFeature( const std::string& a_name, const std::string& a_display, const std::string& a_description,
                                         camera_msgs::FeatureType a_type, bool a_writable )
    {
        camera_msgs::Feature feature;
        feature.set_name( a_name );
        feature.set_display_name( a_display );
        feature.set_description( a_description );
        feature.set_category( "Capture" );
        feature.set_type( a_type );
        feature.set_readable( true );
        feature.set_writable( a_writable );
        feature.set_available( true );
        feature.set_is_volatile( true );
        return feature;
    }
}

class AravisCapture::Camera : public FeatureCamera
{
public:
    Camera( AravisCapture* a_capture, std::size_t a_index, const std::string& a_device )
        : m_capture( a_capture )
        , m_index( a_index )
        , m_device( a_device )
        , m_camera( std::make_unique< AravisCamera >( a_device ) )
    {
        m_vendor = m_camera->vendor();
        m_model = m_camera->model();
        m_serial = m_camera->serialNumber();
        m_camera->maxSize( m_maxWidth, m_maxHeight );
        // The largest pixel the camera can send in a format the stream supports.
        camera_msgs::Features formats;
        m_camera->addFeatures( formats, false, []( camera_msgs::Feature& a_feature )
        { return a_feature.name() == "PixelFormat"; } );
        for( const camera_msgs::Feature& feature : formats.features() )
        {
            for( const camera_msgs::EnumEntry& entry : feature.entries() )
            {
                if( const PixelFormat* format = findFormat( entry.name() ) )
                {
                    m_maxBytes = std::max( m_maxBytes, format->m_bytes );
                }
            }
        }

        prepareCamera();
    }

    camera_msgs::CameraEntry entry() const override
    {
        camera_msgs::CameraEntry entry;
        const std::string name = ( m_vendor + " " + m_model );
        entry.set_name( name == " " ? m_device : name );
        entry.set_model( m_model );
        entry.set_serial_number( m_serial );
        entry.set_stream_name( "ARAVIS" );
        entry.set_image_index( static_cast< uint32_t >( m_index ) );
        return entry;
    }

    void features( camera_msgs::Features& a_out, bool a_volatileOnly ) override
    {
        std::lock_guard< std::mutex > control( m_controlMutex );
        camera_msgs::Feature video = captureFeature( "Video", "Video", "Acquires and publishes frames", camera_msgs::BOOLEAN, true );
        video.set_bool_value( m_acquiring );
        *a_out.add_features() = video;
        camera_msgs::Feature frames = captureFeature( "FramesDelivered", "Frames delivered", "Images received since SensorInterface started",
                                                      camera_msgs::INTEGER, false );
        frames.set_int_value( static_cast< int64_t >( m_frames ) );
        *a_out.add_features() = frames;
        camera_msgs::Feature incomplete = captureFeature( "IncompleteFrames", "Incomplete frames", "Images lost or received incomplete",
                                                          camera_msgs::INTEGER, false );
        incomplete.set_int_value( static_cast< int64_t >( m_incomplete ) );
        *a_out.add_features() = incomplete;
        camera_msgs::Feature status = captureFeature( "Status", "Status", "Why images are not published, if they are not", camera_msgs::STRING,
                                                      false );
        {
            std::lock_guard< std::mutex > lock( m_problemMutex );
            status.set_string_value( m_problem.empty() ? "OK" : m_problem );
        }

        *a_out.add_features() = status;
        camera_msgs::Feature shift = captureFeature( "ShiftBits", "Shift to 16 bit",
                                                     "10 to 14 bit pixel formats with their bits at the top of 16 bits, else their own values "
                                                     "(e.g. 0 to 4095 for 12 bits)",
                                                     camera_msgs::BOOLEAN, true );
        shift.set_bool_value( m_shiftBits );
        shift.set_has_default( true );
        shift.set_bool_default( true );
        *a_out.add_features() = shift;
        if( !m_camera )
        {
            // Disconnected: only the capture's own features, until it is back.
            return;
        }

        m_camera->addFeatures( a_out, a_volatileOnly,
                               []( camera_msgs::Feature& a_feature )
        {
            if( sm_hidden.count( a_feature.name() ) )
            {
                return false;
            }

            // The standard features captures record: SFNC's names, and older cameras' *Abs and *Raw ones (a camera
            // with both gives both the role; clients take the first).
            static const std::map< std::string, camera_msgs::FeatureRole > sm_roles = {
                { "ExposureTime", camera_msgs::EXPOSURE_TIME }, { "ExposureTimeAbs", camera_msgs::EXPOSURE_TIME },
                { "Gain", camera_msgs::GAIN }, { "GainRaw", camera_msgs::GAIN },
                { "BlackLevel", camera_msgs::OFFSET }, { "BlackLevelRaw", camera_msgs::OFFSET },
                { "DeviceTemperature", camera_msgs::SENSOR_TEMPERATURE }, { "SensorTemperature", camera_msgs::SENSOR_TEMPERATURE },
                { "BinningHorizontal", camera_msgs::BINNING } };
            if( const auto role = sm_roles.find( a_feature.name() ); role != sm_roles.end() )
            {
                a_feature.set_role( role->second );
            }

            if( a_feature.name() == "PixelFormat" )
            {
                // Only the formats the stream can carry (the current one stays shown).
                auto* entries = a_feature.mutable_entries();
                for( int i = entries->size() - 1; i >= 0; i-- )
                {
                    if( !findFormat( entries->Get( i ).name() ) )
                    {
                        entries->DeleteSubrange( i, 1 );
                    }
                }
            }

            return true;
        } );
    }

    void set( const camera_msgs::SetFeature& a_msg, Done a_done ) override
    {
        std::string error;
        {
            std::lock_guard< std::mutex > control( m_controlMutex );
            std::unique_lock< std::mutex > lock = lockForChange();
            try
            {
                applyLocked( a_msg );
                resumeLocked();
            }
            catch( const std::exception& a_error )
            {
                error = a_error.what();
                try
                {
                    resumeLocked();
                }
                catch( const std::exception& a_restartError )
                {
                    error += std::string( "; acquisition did not restart: " ) + a_restartError.what();
                }
            }
        }

        a_done( error );
    }

    // All under one lock: the acquisition, if stopped for one of them, starts again only after the last, so no
    // frame has only some of the changes (e.g. a new size at the old offset).
    void setAll( const camera_msgs::SetFeatures& a_msg, Done a_done ) override
    {
        std::string error;
        {
            std::lock_guard< std::mutex > control( m_controlMutex );
            std::unique_lock< std::mutex > lock = lockForChange();
            try
            {
                // GenICam checks each value against the others' current ones (a wider image may first need a
                // smaller offset): what the camera refuses is tried again after the rest, while that sets more.
                std::vector< const camera_msgs::SetFeature* > pending;
                for( const camera_msgs::SetFeature& feature : a_msg.features() )
                {
                    pending.push_back( &feature );
                }

                while( !pending.empty() )
                {
                    std::vector< const camera_msgs::SetFeature* > refused;
                    std::string refusal;
                    for( const camera_msgs::SetFeature* feature : pending )
                    {
                        try
                        {
                            applyLocked( *feature );
                        }
                        catch( const std::exception& a_error )
                        {
                            refused.push_back( feature );
                            refusal = feature->name() + ": " + a_error.what();
                        }
                    }

                    if( refused.size() == pending.size() )
                    {
                        throw std::runtime_error( refusal );
                    }

                    pending = std::move( refused );
                }

                resumeLocked();
            }
            catch( const std::exception& a_error )
            {
                error = a_error.what();
                try
                {
                    resumeLocked();
                }
                catch( const std::exception& a_restartError )
                {
                    error += std::string( "; acquisition did not restart: " ) + a_restartError.what();
                }
            }
        }

        a_done( error );
    }

    // Starts the camera at SensorInterface's start, as before.
    void begin()
    {
        std::lock_guard< std::mutex > control( m_controlMutex );
        std::unique_lock< std::mutex > lock = lockForChange();
        m_acquiring = true;
        resumeLocked();
    }

    void end()
    {
        std::lock_guard< std::mutex > control( m_controlMutex );
        std::unique_lock< std::mutex > lock = lockForChange();
        m_acquiring = false;
        try
        {
            haltLocked();
        }
        catch( const std::exception& )
        {
        }

        closeStreamLocked();
    }

    void setProblem( const std::string& a_problem )
    {
        std::lock_guard< std::mutex > lock( m_problemMutex );
        if( a_problem != m_problem && !a_problem.empty() )
        {
            std::cerr << "ARAVIS camera " << m_index << ": " << a_problem << std::endl;
        }

        m_problem = a_problem;
    }

    // The camera's thread: hands each received image to the capture, and opens the camera again when it was lost.
    void run()
    {
        while( !m_capture->m_terminate )
        {
            if( m_lost )
            {
                lose();
                continue;
            }

            if( !m_connected )
            {
                waitAndReconnect();
                continue;
            }

            std::unique_lock< std::mutex > lock( m_mutex );
            if( m_waiting || !m_stream || !m_running )
            {
                lock.unlock();
                std::this_thread::sleep_for( std::chrono::milliseconds( m_waiting ? 1 : 20 ) );
                continue;
            }

            // Not arv_stream_timeout_pop_buffer: with a waiting pop in this thread, a USB3 Vision camera (FLIR Blackfly S)
            // often sent only incomplete frames after a stream restart (pixel format change) until it was reset.
            ArvBuffer* buffer = arv_stream_try_pop_buffer( m_stream );
            if( !buffer )
            {
                lock.unlock();
                std::this_thread::sleep_for( sm_popInterval );
                continue;
            }

            if( arv_buffer_get_status( buffer ) == ARV_BUFFER_STATUS_SUCCESS &&
                arv_buffer_get_payload_type( buffer ) == ARV_BUFFER_PAYLOAD_TYPE_IMAGE )
            {
                m_frames++;
                m_incompleteInARow = 0;
                m_capture->deliver( this, buffer );
            }
            else
            {
                m_incomplete++;
                if( ++m_incompleteInARow == sm_incompleteWarning )
                {
                    setProblem( "only incomplete frames (status " + std::to_string( arv_buffer_get_status( buffer ) ) +
                                "); for USB3 cameras, raise usbcore.usbfs_memory_mb" );
                }
            }

            arv_stream_push_buffer( m_stream, buffer );
        }
    }

    AravisCapture* m_capture;
    std::size_t m_index;
    std::string m_device;
    std::unique_ptr< AravisCamera > m_camera;
    std::string m_vendor;
    std::string m_model;
    std::string m_serial;
    int m_maxWidth = 0;
    int m_maxHeight = 0;
    int m_maxBytes = 1;
    std::atomic_bool m_acquiring{ false };
    // False from the camera's loss until it is open again; its image is then not waited for.
    std::atomic_bool m_connected{ true };
    std::atomic< uint64_t > m_frames{ 0 };
    std::atomic< uint64_t > m_incomplete{ 0 };
    // 10 to 14 bit values at the top of 16 bits (else their own values).
    std::atomic_bool m_shiftBits{ true };
    uint32_t m_frameNumber = 0;
    uint64_t m_incompleteInARow = 0;
    std::thread m_thread;

private:
    // Called for a camera just opened.
    void prepareCamera()
    {
        // Only noted here: Aravis calls it from its own threads, and the camera's thread does the rest.
        m_camera->onControlLost( [ this ]
                                 { m_lost = true; } );
        if( arv_camera_is_gv_device( m_camera->handle() ) )
        {
            GError* error = nullptr;
            arv_camera_gv_auto_packet_size( m_camera->handle(), &error );
            g_clear_error( &error );
        }
    }

    // The camera was lost: closes it, so it can be opened again when it is back.
    void lose()
    {
        {
            std::lock_guard< std::mutex > control( m_controlMutex );
            std::unique_lock< std::mutex > lock = lockForChange();
            m_lost = false;
            m_connected = false;
            m_running = false;
            // Not stopped first: the camera does not answer. The stream goes before the camera it uses.
            if( m_stream )
            {
                g_object_unref( m_stream );
                m_stream = nullptr;
            }

            m_camera.reset();
        }

        setProblem( "disconnected; waiting for it to be connected again" );
        // The frame being written no longer waits for this camera's image.
        m_capture->publishIfComplete();
        changed();
    }

    // Looks for the camera every sm_reconnectInterval, until it is back or the capture stops.
    void waitAndReconnect()
    {
        const auto next = std::chrono::steady_clock::now() + sm_reconnectInterval;
        while( !m_capture->m_terminate && std::chrono::steady_clock::now() < next )
        {
            std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        }

        if( m_capture->m_terminate )
        {
            return;
        }

        // The same camera: the device ID has its serial number.
        const std::vector< std::string > devices = AravisCamera::getList();
        if( std::find( devices.begin(), devices.end(), m_device ) == devices.end() )
        {
            return;
        }

        std::unique_ptr< AravisCamera > camera;
        try
        {
            camera = std::make_unique< AravisCamera >( m_device );
        }
        catch( const std::exception& a_error )
        {
            setProblem( std::string( "disconnected; found again, but cannot open it yet: " ) + a_error.what() );
            return;
        }

        std::string problem;
        {
            std::lock_guard< std::mutex > control( m_controlMutex );
            std::unique_lock< std::mutex > lock = lockForChange();
            m_camera = std::move( camera );
            prepareCamera();
            const std::string notRestored = restoreLocked();
            if( !notRestored.empty() )
            {
                problem = "connected again; settings not restored: " + notRestored;
            }

            m_connected = true;
            try
            {
                resumeLocked();
            }
            catch( const std::exception& a_error )
            {
                problem = std::string( "connected again, but cannot start: " ) + a_error.what();
            }
        }

        std::cout << "ARAVIS camera " << m_index << ": " << m_device << " connected again" << std::endl;
        setProblem( problem );
        changed();
    }

    // Remembers a change, to set it again when the camera is reconnected (it may have lost power, and with it its
    // settings). The latest value of each feature, in the order they were set; commands are not repeated.
    void rememberLocked( const camera_msgs::SetFeature& a_msg )
    {
        if( m_camera->isCommand( a_msg.name() ) )
        {
            return;
        }

        const auto same = [ & ]( const camera_msgs::SetFeature& a_setting )
        { return a_setting.name() == a_msg.name() && a_setting.set_auto() == a_msg.set_auto(); };
        m_settings.erase( std::remove_if( m_settings.begin(), m_settings.end(), same ), m_settings.end() );
        m_settings.push_back( a_msg );
    }

    // Sets the remembered changes on the camera just opened (not acquiring), retrying what it refuses after the
    // rest, as setAll() does. The names of those it refused to the end, or empty.
    std::string restoreLocked()
    {
        std::vector< const camera_msgs::SetFeature* > pending;
        for( const camera_msgs::SetFeature& setting : m_settings )
        {
            pending.push_back( &setting );
        }

        while( !pending.empty() )
        {
            std::vector< const camera_msgs::SetFeature* > refused;
            for( const camera_msgs::SetFeature* setting : pending )
            {
                try
                {
                    m_camera->setFeature( *setting );
                }
                catch( const std::exception& )
                {
                    refused.push_back( setting );
                }
            }

            if( refused.size() == pending.size() )
            {
                break;
            }

            pending = std::move( refused );
        }

        std::string names;
        for( const camera_msgs::SetFeature* setting : pending )
        {
            names += ( names.empty() ? "" : ", " ) + setting->name();
        }

        return names;
    }

    // Takes the camera from its thread, which holds it while it waits for an image.
    std::unique_lock< std::mutex > lockForChange()
    {
        m_waiting = true;
        std::unique_lock< std::mutex > lock( m_mutex );
        m_waiting = false;
        return lock;
    }

    // One change, with the lock held; the acquisition may be left stopped (resumeLocked() starts it again).
    void applyLocked( const camera_msgs::SetFeature& a_msg )
    {
        if( a_msg.name() == "ShiftBits" )
        {
            m_shiftBits = a_msg.bool_value();
        }
        else if( a_msg.name() == "Video" )
        {
            m_acquiring = a_msg.bool_value();
            if( !m_acquiring )
            {
                haltLocked();
                m_capture->publishIfComplete();
            }
        }
        else
        {
            setGenicamLocked( a_msg );
        }
    }

    // Sets a GenICam feature; settings GenICam locks during acquisition (size, pixel format, ...) are set with the
    // acquisition stopped, and the stream gets new buffers when the frame size changes.
    void setGenicamLocked( const camera_msgs::SetFeature& a_msg )
    {
        if( !m_camera )
        {
            throw std::runtime_error( "the camera is disconnected" );
        }

        if( m_running && m_camera->isLocked( a_msg.name() ) )
        {
            haltLocked();
        }

        try
        {
            m_camera->setFeature( a_msg );
        }
        catch( const std::exception& )
        {
            // Some cameras refuse the change while acquiring without saying it is locked.
            if( !m_running )
            {
                throw;
            }

            haltLocked();
            m_camera->setFeature( a_msg );
        }

        rememberLocked( a_msg );

        // New buffers for a new frame size.
        if( m_stream && m_camera->payload() != m_payload )
        {
            haltLocked();
            closeStreamLocked();
        }
    }

    void openStreamLocked()
    {
        GError* error = nullptr;
        ArvStream* stream = arv_camera_create_stream( m_camera->handle(), nullptr, nullptr, &error );
        if( error || !stream )
        {
            const std::string message = error ? error->message : "cannot create the stream";
            g_clear_error( &error );
            throw std::runtime_error( message );
        }

        m_payload = m_camera->payload();
        const std::size_t budget = sm_aravisMemory / std::max< std::size_t >( 1, m_capture->m_cameras.size() );
        const std::size_t count = std::clamp< std::size_t >( budget / std::max< std::size_t >( 1, m_payload ), 2, 16 );
        for( std::size_t i = 0; i < count; i++ )
        {
            // Owned by the stream from here on.
            arv_stream_push_buffer( stream, arv_buffer_new( m_payload, nullptr ) );
        }

        m_stream = stream;
    }

    void closeStreamLocked()
    {
        if( m_stream )
        {
            m_camera->disableUsbStream();
            g_object_unref( m_stream );
            m_stream = nullptr;
        }
    }

    // Stops the camera's acquisition, keeping m_acquiring (what the user wants).
    void haltLocked()
    {
        if( m_running )
        {
            m_running = false;
            m_camera->stopAcquisition();
        }
    }

    // Starts the acquisition again if the user wants it.
    void resumeLocked()
    {
        if( !m_acquiring || m_running || !m_connected )
        {
            return;
        }

        if( !m_stream )
        {
            openStreamLocked();
        }

        m_camera->startAcquisition();
        m_running = true;
    }

    std::mutex m_controlMutex;
    std::mutex m_mutex;
    std::atomic_bool m_waiting{ false };
    ArvStream* m_stream = nullptr;
    std::size_t m_payload = 0;
    // Whether the camera acquires now (false while settings are changed).
    bool m_running = false;
    std::mutex m_problemMutex;
    std::string m_problem;
    // Set by Aravis (control-lost) when the camera is lost; the camera's thread then closes it.
    std::atomic_bool m_lost{ false };
    // The changes made to the camera, to set again when it is reconnected (see rememberLocked).
    std::vector< camera_msgs::SetFeature > m_settings;
};

AravisCapture::AravisCapture( std::size_t a_cameras )
    : m_cameraCount( a_cameras )
{
}

AravisCapture::~AravisCapture()
{
    stop();
    join();
}

void AravisCapture::start()
{
    // Waits for a camera if none can be opened yet (e.g. not plugged in), until stop(). The stream is made for the
    // cameras found now; a camera that is lost later is opened again when it is back (see Camera::run).
    for( bool first = true; m_cameras.empty() && !m_terminate; first = false )
    {
        if( !first )
        {
            const auto next = std::chrono::steady_clock::now() + sm_reconnectInterval;
            while( !m_terminate && std::chrono::steady_clock::now() < next )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

        const std::vector< std::string > devices = AravisCamera::getList();
        for( const std::string& device : devices )
        {
            std::cout << "ARAVIS: found " << device << std::endl;
        }

        for( std::size_t i = 0; i < devices.size() && m_cameras.size() < m_cameraCount; i++ )
        {
            try
            {
                m_cameras.push_back( std::make_unique< Camera >( this, m_cameras.size(), devices[ i ] ) );
            }
            catch( const std::exception& a_error )
            {
                std::cerr << "ARAVIS: cannot open " << devices[ i ] << ": " << a_error.what() << std::endl;
            }
        }

        if( m_cameras.empty() && first )
        {
            std::cerr << "ARAVIS: no camera could be opened; waiting for one." << std::endl;
        }
    }

    if( m_cameras.empty() )
    {
        return;
    }

    // Room for the largest image of every camera, in its largest supported pixel format.
    int width = 0;
    int height = 0;
    int bytes = 1;
    for( const auto& camera : m_cameras )
    {
        width = std::max( width, camera->m_maxWidth );
        height = std::max( height, camera->m_maxHeight );
        bytes = std::max( bytes, camera->m_maxBytes );
    }

    m_writer = std::make_unique< sepia::Writer >( "ARAVIS", static_cast< uint32_t >( m_cameras.size() ), width, height, bytes * 8,
                                                  sm_streamBuffers );
    m_writer->setRemoveOnExit( true );
    m_delivered.assign( m_cameras.size(), false );
    for( const auto& camera : m_cameras )
    {
        std::cout << "ARAVIS: " << camera->entry().name() << " (" << camera->m_device << ", up to " << camera->m_maxWidth << "x"
                  << camera->m_maxHeight << ") is image " << camera->m_index << " of stream ARAVIS" << std::endl;
        try
        {
            camera->begin();
        }
        catch( const std::exception& a_error )
        {
            camera->setProblem( std::string( "cannot start: " ) + a_error.what() );
        }

        camera->m_thread = std::thread( &Camera::run, camera.get() );
    }
}

void AravisCapture::stop()
{
    m_terminate = true;
    m_published.notify_all();
}

void AravisCapture::join()
{
    for( const auto& camera : m_cameras )
    {
        if( camera->m_thread.joinable() )
        {
            camera->m_thread.join();
            camera->end();
        }
    }
}

bool AravisCapture::isTerminated()
{
    return m_terminate;
}

std::vector< FeatureCamera* > AravisCapture::featureCameras()
{
    std::vector< FeatureCamera* > cameras;
    for( const auto& camera : m_cameras )
    {
        cameras.push_back( camera.get() );
    }

    return cameras;
}

void AravisCapture::publishLocked()
{
    m_writer->update();
    std::fill( m_delivered.begin(), m_delivered.end(), false );
    m_published.notify_all();
}

void AravisCapture::deliver( Camera* a_camera, ArvBuffer* a_buffer )
{
    const PixelFormat* format = findFormat( arv_buffer_get_image_pixel_format( a_buffer ) );
    if( !format )
    {
        char text[ 64 ];
        std::snprintf( text, sizeof( text ), "pixel format 0x%08x is not supported",
                       static_cast< unsigned >( arv_buffer_get_image_pixel_format( a_buffer ) ) );
        a_camera->setProblem( text );
        return;
    }

    std::size_t size = 0;
    const auto* data = static_cast< const unsigned char* >( arv_buffer_get_image_data( a_buffer, &size ) );
    const int width = arv_buffer_get_image_width( a_buffer );
    const int height = arv_buffer_get_image_height( a_buffer );
    gint paddingX = 0;
    gint paddingY = 0;
    arv_buffer_get_image_padding( a_buffer, &paddingX, &paddingY );
    const std::size_t row = static_cast< std::size_t >( width ) * format->m_bytes;
    const std::size_t stride = row + std::max( 0, paddingX );
    if( !data || width <= 0 || height <= 0 || size < stride * ( height - 1 ) + row )
    {
        a_camera->setProblem( "image smaller than its size" );
        return;
    }

    std::unique_lock< std::mutex > lock( m_publishMutex );
    const std::size_t id = a_camera->m_index;
    // This camera's image of the frame is still waiting for the other cameras': publish without them after a while.
    if( !m_published.wait_for( lock, sm_frameTimeout, [ & ]
    { return !m_delivered[ id ] || m_terminate; } ) )
    {
        publishLocked();
    }

    if( m_terminate )
    {
        return;
    }

    if( !m_writer->setSize( id, width, height, format->m_bytes * 8 ) )
    {
        a_camera->setProblem( "image larger than the stream's buffer" );
        return;
    }

    auto* target = reinterpret_cast< unsigned char* >( m_writer->getAddress( id ) );
    const int shift = a_camera->m_shiftBits ? format->m_shift : 0;
    for( int y = 0; y < height; y++ )
    {
        const unsigned char* source = data + y * stride;
        unsigned char* destination = target + y * row;
        if( shift == 0 )
        {
            std::memcpy( destination, source, row );
        }
        else
        {
            const auto* in = reinterpret_cast< const uint16_t* >( source );
            auto* out = reinterpret_cast< uint16_t* >( destination );
            for( int x = 0; x < width; x++ )
            {
                out[ x ] = static_cast< uint16_t >( in[ x ] << shift );
            }
        }
    }

    sepia::Stream::image_header_t* header = m_writer->getHeader( id );
    header->fourcc = format->m_fourcc;
    header->channels = format->m_bytes == 3 ? 3 : 1;
    header->frame_number = ++a_camera->m_frameNumber;
    header->frame_counter = a_camera->m_frameNumber;
    const uint64_t timestamp = arv_buffer_get_system_timestamp( a_buffer );
    header->tv_sec = static_cast< uint32_t >( timestamp / 1000000000 );
    header->tv_usec = static_cast< uint32_t >( ( timestamp % 1000000000 ) / 1000 );
    // Where the frame is on the sensor, as the camera sent it with the frame.
    header->offset_x = static_cast< uint32_t >( std::max( 0, arv_buffer_get_image_x( a_buffer ) ) );
    header->offset_y = static_cast< uint32_t >( std::max( 0, arv_buffer_get_image_y( a_buffer ) ) );
    header->binning = static_cast< uint32_t >( a_camera->m_camera->binning() );
    // The sensor's bits (16 less the shift to the top), and how far they were shifted. A 16 bit format may hold
    // fewer bits (the viewer then finds them from the values): unknown.
    header->bit_depth = format->m_bytes != 2 ? 8u : format->m_shift > 0 ? static_cast< uint32_t >( 16 - format->m_shift )
                                                                        : 0u;
    header->bit_shift = static_cast< uint32_t >( shift );
    a_camera->setProblem( "" );
    m_delivered[ id ] = true;

    if( completeLocked() )
    {
        publishLocked();
    }
}

bool AravisCapture::completeLocked() const
{
    bool any = false;
    for( std::size_t i = 0; i < m_cameras.size(); i++ )
    {
        if( m_cameras[ i ]->m_acquiring && m_cameras[ i ]->m_connected && !m_delivered[ i ] )
        {
            return false;
        }

        any = any || m_delivered[ i ];
    }

    return any;
}

void AravisCapture::publishIfComplete()
{
    std::lock_guard< std::mutex > lock( m_publishMutex );
    if( m_writer && completeLocked() )
    {
        publishLocked();
    }
}
