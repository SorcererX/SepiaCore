// ZWO's ASI SDK API (ASICamera2.h) for cameras opened by SensorInterface (--interface ASI): built as
// libASICamera2.so, it replaces ZWO's library for programs written for the SDK, also Windows programs in Wine
// through winebridge-zwo-asicamera2. Frames come from the camera's SepiaStream; settings and commands go over SepiaComm
// as camera_msgs.proto's generic features, the same ones Cuttlefish uses.
//
// Differences from ZWO's library:
//  - ASISetID, dark subtraction, trigger modes and GPS are not supported (they return errors).
//  - ASIGetControlValue and ASIGetDroppedFrames answer from values at most about a second old.
//  - ASIGetProductIDs returns no IDs; ASICameraCheck accepts any ZWO USB ID.
//
// Set ASI_SEPIA_TRACE=1 to log calls to stderr.
// The library is built with hidden symbols: only ZWO's API, declared here, is exported.
#pragma GCC visibility push( default )
#include "ASICamera2.h"
#pragma GCC visibility pop
#include "asiclient.h"
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
    using Camera = AsiClient::Camera;
    using Clock = AsiClient::Clock;

    // How old cached features may get before they are asked for again; while an exposure runs, its status is
    // asked for more often (SensorInterface also reports when it ends).
    constexpr auto sm_cacheAge = std::chrono::milliseconds( 1000 );
    constexpr auto sm_exposureCacheAge = std::chrono::milliseconds( 100 );
    // Answers to requests SensorInterface handles at once.
    constexpr int sm_requestMs = 2000;
    // Readers wait in slices, so a closed camera or stopped video ends the wait.
    constexpr int sm_waitSliceMs = 200;
    constexpr int sm_zwoVendorId = 0x03c3;

    // SensorInterface's feature names for ZWO's image types, guide directions and exposure states, in ZWO's order.
    const char* const sm_imageTypes[] = { "RAW8", "RGB24", "RAW16", "Y8" };
    const char* const sm_guides[] = { "GuideNorth", "GuideSouth", "GuideEast", "GuideWest" };
    const char* const sm_exposureStates[] = { "Idle", "Exposing", "Done", "Failed" };
    const char* const sm_bayerPatterns[] = { "RG", "BG", "GR", "GB" };
    // SensorInterface's texts for ZWO's errors, by ASI_ERROR_CODE.
    const char* const sm_errors[] = { "",
                                      "invalid index",
                                      "invalid camera ID",
                                      "invalid control type",
                                      "camera closed",
                                      "camera removed",
                                      "invalid path",
                                      "invalid file format",
                                      "invalid size",
                                      "invalid image type",
                                      "start position out of the sensor",
                                      "timeout",
                                      "stop capture first",
                                      "buffer too small",
                                      "video is running",
                                      "an exposure is running",
                                      "general error (value out of range?)",
                                      "invalid mode" };

    void trace( const char* a_format, ... )
    {
        static const bool enabled = []
        {
            const char* setting = std::getenv( "ASI_SEPIA_TRACE" );
            return setting && *setting && *setting != '0';
        }();
        if( !enabled )
        {
            return;
        }

        va_list args;
        va_start( args, a_format );
        std::fputs( "asi-sepia: ", stderr );
        std::vfprintf( stderr, a_format, args );
        std::fputc( '\n', stderr );
        va_end( args );
    }

    AsiClient& client()
    {
        return AsiClient::instance();
    }

    int bytesPerPixel( int a_imageType )
    {
        return a_imageType == ASI_IMG_RGB24 ? 3 : a_imageType == ASI_IMG_RAW16 ? 2
                                                                               : 1;
    }

    // The index of a_name in a_names, or -1.
    template< std::size_t N >
    int indexOf( const char* const ( &a_names )[ N ], const std::string& a_name )
    {
        for( std::size_t i = 0; i < N; i++ )
        {
            if( a_name == a_names[ i ] )
            {
                return static_cast< int >( i );
            }
        }

        return -1;
    }

    // ZWO's error code for SensorInterface's error text (several settings: "<name>: <error>").
    ASI_ERROR_CODE errorCode( const std::string& a_error )
    {
        if( a_error.empty() )
        {
            return ASI_SUCCESS;
        }

        if( a_error == "no such camera" )
        {
            return ASI_ERROR_INVALID_ID;
        }

        for( std::size_t code = 1; code < std::size( sm_errors ); code++ )
        {
            const std::size_t length = std::strlen( sm_errors[ code ] );
            if( a_error.size() >= length && a_error.compare( a_error.size() - length, length, sm_errors[ code ] ) == 0 )
            {
                return static_cast< ASI_ERROR_CODE >( code );
            }
        }

        return ASI_ERROR_GENERAL_ERROR;
    }

    // The cached features (call with the client's mutex held).
    const camera_msgs::Feature* findFeature( const Camera* a_camera, const std::string& a_name )
    {
        auto it = a_camera->m_features.find( a_name );
        return it == a_camera->m_features.end() ? nullptr : &it->second;
    }

    int64_t integer( const Camera* a_camera, const std::string& a_name )
    {
        const camera_msgs::Feature* feature = findFeature( a_camera, a_name );
        return feature ? feature->int_value() : 0;
    }

    double real( const Camera* a_camera, const std::string& a_name )
    {
        const camera_msgs::Feature* feature = findFeature( a_camera, a_name );
        return feature ? feature->float_value() : 0.0;
    }

    bool boolean( const Camera* a_camera, const std::string& a_name )
    {
        const camera_msgs::Feature* feature = findFeature( a_camera, a_name );
        return feature && feature->bool_value();
    }

    ASI_BOOL asiBool( const Camera* a_camera, const std::string& a_name )
    {
        return boolean( a_camera, a_name ) ? ASI_TRUE : ASI_FALSE;
    }

    std::string text( const Camera* a_camera, const std::string& a_name )
    {
        const camera_msgs::Feature* feature = findFeature( a_camera, a_name );
        return feature ? feature->string_value() : std::string();
    }

    // Whether an enumeration feature has the entry.
    bool hasEntry( const Camera* a_camera, const std::string& a_name, const std::string& a_entry )
    {
        const camera_msgs::Feature* feature = findFeature( a_camera, a_name );
        if( feature )
        {
            for( const auto& entry : feature->entries() )
            {
                if( entry.name() == a_entry )
                {
                    return true;
                }
            }
        }

        return false;
    }

    // The image format, from the features (in binned pixels, as ZWO's SDK counts).
    struct Format
    {
        int m_width = 0;
        int m_height = 0;
        int m_bin = 1;
        int m_imageType = ASI_IMG_RAW8;
        int m_startX = 0;
        int m_startY = 0;
    };

    Format format( const Camera* a_camera )
    {
        Format format;
        format.m_width = static_cast< int >( integer( a_camera, "Width" ) );
        format.m_height = static_cast< int >( integer( a_camera, "Height" ) );
        format.m_bin = std::max( 1, std::atoi( text( a_camera, "Binning" ).c_str() ) );
        format.m_imageType = std::max( 0, indexOf( sm_imageTypes, text( a_camera, "PixelFormat" ) ) );
        format.m_startX = static_cast< int >( integer( a_camera, "OffsetX" ) );
        format.m_startY = static_cast< int >( integer( a_camera, "OffsetY" ) );
        return format;
    }

    ASI_EXPOSURE_STATUS exposureStatus( const Camera* a_camera )
    {
        const int status = indexOf( sm_exposureStates, text( a_camera, "ExposureStatus" ) );
        return status < 0 ? ASI_EXP_IDLE : static_cast< ASI_EXPOSURE_STATUS >( status );
    }

    // ZWO's control of a type, or nullptr.
    const camera_msgs::Feature* findControl( const Camera* a_camera, int a_controlType )
    {
        for( const std::string& name : a_camera->m_controls )
        {
            const camera_msgs::Feature* feature = findFeature( a_camera, name );
            if( feature && feature->has_native_id() && feature->native_id() == a_controlType )
            {
                return feature;
            }
        }

        return nullptr;
    }

    // ZWO's values of a control, which SensorInterface gives as the feature's type: temperatures in degrees (ZWO:
    // tenths), 0/1 controls as booleans, the flip as an enumeration in ZWO's order.
    double nativeScale( const camera_msgs::Feature& a_feature )
    {
        return a_feature.native_id() == ASI_TEMPERATURE ? 10.0 : 1.0;
    }

    long entryIndex( const camera_msgs::Feature& a_feature, const std::string& a_name )
    {
        for( int i = 0; i < a_feature.entries_size(); i++ )
        {
            if( a_feature.entries( i ).name() == a_name )
            {
                return i;
            }
        }

        return 0;
    }

    long nativeValue( const camera_msgs::Feature& a_feature )
    {
        switch( a_feature.type() )
        {
            case camera_msgs::FLOAT:
                return std::lround( a_feature.float_value() * nativeScale( a_feature ) );
            case camera_msgs::BOOLEAN:
                return a_feature.bool_value() ? 1 : 0;
            case camera_msgs::ENUMERATION:
                return entryIndex( a_feature, a_feature.string_value() );
            default:
                return static_cast< long >( a_feature.int_value() );
        }
    }

    void nativeCaps( const camera_msgs::Feature& a_feature, ASI_CONTROL_CAPS* a_caps )
    {
        switch( a_feature.type() )
        {
            case camera_msgs::FLOAT:
            {
                const double scale = nativeScale( a_feature );
                a_caps->MinValue = std::lround( a_feature.float_min() * scale );
                a_caps->MaxValue = std::lround( a_feature.float_max() * scale );
                a_caps->DefaultValue = std::lround( a_feature.float_default() * scale );
                break;
            }
            case camera_msgs::BOOLEAN:
                a_caps->MinValue = 0;
                a_caps->MaxValue = 1;
                a_caps->DefaultValue = a_feature.bool_default() ? 1 : 0;
                break;
            case camera_msgs::ENUMERATION:
                a_caps->MinValue = 0;
                a_caps->MaxValue = std::max( 0, a_feature.entries_size() - 1 );
                a_caps->DefaultValue = entryIndex( a_feature, a_feature.string_default() );
                break;
            default:
                a_caps->MinValue = static_cast< long >( a_feature.int_min() );
                a_caps->MaxValue = static_cast< long >( a_feature.int_max() );
                a_caps->DefaultValue = static_cast< long >( a_feature.int_default() );
                break;
        }
    }

    void setNative( camera_msgs::SetFeature& a_setting, const camera_msgs::Feature& a_feature, long a_value )
    {
        switch( a_feature.type() )
        {
            case camera_msgs::FLOAT:
                a_setting.set_float_value( a_value / nativeScale( a_feature ) );
                break;
            case camera_msgs::BOOLEAN:
                a_setting.set_bool_value( a_value != 0 );
                break;
            case camera_msgs::ENUMERATION:
                if( a_feature.entries_size() > 0 )
                {
                    a_setting.set_string_value( a_feature.entries( std::clamp< long >( a_value, 0, a_feature.entries_size() - 1 ) ).name() );
                }

                break;
            default:
                a_setting.set_int_value( a_value );
                break;
        }
    }

    // Commands SensorInterface runs on the camera's thread between frames: a video frame may be in the way.
    int commandTimeoutMs( const Camera* a_camera )
    {
        const camera_msgs::Feature* exposure = findControl( a_camera, ASI_EXPOSURE );
        const long exposureMs = exposure ? static_cast< long >( exposure->int_value() / 1000 ) : 0;
        return static_cast< int >( 3000 + 2 * exposureMs );
    }

    // The camera if it is open; otherwise a_error says why not (call with the client's mutex held).
    Camera* openCamera( int a_cameraId, ASI_ERROR_CODE* a_error )
    {
        Camera* camera = client().findCamera( a_cameraId );
        if( !camera )
        {
            *a_error = ASI_ERROR_INVALID_ID;
            return nullptr;
        }

        if( !camera->m_open )
        {
            *a_error = ASI_ERROR_CAMERA_CLOSED;
            return nullptr;
        }

        *a_error = ASI_SUCCESS;
        return camera;
    }

    void fillInfo( const Camera* a_camera, ASI_CAMERA_INFO* a_info )
    {
        std::memset( a_info, 0, sizeof( *a_info ) );
        std::strncpy( a_info->Name, a_camera->m_entry.name().c_str(), sizeof( a_info->Name ) - 1 );
        a_info->CameraID = a_camera->m_id;
        a_info->MaxHeight = static_cast< long >( integer( a_camera, "SensorHeight" ) );
        a_info->MaxWidth = static_cast< long >( integer( a_camera, "SensorWidth" ) );
        const int bayer = indexOf( sm_bayerPatterns, text( a_camera, "BayerPattern" ) );
        a_info->IsColorCam = bayer >= 0 ? ASI_TRUE : ASI_FALSE;
        a_info->BayerPattern = static_cast< ASI_BAYER_PATTERN >( std::max( 0, bayer ) );
        if( const camera_msgs::Feature* binning = findFeature( a_camera, "Binning" ) )
        {
            for( int i = 0; i < binning->entries_size() && i < 15; i++ )
            {
                a_info->SupportedBins[ i ] = std::atoi( binning->entries( i ).name().c_str() );
            }
        }

        for( ASI_IMG_TYPE& type : a_info->SupportedVideoFormat )
        {
            type = ASI_IMG_END;
        }

        if( const camera_msgs::Feature* pixel = findFeature( a_camera, "PixelFormat" ) )
        {
            int count = 0;
            for( const auto& entry : pixel->entries() )
            {
                const int type = indexOf( sm_imageTypes, entry.name() );
                if( type >= 0 && count < 7 )
                {
                    a_info->SupportedVideoFormat[ count++ ] = static_cast< ASI_IMG_TYPE >( type );
                }
            }
        }

        a_info->PixelSize = real( a_camera, "PixelSize" );
        a_info->MechanicalShutter = asiBool( a_camera, "MechanicalShutter" );
        a_info->ST4Port = asiBool( a_camera, "ST4Port" );
        a_info->IsCoolerCam = asiBool( a_camera, "CoolerCamera" );
        a_info->IsUSB3Host = asiBool( a_camera, "USB3Host" );
        a_info->IsUSB3Camera = asiBool( a_camera, "USB3Camera" );
        a_info->ElecPerADU = static_cast< float >( real( a_camera, "ElectronsPerADU" ) );
        a_info->BitDepth = static_cast< int >( integer( a_camera, "BitDepth" ) );
        a_info->IsTriggerCam = asiBool( a_camera, "TriggerCamera" );
    }

    // Asks for fresh values of the features that change when the cached ones are old (call with the client's mutex held).
    void refreshIfOld( Camera* a_camera, Clock::duration a_age = sm_cacheAge )
    {
        const auto now = Clock::now();
        if( now - a_camera->m_featuresTime > a_age && now - a_camera->m_featuresRequested > a_age )
        {
            camera_msgs::RequestFeatures request;
            request.set_camera( a_camera->m_key );
            request.set_volatile_only( true );
            client().post( request );
            a_camera->m_featuresRequested = now;
        }
    }

    camera_msgs::SetFeature setting( const std::string& a_name )
    {
        camera_msgs::SetFeature out;
        out.set_name( a_name );
        return out;
    }

    // Sends a request that SensorInterface answers with the camera's features and returns ZWO's error; the cache
    // holds the features of the answer when it returns.
    template< typename Request >
    ASI_ERROR_CODE send( const Camera* a_camera, Request& a_request, int a_timeoutMs )
    {
        a_request.set_camera( a_camera->m_key );
        camera_msgs::Features reply;
        if( !client().request( a_request, reply, a_timeoutMs ) )
        {
            return ASI_ERROR_CAMERA_REMOVED;
        }

        return errorCode( reply.error() );
    }

    ASI_ERROR_CODE sendSetting( const Camera* a_camera, const camera_msgs::SetFeature& a_setting, int a_timeoutMs )
    {
        camera_msgs::SetFeature request = a_setting;
        return send( a_camera, request, a_timeoutMs );
    }

    // Opens the camera's stream again before video or an exposure: SensorInterface removes its streams when it
    // exits, so after a restart it writes to a new one.
    void reopenStream( Camera* a_camera )
    {
        std::string name;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            name = a_camera->m_entry.stream_name();
        }

        auto reader = std::make_unique< sepia::Reader >( name, 0 );
        if( reader->isOpen() )
        {
            std::lock_guard< std::mutex > readerLock( a_camera->m_readerMutex );
            a_camera->m_reader = std::move( reader );
        }
    }

    // Copies a frame as ZWO's SDK gives it: RAW16 with the sensor's bits at the top of 16 bits, also when
    // SensorInterface was asked to keep them in the low bits (the camera's ShiftBits off).
    void copyFrame( const sepia::Stream::image_header_t* a_header, const char* a_data, unsigned char* a_buffer, long a_size )
    {
        const long bytes = std::min< long >( a_header->size, a_size );
        const uint32_t shift = a_header->bpp == 16 && a_header->bit_depth > 0 && a_header->bit_depth + a_header->bit_shift < 16
                                   ? 16 - a_header->bit_depth - a_header->bit_shift
                                   : 0;
        if( shift == 0 )
        {
            std::memcpy( a_buffer, a_data, bytes );
            return;
        }

        const auto* in = reinterpret_cast< const uint16_t* >( a_data );
        auto* out = reinterpret_cast< uint16_t* >( a_buffer );
        for( long i = 0; i < bytes / 2; i++ )
        {
            out[ i ] = static_cast< uint16_t >( in[ i ] << shift );
        }
    }

    // Whether a frame is of the format: its size and pixel size, and, when the stream gives it (binning above 0),
    // its place on the sensor and binning, so no frame from before a format change is taken as one after it.
    bool frameMatches( const sepia::Stream::image_header_t* a_header, const Format& a_format )
    {
        if( !a_header || static_cast< int >( a_header->width ) != a_format.m_width || static_cast< int >( a_header->height ) != a_format.m_height ||
            static_cast< int >( a_header->bpp ) != bytesPerPixel( a_format.m_imageType ) * 8 )
        {
            return false;
        }

        return a_header->binning == 0 || ( static_cast< int >( a_header->binning ) == a_format.m_bin &&
                                           static_cast< int >( a_header->offset_x ) == a_format.m_startX &&
                                           static_cast< int >( a_header->offset_y ) == a_format.m_startY );
    }

    ASI_ERROR_CODE getVideoData( int a_cameraId, unsigned char* a_buffer, long a_size, int a_waitMs )
    {
        Camera* camera = nullptr;
        Format frameFormat;
        bool videoRunning = false;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( a_cameraId, &error );
            if( !camera )
            {
                return error;
            }

            frameFormat = format( camera );
            videoRunning = boolean( camera, "Video" );
        }

        const long frameBytes = static_cast< long >( frameFormat.m_width ) * frameFormat.m_height * bytesPerPixel( frameFormat.m_imageType );
        if( !a_buffer || a_size < frameBytes )
        {
            return ASI_ERROR_BUFFER_TOO_SMALL;
        }

        // As with ZWO's library, no frames once video has stopped, not even ones that came before.
        if( !videoRunning )
        {
            return ASI_ERROR_TIMEOUT;
        }

        std::lock_guard< std::mutex > readerLock( camera->m_readerMutex );
        if( !camera->m_reader )
        {
            return ASI_ERROR_CAMERA_CLOSED;
        }

        sepia::Reader& reader = *camera->m_reader;
        const auto deadline = Clock::now() + std::chrono::milliseconds( a_waitMs );
        // First a frame that came since the last call, if any; then the next ones.
        bool found = reader.latest( 0 ) && frameMatches( reader.getHeader( 0 ), frameFormat ) &&
                     reader.getHeader( 0 )->frame_number != camera->m_lastVideoFrame;
        while( !found )
        {
            int slice = sm_waitSliceMs;
            if( a_waitMs >= 0 )
            {
                const auto left = std::chrono::duration_cast< std::chrono::milliseconds >( deadline - Clock::now() ).count();
                if( left <= 0 )
                {
                    reader.release();
                    return ASI_ERROR_TIMEOUT;
                }

                slice = static_cast< int >( std::min< long >( left, sm_waitSliceMs ) );
            }

            {
                std::lock_guard< std::mutex > lock( client().mutex() );
                if( !camera->m_open )
                {
                    reader.release();
                    return ASI_ERROR_CAMERA_CLOSED;
                }

                if( !boolean( camera, "Video" ) )
                {
                    reader.release();
                    return ASI_ERROR_TIMEOUT;
                }

                refreshIfOld( camera );
            }

            // A frame in an older format (before a format change) is skipped.
            found = reader.update( slice ) && frameMatches( reader.getHeader( 0 ), frameFormat );
        }

        const auto* header = reader.getHeader( 0 );
        copyFrame( header, reader.getAddress( 0 ), a_buffer, a_size );
        camera->m_lastVideoFrame = header->frame_number;
        reader.release();
        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE getDataAfterExp( int a_cameraId, unsigned char* a_buffer, long a_size )
    {
        Camera* camera = nullptr;
        Format frameFormat;
        uint32_t frame = 0;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( a_cameraId, &error );
            if( !camera )
            {
                return error;
            }

            if( exposureStatus( camera ) != ASI_EXP_SUCCESS )
            {
                return ASI_ERROR_TIMEOUT;
            }

            frameFormat = format( camera );
            // With video stopped, the exposure's frame is the last one written.
            frame = static_cast< uint32_t >( integer( camera, "FrameNumber" ) );
        }

        const long frameBytes = static_cast< long >( frameFormat.m_width ) * frameFormat.m_height * bytesPerPixel( frameFormat.m_imageType );
        if( !a_buffer || a_size < frameBytes )
        {
            return ASI_ERROR_BUFFER_TOO_SMALL;
        }

        std::lock_guard< std::mutex > readerLock( camera->m_readerMutex );
        if( !camera->m_reader )
        {
            return ASI_ERROR_CAMERA_CLOSED;
        }

        // SensorInterface writes the frame before it reports the exposure as done, so it is the newest one.
        sepia::Reader& reader = *camera->m_reader;
        bool found = reader.latest( sm_requestMs ) && reader.getHeader( 0 )->frame_number == frame;
        if( !found || !frameMatches( reader.getHeader( 0 ), frameFormat ) )
        {
            reader.release();
            return ASI_ERROR_GENERAL_ERROR;
        }

        const auto* header = reader.getHeader( 0 );
        copyFrame( header, reader.getAddress( 0 ), a_buffer, a_size );
        reader.release();

        std::lock_guard< std::mutex > lock( client().mutex() );
        camera->m_exposureDownloaded = true;
        return ASI_SUCCESS;
    }
}

extern "C"
{
    int ASIGetNumOfConnectedCameras()
    {
        const int count = client().refreshCameras();
        trace( "GetNumOfConnectedCameras -> %d", count );
        return count;
    }

    int ASIGetProductIDs( int* )
    {
        return 0;
    }

    ASI_BOOL ASICameraCheck( int iVID, int )
    {
        return iVID == sm_zwoVendorId ? ASI_TRUE : ASI_FALSE;
    }

    ASI_ERROR_CODE ASIGetCameraProperty( ASI_CAMERA_INFO* pASICameraInfo, int iCameraIndex )
    {
        if( !client().hasRefreshed() )
        {
            client().refreshCameras();
        }

        std::lock_guard< std::mutex > lock( client().mutex() );
        Camera* camera = client().cameraAt( iCameraIndex );
        if( !camera )
        {
            return ASI_ERROR_INVALID_INDEX;
        }

        if( pASICameraInfo )
        {
            fillInfo( camera, pASICameraInfo );
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetCameraPropertyByID( int iCameraID, ASI_CAMERA_INFO* pASICameraInfo )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        Camera* camera = client().findCamera( iCameraID );
        if( !camera )
        {
            return ASI_ERROR_INVALID_ID;
        }

        if( pASICameraInfo )
        {
            fillInfo( camera, pASICameraInfo );
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIOpenCamera( int iCameraID )
    {
        Camera* camera = nullptr;
        std::string streamName;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera = client().findCamera( iCameraID );
            if( camera && camera->m_open )
            {
                return ASI_SUCCESS;
            }
        }

        if( !camera )
        {
            client().refreshCameras();
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera = client().findCamera( iCameraID );
            if( !camera )
            {
                trace( "OpenCamera(%d) -> invalid ID", iCameraID );
                return ASI_ERROR_INVALID_ID;
            }
        }

        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            streamName = camera->m_entry.stream_name();
        }

        // All features, fresh: the controls, the format and the capture state.
        auto reader = std::make_unique< sepia::Reader >( streamName, sm_requestMs );
        camera_msgs::RequestFeatures request;
        const ASI_ERROR_CODE error = send( camera, request, sm_requestMs );
        if( !reader->isOpen() || error != ASI_SUCCESS )
        {
            trace( "OpenCamera(%d) -> camera removed (stream %s %s, features %d)", iCameraID, streamName.c_str(),
                   reader->isOpen() ? "open" : "missing", error );
            return ASI_ERROR_CAMERA_REMOVED;
        }

        std::lock_guard< std::mutex > lock( client().mutex() );
        {
            std::lock_guard< std::mutex > readerLock( camera->m_readerMutex );
            camera->m_reader = std::move( reader );
            camera->m_lastVideoFrame = static_cast< uint32_t >( integer( camera, "FrameNumber" ) );
        }

        camera->m_open = true;
        camera->m_startedVideo = false;
        camera->m_startedExposure = false;
        camera->m_exposureDownloaded = false;
        const Format current = format( camera );
        trace( "OpenCamera(%d) -> %s, %zu controls, %dx%d", iCameraID, camera->m_entry.name().c_str(), camera->m_controls.size(),
               current.m_width, current.m_height );
        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIInitCamera( int iCameraID )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        openCamera( iCameraID, &error );
        return error;
    }

    ASI_ERROR_CODE ASICloseCamera( int iCameraID )
    {
        bool stopVideo = false;
        bool stopExposure = false;
        int timeoutMs = 0;
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera = client().findCamera( iCameraID );
            if( !camera )
            {
                return ASI_ERROR_INVALID_ID;
            }

            if( !camera->m_open )
            {
                return ASI_SUCCESS;
            }

            // Readers waiting for frames see this and give up, so the stream can be closed.
            camera->m_open = false;
            stopVideo = camera->m_startedVideo && boolean( camera, "Video" );
            stopExposure = camera->m_startedExposure && exposureStatus( camera ) == ASI_EXP_WORKING;
            timeoutMs = commandTimeoutMs( camera );
        }

        // Stop only what this program started: another client may use the camera too.
        if( stopVideo )
        {
            camera_msgs::SetFeature video = setting( "Video" );
            video.set_bool_value( false );
            sendSetting( camera, video, timeoutMs );
        }

        if( stopExposure )
        {
            sendSetting( camera, setting( "StopExposure" ), sm_requestMs );
        }

        std::lock_guard< std::mutex > readerLock( camera->m_readerMutex );
        camera->m_reader.reset();
        trace( "CloseCamera(%d)", iCameraID );
        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetNumOfControls( int iCameraID, int* piNumberOfControls )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( camera && piNumberOfControls )
        {
            *piNumberOfControls = static_cast< int >( camera->m_controls.size() );
        }

        return error;
    }

    ASI_ERROR_CODE ASIGetControlCaps( int iCameraID, int iControlIndex, ASI_CONTROL_CAPS* pControlCaps )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        if( iControlIndex < 0 || iControlIndex >= static_cast< int >( camera->m_controls.size() ) )
        {
            return ASI_ERROR_INVALID_CONTROL_TYPE;
        }

        const camera_msgs::Feature* feature = findFeature( camera, camera->m_controls[ iControlIndex ] );
        if( !feature )
        {
            return ASI_ERROR_INVALID_CONTROL_TYPE;
        }

        if( pControlCaps )
        {
            std::memset( pControlCaps, 0, sizeof( *pControlCaps ) );
            std::strncpy( pControlCaps->Name, feature->name().c_str(), sizeof( pControlCaps->Name ) - 1 );
            std::strncpy( pControlCaps->Description, feature->description().c_str(), sizeof( pControlCaps->Description ) - 1 );
            nativeCaps( *feature, pControlCaps );
            pControlCaps->IsAutoSupported = feature->auto_available() ? ASI_TRUE : ASI_FALSE;
            pControlCaps->IsWritable = feature->writable() ? ASI_TRUE : ASI_FALSE;
            pControlCaps->ControlType = static_cast< ASI_CONTROL_TYPE >( feature->native_id() );
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetControlValue( int iCameraID, ASI_CONTROL_TYPE ControlType, long* plValue, ASI_BOOL* pbAuto )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        const camera_msgs::Feature* feature = findControl( camera, ControlType );
        if( !feature )
        {
            return ASI_ERROR_INVALID_CONTROL_TYPE;
        }

        refreshIfOld( camera );
        if( plValue )
        {
            *plValue = nativeValue( *feature );
        }

        if( pbAuto )
        {
            *pbAuto = feature->is_auto() ? ASI_TRUE : ASI_FALSE;
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASISetControlValue( int iCameraID, ASI_CONTROL_TYPE ControlType, long lValue, ASI_BOOL bAuto )
    {
        camera_msgs::SetFeatures request;
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            const camera_msgs::Feature* feature = findControl( camera, ControlType );
            if( !feature )
            {
                return ASI_ERROR_INVALID_CONTROL_TYPE;
            }

            // The value (which turns auto off), then auto on again if asked: in this order, as one request.
            camera_msgs::SetFeature value = setting( feature->name() );
            setNative( value, *feature, lValue );
            *request.add_features() = value;
            if( bAuto == ASI_TRUE )
            {
                camera_msgs::SetFeature automatic = setting( feature->name() );
                automatic.set_set_auto( true );
                automatic.set_is_auto( true );
                *request.add_features() = automatic;
            }
        }

        const ASI_ERROR_CODE error = send( camera, request, sm_requestMs );
        trace( "SetControlValue(%d,type %d,%ld,auto %d) -> %d", iCameraID, ControlType, lValue, bAuto, error );
        return error;
    }

    ASI_ERROR_CODE ASISetROIFormat( int iCameraID, int iWidth, int iHeight, int iBin, ASI_IMG_TYPE Img_type )
    {
        camera_msgs::SetFeatures request;
        Camera* camera = nullptr;
        int timeoutMs = 0;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            // Checked as ZWO's SDK does; SensorInterface would fit wrong values to the sensor instead.
            if( iBin < 1 || !hasEntry( camera, "Binning", std::to_string( iBin ) ) )
            {
                return ASI_ERROR_INVALID_SIZE;
            }

            if( Img_type < 0 || Img_type >= static_cast< int >( std::size( sm_imageTypes ) ) ||
                !hasEntry( camera, "PixelFormat", sm_imageTypes[ Img_type ] ) )
            {
                return ASI_ERROR_INVALID_IMGTYPE;
            }

            const int sensorWidth = static_cast< int >( integer( camera, "SensorWidth" ) ) / iBin;
            const int sensorHeight = static_cast< int >( integer( camera, "SensorHeight" ) ) / iBin;
            if( iWidth <= 0 || iHeight <= 0 || iWidth % 8 != 0 || iHeight % 2 != 0 || iWidth > sensorWidth || iHeight > sensorHeight )
            {
                return ASI_ERROR_INVALID_SIZE;
            }

            // Binning first: SensorInterface scales the other values when it changes. As in ZWO's SDK, a new size
            // is centred on the sensor (in binned pixels). All as one change, so no frame has only some of it.
            camera_msgs::SetFeature binning = setting( "Binning" );
            binning.set_string_value( std::to_string( iBin ) );
            camera_msgs::SetFeature pixel = setting( "PixelFormat" );
            pixel.set_string_value( sm_imageTypes[ Img_type ] );
            camera_msgs::SetFeature width = setting( "Width" );
            width.set_int_value( iWidth );
            camera_msgs::SetFeature height = setting( "Height" );
            height.set_int_value( iHeight );
            camera_msgs::SetFeature x = setting( "OffsetX" );
            x.set_int_value( ( sensorWidth - iWidth ) / 2 / 8 * 8 );
            camera_msgs::SetFeature y = setting( "OffsetY" );
            y.set_int_value( ( sensorHeight - iHeight ) / 2 / 2 * 2 );
            for( const auto* change : { &binning, &pixel, &width, &height, &x, &y } )
            {
                *request.add_features() = *change;
            }

            timeoutMs = commandTimeoutMs( camera );
        }

        const ASI_ERROR_CODE error = send( camera, request, timeoutMs );
        trace( "SetROIFormat(%d,%dx%d,bin %d,type %d) -> %d", iCameraID, iWidth, iHeight, iBin, Img_type, error );
        return error;
    }

    ASI_ERROR_CODE ASIGetROIFormat( int iCameraID, int* piWidth, int* piHeight, int* piBin, ASI_IMG_TYPE* pImg_type )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        const Format current = format( camera );
        if( piWidth )
        {
            *piWidth = current.m_width;
        }

        if( piHeight )
        {
            *piHeight = current.m_height;
        }

        if( piBin )
        {
            *piBin = current.m_bin;
        }

        if( pImg_type )
        {
            *pImg_type = static_cast< ASI_IMG_TYPE >( current.m_imageType );
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASISetStartPos( int iCameraID, int iStartX, int iStartY )
    {
        camera_msgs::SetFeatures request;
        Camera* camera = nullptr;
        int timeoutMs = 0;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            const Format current = format( camera );
            const int sensorWidth = static_cast< int >( integer( camera, "SensorWidth" ) ) / current.m_bin;
            const int sensorHeight = static_cast< int >( integer( camera, "SensorHeight" ) ) / current.m_bin;
            if( iStartX < 0 || iStartY < 0 || iStartX + current.m_width > sensorWidth || iStartY + current.m_height > sensorHeight )
            {
                return ASI_ERROR_OUTOF_BOUNDARY;
            }

            camera_msgs::SetFeature x = setting( "OffsetX" );
            x.set_int_value( iStartX );
            camera_msgs::SetFeature y = setting( "OffsetY" );
            y.set_int_value( iStartY );
            *request.add_features() = x;
            *request.add_features() = y;
            timeoutMs = commandTimeoutMs( camera );
        }

        const ASI_ERROR_CODE error = send( camera, request, timeoutMs );
        trace( "SetStartPos(%d,%d,%d) -> %d", iCameraID, iStartX, iStartY, error );
        return error;
    }

    ASI_ERROR_CODE ASIGetStartPos( int iCameraID, int* piStartX, int* piStartY )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        const Format current = format( camera );
        if( piStartX )
        {
            *piStartX = current.m_startX;
        }

        if( piStartY )
        {
            *piStartY = current.m_startY;
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetDroppedFrames( int iCameraID, int* piDropFrames )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        refreshIfOld( camera );
        if( piDropFrames )
        {
            *piDropFrames = static_cast< int >( integer( camera, "DroppedFrames" ) );
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIEnableDarkSubtract( int iCameraID, char* )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_GENERAL_ERROR : error;
    }

    ASI_ERROR_CODE ASIDisableDarkSubtract( int iCameraID )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        openCamera( iCameraID, &error );
        return error;
    }

    ASI_ERROR_CODE ASIStartVideoCapture( int iCameraID )
    {
        int timeoutMs = 0;
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            timeoutMs = commandTimeoutMs( camera );
        }

        reopenStream( camera );
        camera_msgs::SetFeature video = setting( "Video" );
        video.set_bool_value( true );
        const ASI_ERROR_CODE error = sendSetting( camera, video, timeoutMs );
        if( error == ASI_SUCCESS )
        {
            // Frames written before are not video frames for this program.
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera->m_lastVideoFrame = static_cast< uint32_t >( integer( camera, "FrameNumber" ) );
            camera->m_startedVideo = true;
        }

        trace( "StartVideoCapture(%d) -> %d", iCameraID, error );
        return error;
    }

    ASI_ERROR_CODE ASIStopVideoCapture( int iCameraID )
    {
        int timeoutMs = 0;
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            timeoutMs = commandTimeoutMs( camera );
        }

        camera_msgs::SetFeature video = setting( "Video" );
        video.set_bool_value( false );
        const ASI_ERROR_CODE error = sendSetting( camera, video, timeoutMs );
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera->m_startedVideo = false;
        }

        trace( "StopVideoCapture(%d) -> %d", iCameraID, error );
        return error;
    }

    ASI_ERROR_CODE ASIGetVideoData( int iCameraID, unsigned char* pBuffer, long lBuffSize, int iWaitms )
    {
        const ASI_ERROR_CODE error = getVideoData( iCameraID, pBuffer, lBuffSize, iWaitms );
        if( error != ASI_SUCCESS )
        {
            trace( "GetVideoData(%d,%ld bytes,%d ms) -> %d", iCameraID, lBuffSize, iWaitms, error );
        }

        return error;
    }

    ASI_ERROR_CODE ASIGetVideoDataGPS( int iCameraID, unsigned char* pBuffer, long lBuffSize, int iWaitms, ASI_GPS_DATA* gpsData )
    {
        if( gpsData )
        {
            std::memset( gpsData, 0, sizeof( *gpsData ) );
        }

        return ASIGetVideoData( iCameraID, pBuffer, lBuffSize, iWaitms );
    }

    static ASI_ERROR_CODE pulseGuide( int a_cameraId, ASI_GUIDE_DIRECTION a_direction, bool a_on )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( a_cameraId, &error );
        if( !camera )
        {
            return error;
        }

        if( a_direction < 0 || a_direction >= static_cast< int >( std::size( sm_guides ) ) || !findFeature( camera, sm_guides[ a_direction ] ) )
        {
            return ASI_ERROR_GENERAL_ERROR;
        }

        // Not waited for, as with ZWO's library.
        camera_msgs::SetFeature guide = setting( sm_guides[ a_direction ] );
        guide.set_camera( camera->m_key );
        guide.set_bool_value( a_on );
        client().post( guide );
        trace( "PulseGuide%s(%d,%d)", a_on ? "On" : "Off", a_cameraId, a_direction );
        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIPulseGuideOn( int iCameraID, ASI_GUIDE_DIRECTION direction )
    {
        return pulseGuide( iCameraID, direction, true );
    }

    ASI_ERROR_CODE ASIPulseGuideOff( int iCameraID, ASI_GUIDE_DIRECTION direction )
    {
        return pulseGuide( iCameraID, direction, false );
    }

    ASI_ERROR_CODE ASIStartExposure( int iCameraID, ASI_BOOL bIsDark )
    {
        camera_msgs::SetFeatures request;
        int timeoutMs = 0;
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }

            // The dark setting only exists with a shutter; ZWO's library ignores bIsDark without one.
            if( findFeature( camera, "DarkFrame" ) )
            {
                camera_msgs::SetFeature dark = setting( "DarkFrame" );
                dark.set_bool_value( bIsDark == ASI_TRUE );
                *request.add_features() = dark;
            }

            *request.add_features() = setting( "Snapshot" );
            timeoutMs = commandTimeoutMs( camera );
        }

        reopenStream( camera );
        const ASI_ERROR_CODE error = send( camera, request, timeoutMs );
        if( error == ASI_SUCCESS )
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            camera->m_startedExposure = true;
            camera->m_exposureDownloaded = false;
        }

        trace( "StartExposure(%d,dark %d) -> %d", iCameraID, bIsDark, error );
        return error;
    }

    ASI_ERROR_CODE ASIStopExposure( int iCameraID )
    {
        Camera* camera = nullptr;
        {
            std::lock_guard< std::mutex > lock( client().mutex() );
            ASI_ERROR_CODE error;
            camera = openCamera( iCameraID, &error );
            if( !camera )
            {
                return error;
            }
        }

        const ASI_ERROR_CODE error = sendSetting( camera, setting( "StopExposure" ), sm_requestMs );
        trace( "StopExposure(%d) -> %d", iCameraID, error );
        return error;
    }

    ASI_ERROR_CODE ASIGetExpStatus( int iCameraID, ASI_EXPOSURE_STATUS* pExpStatus )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        const ASI_EXPOSURE_STATUS status = exposureStatus( camera );
        if( status == ASI_EXP_WORKING )
        {
            refreshIfOld( camera, sm_exposureCacheAge );
        }

        if( pExpStatus )
        {
            const bool downloaded = status == ASI_EXP_SUCCESS && camera->m_exposureDownloaded;
            *pExpStatus = downloaded ? ASI_EXP_IDLE : status;
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetDataAfterExp( int iCameraID, unsigned char* pBuffer, long lBuffSize )
    {
        const ASI_ERROR_CODE error = getDataAfterExp( iCameraID, pBuffer, lBuffSize );
        trace( "GetDataAfterExp(%d,%ld bytes) -> %d", iCameraID, lBuffSize, error );
        return error;
    }

    ASI_ERROR_CODE ASIGetDataAfterExpGPS( int iCameraID, unsigned char* pBuffer, long lBuffSize, ASI_GPS_DATA* gpsData )
    {
        if( gpsData )
        {
            std::memset( gpsData, 0, sizeof( *gpsData ) );
        }

        return ASIGetDataAfterExp( iCameraID, pBuffer, lBuffSize );
    }

    ASI_ERROR_CODE ASIGetID( int iCameraID, ASI_ID* pID )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        // SensorInterface sends the 8 bytes as 16 hex digits.
        const std::string id = text( camera, "UserID" );
        if( id.size() != 2 * sizeof( pID->id ) )
        {
            return ASI_ERROR_GENERAL_ERROR;
        }

        if( pID )
        {
            for( size_t i = 0; i < sizeof( pID->id ); i++ )
            {
                pID->id[ i ] = static_cast< unsigned char >( std::strtoul( id.substr( 2 * i, 2 ).c_str(), nullptr, 16 ) );
            }
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASISetID( int iCameraID, ASI_ID )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_GENERAL_ERROR : error;
    }

    // ZWO's gains and offsets, from the camera's information; ASI_ERROR_GENERAL_ERROR if SensorInterface could not read them.
    static ASI_ERROR_CODE gainValues( int a_cameraId, const char* const ( &a_names )[ 4 ], int* a_values[ 4 ] )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( a_cameraId, &error );
        if( !camera )
        {
            return error;
        }

        for( int i = 0; i < 4; i++ )
        {
            const camera_msgs::Feature* feature = findFeature( camera, a_names[ i ] );
            if( !feature || !feature->available() )
            {
                return ASI_ERROR_GENERAL_ERROR;
            }
        }

        for( int i = 0; i < 4; i++ )
        {
            if( a_values[ i ] )
            {
                *a_values[ i ] = static_cast< int >( integer( camera, a_names[ i ] ) );
            }
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetGainOffset( int iCameraID, int* pOffset_HighestDR, int* pOffset_UnityGain, int* pGain_LowestRN, int* pOffset_LowestRN )
    {
        static const char* const names[ 4 ] = { "OffsetHighestDR", "OffsetUnityGain", "GainLowestRN", "OffsetLowestRN" };
        int* values[ 4 ] = { pOffset_HighestDR, pOffset_UnityGain, pGain_LowestRN, pOffset_LowestRN };
        return gainValues( iCameraID, names, values );
    }

    ASI_ERROR_CODE ASIGetLMHGainOffset( int iCameraID, int* pLGain, int* pMGain, int* pHGain, int* pHOffset )
    {
        static const char* const names[ 4 ] = { "GainLow", "GainMedium", "GainHigh", "OffsetHigh" };
        int* values[ 4 ] = { pLGain, pMGain, pHGain, pHOffset };
        return gainValues( iCameraID, names, values );
    }

    char* ASIGetSDKVersion()
    {
        // SensorInterface's SDK version once it has answered; the buffer stays the same, as callers may keep the pointer.
        return const_cast< char* >( client().sdkVersion() );
    }

    ASI_ERROR_CODE ASIGetCameraSupportMode( int iCameraID, ASI_SUPPORTED_MODE* pSupportedMode )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        if( !openCamera( iCameraID, &error ) )
        {
            return error;
        }

        if( pSupportedMode )
        {
            for( ASI_CAMERA_MODE& mode : pSupportedMode->SupportedCameraMode )
            {
                mode = ASI_MODE_END;
            }

            pSupportedMode->SupportedCameraMode[ 0 ] = ASI_MODE_NORMAL;
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASIGetCameraMode( int iCameraID, ASI_CAMERA_MODE* mode )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        if( openCamera( iCameraID, &error ) && mode )
        {
            *mode = ASI_MODE_NORMAL;
        }

        return error;
    }

    ASI_ERROR_CODE ASISetCameraMode( int iCameraID, ASI_CAMERA_MODE mode )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        if( !openCamera( iCameraID, &error ) )
        {
            return error;
        }

        return mode == ASI_MODE_NORMAL ? ASI_SUCCESS : ASI_ERROR_INVALID_MODE;
    }

    ASI_ERROR_CODE ASISendSoftTrigger( int iCameraID, ASI_BOOL )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_INVALID_MODE : error;
    }

    ASI_ERROR_CODE ASIGetSerialNumber( int iCameraID, ASI_SN* pSN )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        Camera* camera = openCamera( iCameraID, &error );
        if( !camera )
        {
            return error;
        }

        // SensorInterface sends the 8 bytes as 16 hex digits.
        const std::string& text = camera->m_entry.serial_number();
        if( text.size() != 2 * sizeof( pSN->id ) )
        {
            return ASI_ERROR_GENERAL_ERROR;
        }

        if( pSN )
        {
            for( size_t i = 0; i < sizeof( pSN->id ); i++ )
            {
                pSN->id[ i ] = static_cast< unsigned char >( std::strtoul( text.substr( 2 * i, 2 ).c_str(), nullptr, 16 ) );
            }
        }

        return ASI_SUCCESS;
    }

    ASI_ERROR_CODE ASISetTriggerOutputIOConf( int iCameraID, ASI_TRIG_OUTPUT_PIN, ASI_BOOL, long, long )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_INVALID_MODE : error;
    }

    ASI_ERROR_CODE ASIGetTriggerOutputIOConf( int iCameraID, ASI_TRIG_OUTPUT_PIN, ASI_BOOL*, long*, long* )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_INVALID_MODE : error;
    }

    ASI_ERROR_CODE ASIGPSGetData( int iCameraID, ASI_GPS_DATA*, ASI_GPS_DATA* )
    {
        std::lock_guard< std::mutex > lock( client().mutex() );
        ASI_ERROR_CODE error;
        return openCamera( iCameraID, &error ) ? ASI_ERROR_GPS_NOT_SUPPORTED : error;
    }
}
