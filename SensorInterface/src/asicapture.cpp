#include "asicapture.h"
#include <sepia/comm2/dispatcher.h>
#include <sepia/comm2/scopedmessagesender.h>
#include <sepia/writer.h>
#include <sepia/pixelformat.h>
#include <sys/time.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <iostream>

namespace
{
    // Frames in each camera's ring buffer: the most readers that can hold the same frame at once.
    constexpr uint32_t sm_streamBuffers = 16;
    // How long an idle camera thread waits for commands before checking for termination.
    constexpr std::chrono::milliseconds sm_idleWait{ 100 };
    // How often a running exposure is checked.
    constexpr std::chrono::milliseconds sm_exposurePoll{ 5 };

    int bytesPerPixel( ASI_IMG_TYPE a_type )
    {
        switch( a_type )
        {
            case ASI_IMG_RGB24:
                return 3;
            case ASI_IMG_RAW16:
                return 2;
            default:
                return 1;
        }
    }

    // The stream's fourcc: V4L2's pixel formats for raw Bayer, mono and BGR (ZWO's RGB24 is in BGR order).
    uint32_t fourcc( ASI_IMG_TYPE a_type, bool a_isColor, ASI_BAYER_PATTERN a_bayer )
    {
        if( a_type == ASI_IMG_RGB24 )
        {
            return V4L2_PIX_FMT_BGR24;
        }

        if( a_type == ASI_IMG_Y8 || !a_isColor )
        {
            return a_type == ASI_IMG_RAW16 ? V4L2_PIX_FMT_Y16 : V4L2_PIX_FMT_GREY;
        }

        const bool is16 = a_type == ASI_IMG_RAW16;
        switch( a_bayer )
        {
            case ASI_BAYER_BG:
                return is16 ? V4L2_PIX_FMT_SBGGR16 : V4L2_PIX_FMT_SBGGR8;
            case ASI_BAYER_GR:
                return is16 ? V4L2_PIX_FMT_SGRBG16 : V4L2_PIX_FMT_SGRBG8;
            case ASI_BAYER_GB:
                return is16 ? V4L2_PIX_FMT_SGBRG16 : V4L2_PIX_FMT_SGBRG8;
            default:
                return is16 ? V4L2_PIX_FMT_SRGGB16 : V4L2_PIX_FMT_SRGGB8;
        }
    }
}

struct AsiCapture::Camera
{
    ASI_CAMERA_INFO m_info{};
    std::string m_serialNumber;
    std::string m_userId;
    // ASIGetGainOffset and ASIGetLMHGainOffset, with their errors.
    int m_gainOffsets[ 4 ] = {};
    int m_gainOffsetsError = ASI_SUCCESS;
    int m_lmhGainOffsets[ 4 ] = {};
    int m_lmhError = ASI_SUCCESS;
    std::string m_streamName;
    std::vector< ASI_CONTROL_CAPS > m_caps;
    std::unique_ptr< sepia::Writer > m_writer;
    std::thread m_thread;

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque< std::function< void() > > m_commands;

    // Only used on the camera's thread.
    bool m_videoRunning = false;
    bool m_exposing = false;
    ASI_EXPOSURE_STATUS m_exposureStatus = ASI_EXP_IDLE;
    Format m_format;
    uint32_t m_frameNumber = 0;

    // A copy of the camera thread's state for other threads, under m_mutex (see share()).
    struct Shared
    {
        Format m_format;
        bool m_videoRunning = false;
        ASI_EXPOSURE_STATUS m_exposureStatus = ASI_EXP_IDLE;
        uint32_t m_frameNumber = 0;
    } m_shared;

    // The generic features (camera_msgs.proto).
    std::unique_ptr< FeatureCamera > m_generic;
    std::atomic_bool m_dark{ false };
    // RAW16 as ZWO gives it, the sensor's bits at the top of 16 bits; else shifted down to their own value.
    std::atomic_bool m_shiftBits{ true };
};

namespace
{
    std::string asiError( int a_error )
    {
        static const char* const names[] = { "",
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
        if( a_error >= 0 && a_error < static_cast< int >( std::size( names ) ) )
        {
            return names[ a_error ];
        }

        return "error " + std::to_string( a_error );
    }

    const char* imageTypeName( int a_type )
    {
        switch( a_type )
        {
            case ASI_IMG_RAW8:
                return "RAW8";
            case ASI_IMG_RGB24:
                return "RGB24";
            case ASI_IMG_RAW16:
                return "RAW16";
            case ASI_IMG_Y8:
                return "Y8";
            default:
                return "";
        }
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
        // Everything is cheap to read and can be changed by other clients (SharpCap): poll it all.
        out.set_is_volatile( true );
        return out;
    }

    camera_msgs::Feature integer( const std::string& a_name, const std::string& a_display, const std::string& a_description,
                                  const std::string& a_category, int64_t a_value, int64_t a_min, int64_t a_max, int64_t a_increment,
                                  const std::string& a_unit = "" )
    {
        camera_msgs::Feature out = feature( a_name, a_display, a_description, a_category, camera_msgs::INTEGER, true );
        out.set_int_value( a_value );
        out.set_int_min( a_min );
        out.set_int_max( std::max( a_min, a_max ) );
        out.set_int_increment( a_increment );
        out.set_unit( a_unit );
        return out;
    }

    void addEntry( camera_msgs::Feature& a_feature, const std::string& a_name, const std::string& a_display )
    {
        camera_msgs::EnumEntry* entry = a_feature.add_entries();
        entry->set_name( a_name );
        entry->set_display_name( a_display );
    }

    // Where a ZWO control goes, and who it is for.
    std::string controlCategory( int a_type )
    {
        switch( a_type )
        {
            case ASI_GAIN:
            case ASI_EXPOSURE:
            case ASI_GAMMA:
            case ASI_WB_R:
            case ASI_WB_B:
            case ASI_OFFSET:
            case ASI_AUTO_MAX_GAIN:
            case ASI_AUTO_MAX_EXP:
            case ASI_AUTO_TARGET_BRIGHTNESS:
                return "Exposure";
            case ASI_FLIP:
            case ASI_HARDWARE_BIN:
            case ASI_MONO_BIN:
                return "Image format";
            case ASI_BANDWIDTHOVERLOAD:
            case ASI_HIGH_SPEED_MODE:
            case ASI_OVERCLOCK:
                return "Transfer";
            case ASI_TEMPERATURE:
            case ASI_COOLER_POWER_PERC:
            case ASI_TARGET_TEMP:
            case ASI_COOLER_ON:
            case ASI_ANTI_DEW_HEATER:
                return "Cooling";
            default:
                return "Device";
        }
    }

    camera_msgs::Visibility controlVisibility( int a_type )
    {
        switch( a_type )
        {
            case ASI_AUTO_MAX_GAIN:
            case ASI_AUTO_MAX_EXP:
            case ASI_AUTO_TARGET_BRIGHTNESS:
            case ASI_BANDWIDTHOVERLOAD:
            case ASI_HIGH_SPEED_MODE:
            case ASI_HARDWARE_BIN:
            case ASI_MONO_BIN:
            case ASI_GAMMA:
                return camera_msgs::EXPERT;
            case ASI_GAIN:
            case ASI_EXPOSURE:
            case ASI_OFFSET:
            case ASI_WB_R:
            case ASI_WB_B:
            case ASI_FLIP:
            case ASI_TEMPERATURE:
            case ASI_COOLER_POWER_PERC:
            case ASI_TARGET_TEMP:
            case ASI_COOLER_ON:
            case ASI_ANTI_DEW_HEATER:
                return camera_msgs::BEGINNER;
            default:
                return camera_msgs::GURU;
        }
    }

    // The roles of ZWO's controls that captures record, and of the cooler's.
    camera_msgs::FeatureRole controlRole( int a_type )
    {
        switch( a_type )
        {
            case ASI_EXPOSURE:
                return camera_msgs::EXPOSURE_TIME;
            case ASI_GAIN:
                return camera_msgs::GAIN;
            case ASI_OFFSET:
                return camera_msgs::OFFSET;
            case ASI_TEMPERATURE:
                return camera_msgs::SENSOR_TEMPERATURE;
            case ASI_COOLER_ON:
                return camera_msgs::COOLER_ON;
            case ASI_TARGET_TEMP:
                return camera_msgs::TARGET_TEMPERATURE;
            case ASI_COOLER_POWER_PERC:
                return camera_msgs::COOLER_POWER;
            case ASI_ANTI_DEW_HEATER:
                return camera_msgs::DEW_HEATER;
            default:
                return camera_msgs::NO_ROLE;
        }
    }

    const char* controlUnit( int a_type )
    {
        switch( a_type )
        {
            case ASI_EXPOSURE:
                return "µs";
            case ASI_AUTO_MAX_EXP:
                return "ms";
            case ASI_TARGET_TEMP:
            case ASI_TEMPERATURE:
                return "°C";
            case ASI_BANDWIDTHOVERLOAD:
            case ASI_COOLER_POWER_PERC:
                return "%";
            default:
                return "";
        }
    }

    const char* const sm_flips[] = { "None", "Horizontal", "Vertical", "Both" };
    // ZWO's guide directions, in ASI_GUIDE_DIRECTION's order.
    const char* const sm_guides[] = { "GuideNorth", "GuideSouth", "GuideEast", "GuideWest" };
}

// A ZWO camera's controls, format and capture as generic features. The format and capture are changed on the
// camera's thread, between frames, so set() answers from there.
class AsiCapture::Generic : public FeatureCamera
{
public:
    Generic( AsiCapture* a_capture, Camera* a_camera )
        : m_capture( a_capture )
        , m_camera( a_camera )
    {
    }

    camera_msgs::CameraEntry entry() const override
    {
        camera_msgs::CameraEntry entry;
        entry.set_name( m_camera->m_info.Name );
        entry.set_model( m_camera->m_info.Name );
        entry.set_serial_number( m_camera->m_serialNumber );
        entry.set_stream_name( m_camera->m_streamName );
        entry.set_image_index( 0 );
        return entry;
    }

    void features( camera_msgs::Features& a_out, bool a_volatileOnly ) override
    {
        Camera::Shared shared;
        {
            std::lock_guard< std::mutex > lock( m_camera->m_mutex );
            shared = m_camera->m_shared;
        }

        const ASI_CAMERA_INFO& info = m_camera->m_info;
        const int id = info.CameraID;

        // Capture.
        camera_msgs::Feature video = feature( "Video", "Video", "Continuous frames", "Capture", camera_msgs::BOOLEAN, true );
        video.set_bool_value( shared.m_videoRunning );
        *a_out.add_features() = video;
        *a_out.add_features() = feature( "Snapshot", "Snapshot", "One exposure with the Exposure time (video must be stopped)", "Capture",
                                         camera_msgs::COMMAND, true );
        if( info.MechanicalShutter == ASI_TRUE )
        {
            camera_msgs::Feature dark = feature( "DarkFrame", "Dark frame", "Snapshots with the shutter closed", "Capture",
                                                 camera_msgs::BOOLEAN, true );
            dark.set_bool_value( m_camera->m_dark );
            *a_out.add_features() = dark;
        }

        if( info.BitDepth > 8 && info.BitDepth < 16 )
        {
            camera_msgs::Feature shift = feature( "ShiftBits", "Shift to 16 bit",
                                                  "RAW16 with the sensor's " + std::to_string( info.BitDepth ) +
                                                      " bits at the top of 16 bits (as ZWO gives it), else their own values (0 to " +
                                                      std::to_string( ( 1 << info.BitDepth ) - 1 ) + ")",
                                                  "Capture", camera_msgs::BOOLEAN, true );
            shift.set_bool_value( m_camera->m_shiftBits );
            shift.set_has_default( true );
            shift.set_bool_default( true );
            *a_out.add_features() = shift;
        }

        *a_out.add_features() = feature( "StopExposure", "Stop exposure", "Ends a running snapshot", "Capture", camera_msgs::COMMAND, true );
        camera_msgs::Feature status = feature( "ExposureStatus", "Snapshot status", "State of the last snapshot", "Capture",
                                               camera_msgs::ENUMERATION, false );
        static const char* const statuses[] = { "Idle", "Exposing", "Done", "Failed" };
        for( const char* name : statuses )
        {
            addEntry( status, name, name );
        }

        status.set_string_value( statuses[ std::clamp( static_cast< int >( shared.m_exposureStatus ), 0, 3 ) ] );
        *a_out.add_features() = status;
        camera_msgs::Feature frame = feature( "FrameNumber", "Last frame", "Number of the last frame published", "Capture",
                                              camera_msgs::INTEGER, false );
        frame.set_int_value( shared.m_frameNumber );
        *a_out.add_features() = frame;
        int dropped = 0;
        ASIGetDroppedFrames( id, &dropped );
        camera_msgs::Feature drops = feature( "DroppedFrames", "Dropped frames", "Frames the camera dropped", "Capture",
                                              camera_msgs::INTEGER, false );
        drops.set_int_value( dropped );
        *a_out.add_features() = drops;

        // Format, in binned pixels as ZWO's SDK counts them.
        const Format& format = shared.m_format;
        const int bin = std::max( 1, format.m_bin );
        const int sensorWidth = static_cast< int >( info.MaxWidth ) / bin;
        const int sensorHeight = static_cast< int >( info.MaxHeight ) / bin;
        *a_out.add_features() = integer( "Width", "Width", "Image width (multiple of 8)", "Image format", format.m_width, 8,
                                         sensorWidth / 8 * 8, 8, "px" );
        *a_out.add_features() = integer( "Height", "Height", "Image height (multiple of 2)", "Image format", format.m_height, 2,
                                         sensorHeight / 2 * 2, 2, "px" );
        *a_out.add_features() = integer( "OffsetX", "Offset X", "Left edge of the image on the sensor", "Image format", format.m_startX, 0,
                                         sensorWidth - format.m_width, 2, "px" );
        *a_out.add_features() = integer( "OffsetY", "Offset Y", "Top edge of the image on the sensor", "Image format", format.m_startY, 0,
                                         sensorHeight - format.m_height, 2, "px" );
        camera_msgs::Feature binning = feature( "Binning", "Binning", "Pixels combined in each direction", "Image format",
                                                camera_msgs::ENUMERATION, true );
        binning.set_role( camera_msgs::BINNING );
        for( const int supported : info.SupportedBins )
        {
            if( supported == 0 )
            {
                break;
            }

            addEntry( binning, std::to_string( supported ), std::to_string( supported ) + "x" + std::to_string( supported ) );
        }

        binning.set_string_value( std::to_string( bin ) );
        *a_out.add_features() = binning;
        camera_msgs::Feature pixel = feature( "PixelFormat", "Pixel format", "Image type", "Image format", camera_msgs::ENUMERATION, true );
        for( const ASI_IMG_TYPE type : info.SupportedVideoFormat )
        {
            if( type == ASI_IMG_END )
            {
                break;
            }

            addEntry( pixel, imageTypeName( type ), imageTypeName( type ) );
        }

        pixel.set_string_value( imageTypeName( format.m_imageType ) );
        *a_out.add_features() = pixel;

        // ZWO's controls.
        for( const ASI_CONTROL_CAPS& caps : m_camera->m_caps )
        {
            const int type = caps.ControlType;
            long value = 0;
            ASI_BOOL isAuto = ASI_FALSE;
            const bool read = ASIGetControlValue( id, caps.ControlType, &value, &isAuto ) == ASI_SUCCESS;
            camera_msgs::Feature control = feature( caps.Name, caps.Name, caps.Description, controlCategory( type ), camera_msgs::INTEGER,
                                                    caps.IsWritable == ASI_TRUE, controlVisibility( type ) );
            control.set_available( read );
            control.set_auto_available( caps.IsAutoSupported == ASI_TRUE );
            control.set_is_auto( isAuto == ASI_TRUE );
            control.set_unit( controlUnit( type ) );
            control.set_role( controlRole( type ) );
            // For ZWO's API (AsiClient): its control type and default.
            control.set_native_id( type );
            control.set_has_default( true );
            if( type == ASI_TEMPERATURE )
            {
                // Tenths of a degree.
                control.set_type( camera_msgs::FLOAT );
                control.set_float_value( value / 10.0 );
                control.set_float_min( caps.MinValue / 10.0 );
                control.set_float_max( caps.MaxValue / 10.0 );
                control.set_float_default( caps.DefaultValue / 10.0 );
                control.set_float_precision( 1 );
            }
            else if( type == ASI_FLIP )
            {
                control.set_type( camera_msgs::ENUMERATION );
                for( const char* name : sm_flips )
                {
                    addEntry( control, name, name );
                }

                control.set_string_value( sm_flips[ std::clamp( value, 0L, 3L ) ] );
                control.set_string_default( sm_flips[ std::clamp( caps.DefaultValue, 0L, 3L ) ] );
            }
            else if( caps.MinValue == 0 && caps.MaxValue == 1 )
            {
                control.set_type( camera_msgs::BOOLEAN );
                control.set_bool_value( value != 0 );
                control.set_bool_default( caps.DefaultValue != 0 );
            }
            else
            {
                control.set_int_value( value );
                control.set_int_min( caps.MinValue );
                control.set_int_max( caps.MaxValue );
                control.set_int_increment( 1 );
                control.set_int_default( caps.DefaultValue );
            }

            // Switches the power of the camera's USB hub: devices on it lose their connection.
            control.set_confirm( type == ASI_USBHUB_RESET );
            *a_out.add_features() = control;
        }

        // Guiding through the camera's ST4 port.
        if( info.ST4Port == ASI_TRUE )
        {
            static const char* const names[] = { "Guide north", "Guide south", "Guide east", "Guide west" };
            static const camera_msgs::FeatureRole roles[] = { camera_msgs::GUIDE_NORTH, camera_msgs::GUIDE_SOUTH, camera_msgs::GUIDE_EAST,
                                                              camera_msgs::GUIDE_WEST };
            for( int direction = 0; direction < 4; direction++ )
            {
                camera_msgs::Feature guide = feature( sm_guides[ direction ], names[ direction ], "Guides while held (ST4 port)", "Guiding",
                                                      camera_msgs::BOOLEAN, true );
                guide.set_momentary( true );
                guide.set_role( roles[ direction ] );
                *a_out.add_features() = guide;
            }
        }

        if( !a_volatileOnly )
        {
            addInformation( a_out );
        }
    }

    // The features changed by themselves: every client gets them.
    void reportChanged()
    {
        changed();
    }

    void set( const camera_msgs::SetFeature& a_msg, Done a_done ) override
    {
        const std::string& name = a_msg.name();
        const int id = m_camera->m_info.CameraID;
        auto done = [ a_done ]( int a_error )
        {
            a_done( a_error == ASI_SUCCESS ? "" : asiError( a_error ) );
        };

        if( name == "Video" )
        {
            m_capture->queue( m_camera, [ this, done, on = a_msg.bool_value() ]
            {
                const int error = on ? m_capture->startVideo( m_camera ) : m_capture->stopVideo( m_camera );
                // The answer reports the new state.
                m_capture->share( m_camera );
                done( error );
            } );
        }
        else if( name == "Snapshot" )
        {
            m_capture->queue( m_camera,
                              [ this, done ]
            {
                const int error = m_capture->startExposure( m_camera, m_camera->m_dark );
                m_capture->share( m_camera );
                done( error );
            } );
        }
        else if( name == "StopExposure" )
        {
            done( ASIStopExposure( id ) );
        }
        else if( name == "DarkFrame" )
        {
            m_camera->m_dark = a_msg.bool_value();
            done( ASI_SUCCESS );
        }
        else if( name == "ShiftBits" )
        {
            m_camera->m_shiftBits = a_msg.bool_value();
            done( ASI_SUCCESS );
        }
        else if( isFormat( name ) )
        {
            // The new format is made from the camera thread's current one, so concurrent changes are not lost.
            m_capture->queue( m_camera, [ this, done, a_msg ]
            {
                Format format = m_camera->m_format;
                changeFormat( format, a_msg );
                fitFormat( format );
                const int error = m_capture->setFormat( m_camera, format );
                m_capture->share( m_camera );
                done( error );
            } );
        }
        else
        {
            for( int direction = 0; direction < 4; direction++ )
            {
                if( name == sm_guides[ direction ] )
                {
                    const auto guide = static_cast< ASI_GUIDE_DIRECTION >( direction );
                    done( a_msg.bool_value() ? ASIPulseGuideOn( id, guide ) : ASIPulseGuideOff( id, guide ) );
                    return;
                }
            }

            setControl( a_msg, done );
        }
    }

    // Format settings (size, offsets, binning, pixel format) together are one format change: one restart of the
    // video, and all values fitted to the sensor together, so their order does not matter. Others one by one.
    void setAll( const camera_msgs::SetFeatures& a_msg, Done a_done ) override
    {
        bool allFormat = a_msg.features_size() > 0;
        for( const camera_msgs::SetFeature& feature : a_msg.features() )
        {
            allFormat = allFormat && isFormat( feature.name() );
        }

        if( !allFormat )
        {
            setEach( a_msg, std::move( a_done ) );
            return;
        }

        m_capture->queue( m_camera, [ this, a_done, a_msg ]
        {
            Format format = m_camera->m_format;
            for( const camera_msgs::SetFeature& feature : a_msg.features() )
            {
                changeFormat( format, feature );
            }

            fitFormat( format );
            const int error = m_capture->setFormat( m_camera, format );
            m_capture->share( m_camera );
            a_done( error == ASI_SUCCESS ? "" : asiError( error ) );
        } );
    }

private:
    // What the camera is (ZWO's ASI_CAMERA_INFO and more), read only and fixed.
    void addInformation( camera_msgs::Features& a_out ) const
    {
        const ASI_CAMERA_INFO& info = m_camera->m_info;
        auto add = [ &a_out ]( const std::string& a_name, const std::string& a_display, const std::string& a_description,
                               camera_msgs::FeatureType a_type, bool a_available = true ) -> camera_msgs::Feature*
        {
            camera_msgs::Feature* out = a_out.add_features();
            *out = feature( a_name, a_display, a_description, "Device information", a_type, false, camera_msgs::EXPERT );
            out->set_is_volatile( false );
            out->set_available( a_available );
            return out;
        };

        auto addInteger = [ &add ]( const std::string& a_name, const std::string& a_display, const std::string& a_description, int64_t a_value,
                                    const std::string& a_unit, bool a_available = true )
        {
            camera_msgs::Feature* out = add( a_name, a_display, a_description, camera_msgs::INTEGER, a_available );
            out->set_int_value( a_value );
            out->set_int_min( a_value );
            out->set_int_max( a_value );
            out->set_unit( a_unit );
        };

        auto addFloat = [ &add ]( const std::string& a_name, const std::string& a_display, const std::string& a_description, double a_value,
                                  const std::string& a_unit, int a_precision )
        {
            camera_msgs::Feature* out = add( a_name, a_display, a_description, camera_msgs::FLOAT );
            out->set_float_value( a_value );
            out->set_float_min( a_value );
            out->set_float_max( a_value );
            out->set_float_precision( a_precision );
            out->set_unit( a_unit );
        };

        auto addBoolean = [ &add ]( const std::string& a_name, const std::string& a_display, const std::string& a_description, ASI_BOOL a_value )
        {
            add( a_name, a_display, a_description, camera_msgs::BOOLEAN )->set_bool_value( a_value == ASI_TRUE );
        };

        auto addString = [ &add ]( const std::string& a_name, const std::string& a_display, const std::string& a_description,
                                   const std::string& a_value )
        {
            add( a_name, a_display, a_description, camera_msgs::STRING, !a_value.empty() )->set_string_value( a_value );
        };

        addInteger( "SensorWidth", "Sensor width", "Pixels in a row of the sensor, unbinned", info.MaxWidth, "px" );
        addInteger( "SensorHeight", "Sensor height", "Rows of the sensor, unbinned", info.MaxHeight, "px" );
        addFloat( "PixelSize", "Pixel size", "Size of a sensor pixel", info.PixelSize, "µm", 2 );
        camera_msgs::Feature* bayer = add( "BayerPattern", "Bayer pattern", "Colour filter of the sensor's top left pixels", camera_msgs::ENUMERATION );
        // In ZWO's ASI_BAYER_PATTERN order, after Mono.
        static const char* const patterns[] = { "Mono", "RG", "BG", "GR", "GB" };
        for( const char* name : patterns )
        {
            addEntry( *bayer, name, name );
        }

        bayer->set_string_value( info.IsColorCam == ASI_TRUE ? patterns[ 1 + std::clamp( static_cast< int >( info.BayerPattern ), 0, 3 ) ] : patterns[ 0 ] );
        addInteger( "BitDepth", "Bit depth", "Bits of the sensor's converter", info.BitDepth, "bit" );
        addFloat( "ElectronsPerADU", "Electrons per ADU", "Electrons per step of the converter, at the lowest gain", info.ElecPerADU, "e-/ADU", 3 );
        addBoolean( "MechanicalShutter", "Mechanical shutter", "The camera can close a shutter (dark frames)", info.MechanicalShutter );
        addBoolean( "ST4Port", "ST4 port", "The camera has an ST4 guide port", info.ST4Port );
        addBoolean( "CoolerCamera", "Cooled camera", "The camera has a cooler", info.IsCoolerCam );
        addBoolean( "USB3Camera", "USB 3 camera", "The camera is a USB 3 camera", info.IsUSB3Camera );
        addBoolean( "USB3Host", "USB 3 connection", "The camera is connected to a USB 3 port", info.IsUSB3Host );
        addBoolean( "TriggerCamera", "Trigger camera", "The camera can be triggered", info.IsTriggerCam );

        // ZWO's suggested gains and offsets (ASIGetGainOffset, ASIGetLMHGainOffset).
        const int* gainOffsets = m_camera->m_gainOffsets;
        const bool hasGainOffsets = m_camera->m_gainOffsetsError == ASI_SUCCESS;
        addInteger( "OffsetHighestDR", "Offset for highest dynamic range", "ZWO's offset at the gain with the highest dynamic range", gainOffsets[ 0 ], "",
                    hasGainOffsets );
        addInteger( "OffsetUnityGain", "Offset at unity gain", "ZWO's offset at unity gain", gainOffsets[ 1 ], "", hasGainOffsets );
        addInteger( "GainLowestRN", "Gain for lowest read noise", "ZWO's gain with the lowest read noise", gainOffsets[ 2 ], "", hasGainOffsets );
        addInteger( "OffsetLowestRN", "Offset for lowest read noise", "ZWO's offset at the gain with the lowest read noise", gainOffsets[ 3 ], "",
                    hasGainOffsets );
        const int* lmh = m_camera->m_lmhGainOffsets;
        const bool hasLmh = m_camera->m_lmhError == ASI_SUCCESS;
        addInteger( "GainLow", "Low gain", "ZWO's low gain", lmh[ 0 ], "", hasLmh );
        addInteger( "GainMedium", "Medium gain", "ZWO's medium gain", lmh[ 1 ], "", hasLmh );
        addInteger( "GainHigh", "High gain", "ZWO's high gain", lmh[ 2 ], "", hasLmh );
        addInteger( "OffsetHigh", "Offset at high gain", "ZWO's offset at the high gain", lmh[ 3 ], "", hasLmh );

        // ASIGetID's 8 bytes, as 16 hex digits.
        std::string userId;
        for( const char byte : m_camera->m_userId )
        {
            char text[ 3 ] = {};
            std::snprintf( text, sizeof( text ), "%02x", static_cast< unsigned char >( byte ) );
            userId += text;
        }

        addString( "UserID", "User ID", "The ID stored in the camera", userId );
        const char* version = ASIGetSDKVersion();
        addString( "SDKVersion", "SDK version", "Version of ZWO's SDK SensorInterface uses", version ? version : "" );
    }

    static bool isFormat( const std::string& a_name )
    {
        return a_name == "Width" || a_name == "Height" || a_name == "OffsetX" || a_name == "OffsetY" || a_name == "Binning" || a_name == "PixelFormat";
    }

    void setControl( const camera_msgs::SetFeature& a_msg, const std::function< void( int ) >& a_done )
    {
        const int id = m_camera->m_info.CameraID;
        for( const ASI_CONTROL_CAPS& caps : m_camera->m_caps )
        {
            if( a_msg.name() != caps.Name )
            {
                continue;
            }

            long value = 0;
            ASI_BOOL isAuto = ASI_FALSE;
            ASIGetControlValue( id, caps.ControlType, &value, &isAuto );
            if( a_msg.set_auto() )
            {
                isAuto = a_msg.is_auto() ? ASI_TRUE : ASI_FALSE;
            }
            else
            {
                isAuto = ASI_FALSE;
                if( caps.ControlType == ASI_FLIP )
                {
                    for( int i = 0; i < 4; i++ )
                    {
                        if( a_msg.string_value() == sm_flips[ i ] )
                        {
                            value = i;
                        }
                    }
                }
                else if( caps.MinValue == 0 && caps.MaxValue == 1 )
                {
                    value = a_msg.bool_value() ? 1 : 0;
                }
                else
                {
                    value = static_cast< long >( std::clamp< int64_t >( a_msg.int_value(), caps.MinValue, caps.MaxValue ) );
                }
            }

            a_done( ASISetControlValue( id, caps.ControlType, value, isAuto ) );
            return;
        }

        a_done( ASI_ERROR_INVALID_CONTROL_TYPE );
    }

    // The format with one feature's value, not yet fitted to the sensor (see fitFormat()).
    void changeFormat( Format& a_format, const camera_msgs::SetFeature& a_msg ) const
    {
        const std::string& name = a_msg.name();
        int bin = std::max( 1, a_format.m_bin );
        int width = a_format.m_width;
        int height = a_format.m_height;
        int x = a_format.m_startX;
        int y = a_format.m_startY;
        if( name == "Binning" )
        {
            const int newBin = std::max( 1, std::atoi( a_msg.string_value().c_str() ) );
            width = width * bin / newBin;
            height = height * bin / newBin;
            x = x * bin / newBin;
            y = y * bin / newBin;
            bin = newBin;
        }
        else if( name == "PixelFormat" )
        {
            for( int type = ASI_IMG_RAW8; type <= ASI_IMG_Y8; type++ )
            {
                if( a_msg.string_value() == imageTypeName( type ) )
                {
                    a_format.m_imageType = type;
                }
            }
        }
        else if( name == "Width" )
        {
            width = static_cast< int >( a_msg.int_value() );
        }
        else if( name == "Height" )
        {
            height = static_cast< int >( a_msg.int_value() );
        }
        else if( name == "OffsetX" )
        {
            x = static_cast< int >( a_msg.int_value() );
        }
        else if( name == "OffsetY" )
        {
            y = static_cast< int >( a_msg.int_value() );
        }

        a_format.m_bin = bin;
        a_format.m_width = width;
        a_format.m_height = height;
        a_format.m_startX = x;
        a_format.m_startY = y;
    }

    // Keeps the format inside the sensor and on ZWO's multiples.
    void fitFormat( Format& a_format ) const
    {
        const ASI_CAMERA_INFO& info = m_camera->m_info;
        const int bin = std::max( 1, a_format.m_bin );
        int width = a_format.m_width;
        int height = a_format.m_height;
        int x = a_format.m_startX;
        int y = a_format.m_startY;
        const int sensorWidth = static_cast< int >( info.MaxWidth ) / bin;
        const int sensorHeight = static_cast< int >( info.MaxHeight ) / bin;
        width = std::clamp( width / 8 * 8, 8, sensorWidth / 8 * 8 );
        height = std::clamp( height / 2 * 2, 2, sensorHeight / 2 * 2 );
        // Changing the size keeps the image on the sensor by moving it, if needed.
        x = std::clamp( x / 2 * 2, 0, std::max( 0, sensorWidth - width ) / 2 * 2 );
        y = std::clamp( y / 2 * 2, 0, std::max( 0, sensorHeight - height ) / 2 * 2 );
        a_format.m_bin = bin;
        a_format.m_width = width;
        a_format.m_height = height;
        a_format.m_startX = x;
        a_format.m_startY = y;
    }

    AsiCapture* m_capture;
    Camera* m_camera;
};

std::vector< FeatureCamera* > AsiCapture::featureCameras()
{
    std::vector< FeatureCamera* > cameras;
    for( const auto& camera : m_cameras )
    {
        cameras.push_back( camera->m_generic.get() );
    }

    return cameras;
}

AsiCapture::AsiCapture()
{
    const int count = ASIGetNumOfConnectedCameras();
    for( int index = 0; index < count; index++ )
    {
        auto camera = std::make_unique< Camera >();
        if( ASIGetCameraProperty( &camera->m_info, index ) != ASI_SUCCESS )
        {
            continue;
        }

        const int id = camera->m_info.CameraID;
        int error = ASIOpenCamera( id );
        if( error == ASI_SUCCESS )
        {
            error = ASIInitCamera( id );
        }

        if( error != ASI_SUCCESS )
        {
            std::cerr << "ASI: cannot open " << camera->m_info.Name << " (camera " << id << "), error " << error << std::endl;
            ASICloseCamera( id );
            continue;
        }

        ASI_SN serial{};
        if( ASIGetSerialNumber( id, &serial ) == ASI_SUCCESS )
        {
            char text[ 17 ] = {};
            for( int i = 0; i < 8; i++ )
            {
                std::snprintf( text + 2 * i, 3, "%02x", serial.id[ i ] );
            }

            camera->m_serialNumber = text;
        }

        ASI_ID userId{};
        if( ASIGetID( id, &userId ) == ASI_SUCCESS )
        {
            camera->m_userId.assign( reinterpret_cast< const char* >( userId.id ), sizeof( userId.id ) );
        }

        int* const gainOffsets = camera->m_gainOffsets;
        camera->m_gainOffsetsError = ASIGetGainOffset( id, &gainOffsets[ 0 ], &gainOffsets[ 1 ], &gainOffsets[ 2 ], &gainOffsets[ 3 ] );
        int* const lmh = camera->m_lmhGainOffsets;
        camera->m_lmhError = ASIGetLMHGainOffset( id, &lmh[ 0 ], &lmh[ 1 ], &lmh[ 2 ], &lmh[ 3 ] );

        int controls = 0;
        ASIGetNumOfControls( id, &controls );
        for( int i = 0; i < controls; i++ )
        {
            ASI_CONTROL_CAPS caps{};
            if( ASIGetControlCaps( id, i, &caps ) == ASI_SUCCESS )
            {
                camera->m_caps.push_back( caps );
            }
        }

        // Room for the largest frame the camera can send: full sensor in RGB24 or RAW16.
        bool canRgb24 = false;
        for( const ASI_IMG_TYPE type : camera->m_info.SupportedVideoFormat )
        {
            if( type == ASI_IMG_END )
            {
                break;
            }

            canRgb24 = canRgb24 || type == ASI_IMG_RGB24;
        }

        camera->m_streamName = "ASI_" + std::to_string( id );
        camera->m_writer = std::make_unique< sepia::Writer >( camera->m_streamName, 1, camera->m_info.MaxWidth, camera->m_info.MaxHeight,
                                                              canRgb24 ? 24 : 16, sm_streamBuffers );
        // Up to 1.3 GB per camera: free it when SensorInterface exits.
        camera->m_writer->setRemoveOnExit( true );
        readFormat( camera.get() );
        share( camera.get() );
        camera->m_generic = std::make_unique< Generic >( this, camera.get() );

        std::cout << "ASI: " << camera->m_info.Name << " (camera " << id << ", " << camera->m_info.MaxWidth << "x"
                  << camera->m_info.MaxHeight << ") on stream " << camera->m_streamName << std::endl;
        m_cameras.push_back( std::move( camera ) );
    }

    if( m_cameras.empty() )
    {
        std::cerr << "ASI: no camera could be opened." << std::endl;
    }
}

AsiCapture::~AsiCapture()
{
    stop();
    join();
    for( const auto& camera : m_cameras )
    {
        ASICloseCamera( camera->m_info.CameraID );
    }
}

std::size_t AsiCapture::getCameraCount() const
{
    return m_cameras.size();
}

void AsiCapture::start()
{
    for( const auto& camera : m_cameras )
    {
        camera->m_thread = std::thread( &AsiCapture::cameraThread, this, camera.get() );
    }
}

void AsiCapture::stop()
{
    m_terminate = true;
    for( const auto& camera : m_cameras )
    {
        camera->m_wake.notify_all();
    }
}

void AsiCapture::join()
{
    for( const auto& camera : m_cameras )
    {
        if( camera->m_thread.joinable() )
        {
            camera->m_thread.join();
        }
    }
}

bool AsiCapture::isTerminated()
{
    return m_terminate;
}

void AsiCapture::queue( Camera* a_camera, std::function< void() > a_command )
{
    {
        std::lock_guard< std::mutex > lock( a_camera->m_mutex );
        a_camera->m_commands.push_back( std::move( a_command ) );
    }

    a_camera->m_wake.notify_all();
}

void AsiCapture::cameraThread( Camera* a_camera )
{
    sepia::comm2::ScopedMessageSender sender;
    while( !m_terminate )
    {
        std::function< void() > command;
        {
            std::unique_lock< std::mutex > lock( a_camera->m_mutex );
            if( !a_camera->m_videoRunning && a_camera->m_commands.empty() )
            {
                // Idle, or polling an exposure: wake up for commands.
                const auto wait = a_camera->m_exposing ? sm_exposurePoll : sm_idleWait;
                a_camera->m_wake.wait_for( lock, wait, [ & ]
                { return m_terminate || !a_camera->m_commands.empty(); } );
            }

            if( !a_camera->m_commands.empty() )
            {
                command = std::move( a_camera->m_commands.front() );
                a_camera->m_commands.pop_front();
            }
        }

        if( command )
        {
            command();
        }
        else if( a_camera->m_videoRunning )
        {
            readVideoFrame( a_camera );
        }
        else if( a_camera->m_exposing )
        {
            checkExposure( a_camera );
        }

        share( a_camera );
    }

    const int id = a_camera->m_info.CameraID;
    if( a_camera->m_videoRunning )
    {
        ASIStopVideoCapture( id );
    }

    if( a_camera->m_exposing )
    {
        ASIStopExposure( id );
    }
}

void AsiCapture::readFormat( Camera* a_camera )
{
    const int id = a_camera->m_info.CameraID;
    int width = 0;
    int height = 0;
    int bin = 0;
    ASI_IMG_TYPE type = ASI_IMG_RAW8;
    int startX = 0;
    int startY = 0;
    ASIGetROIFormat( id, &width, &height, &bin, &type );
    ASIGetStartPos( id, &startX, &startY );
    a_camera->m_format.m_width = width;
    a_camera->m_format.m_height = height;
    a_camera->m_format.m_bin = bin;
    a_camera->m_format.m_imageType = type;
    a_camera->m_format.m_startX = startX;
    a_camera->m_format.m_startY = startY;
}

void AsiCapture::share( Camera* a_camera )
{
    std::lock_guard< std::mutex > lock( a_camera->m_mutex );
    a_camera->m_shared.m_format = a_camera->m_format;
    a_camera->m_shared.m_videoRunning = a_camera->m_videoRunning;
    a_camera->m_shared.m_exposureStatus = a_camera->m_exposureStatus;
    a_camera->m_shared.m_frameNumber = a_camera->m_frameNumber;
}

void AsiCapture::report( Camera* a_camera )
{
    share( a_camera );
    static_cast< Generic* >( a_camera->m_generic.get() )->reportChanged();
}

int AsiCapture::setFormat( Camera* a_camera, const Format& a_format )
{
    const int id = a_camera->m_info.CameraID;
    const bool wasRunning = a_camera->m_videoRunning;
    if( wasRunning )
    {
        ASIStopVideoCapture( id );
    }

    int error = ASISetROIFormat( id, a_format.m_width, a_format.m_height, a_format.m_bin,
                                 static_cast< ASI_IMG_TYPE >( a_format.m_imageType ) );
    if( error == ASI_SUCCESS )
    {
        error = ASISetStartPos( id, a_format.m_startX, a_format.m_startY );
    }

    readFormat( a_camera );
    if( wasRunning )
    {
        const int restartError = ASIStartVideoCapture( id );
        a_camera->m_videoRunning = restartError == ASI_SUCCESS;
    }

    return error;
}

int AsiCapture::startVideo( Camera* a_camera )
{
    int error = ASI_SUCCESS;
    if( a_camera->m_exposing )
    {
        error = ASI_ERROR_EXPOSURE_IN_PROGRESS;
    }
    else if( !a_camera->m_videoRunning )
    {
        error = ASIStartVideoCapture( a_camera->m_info.CameraID );
        a_camera->m_videoRunning = error == ASI_SUCCESS;
    }

    return error;
}

int AsiCapture::stopVideo( Camera* a_camera )
{
    int error = ASI_SUCCESS;
    if( a_camera->m_videoRunning )
    {
        error = ASIStopVideoCapture( a_camera->m_info.CameraID );
        a_camera->m_videoRunning = false;
    }

    return error;
}

int AsiCapture::startExposure( Camera* a_camera, bool a_isDark )
{
    int error = ASI_SUCCESS;
    if( a_camera->m_videoRunning )
    {
        error = ASI_ERROR_VIDEO_MODE_ACTIVE;
    }
    else if( a_camera->m_exposing )
    {
        error = ASI_ERROR_EXPOSURE_IN_PROGRESS;
    }
    else
    {
        error = ASIStartExposure( a_camera->m_info.CameraID, a_isDark ? ASI_TRUE : ASI_FALSE );
        a_camera->m_exposing = error == ASI_SUCCESS;
        a_camera->m_exposureStatus = a_camera->m_exposing ? ASI_EXP_WORKING : ASI_EXP_FAILED;
    }

    return error;
}

void AsiCapture::readVideoFrame( Camera* a_camera )
{
    const int id = a_camera->m_info.CameraID;
    const Format& format = a_camera->m_format;
    const auto type = static_cast< ASI_IMG_TYPE >( format.m_imageType );
    const int bytes = bytesPerPixel( type );
    if( !a_camera->m_writer->setSize( 0, format.m_width, format.m_height, bytes * 8 ) )
    {
        ASIStopVideoCapture( id );
        a_camera->m_videoRunning = false;
        std::cerr << "ASI: " << a_camera->m_info.Name << ": the frame does not fit the stream, video stopped" << std::endl;
        report( a_camera );
        return;
    }

    // Wait for two exposures plus the readout, as ZWO recommends.
    long exposureUs = 0;
    ASI_BOOL isAuto = ASI_FALSE;
    ASIGetControlValue( id, ASI_EXPOSURE, &exposureUs, &isAuto );
    const int waitMs = static_cast< int >( exposureUs / 500 ) + 500;

    auto* buffer = reinterpret_cast< unsigned char* >( a_camera->m_writer->getAddress( 0 ) );
    const long size = static_cast< long >( format.m_width ) * format.m_height * bytes;
    const int error = ASIGetVideoData( id, buffer, size, waitMs );
    if( error == ASI_SUCCESS )
    {
        publishFrame( a_camera );
    }
    else if( error != ASI_ERROR_TIMEOUT )
    {
        ASIStopVideoCapture( id );
        a_camera->m_videoRunning = false;
        std::cerr << "ASI: " << a_camera->m_info.Name << ": " << asiError( error ) << ", video stopped" << std::endl;
        report( a_camera );
    }
}

void AsiCapture::checkExposure( Camera* a_camera )
{
    const int id = a_camera->m_info.CameraID;
    ASI_EXPOSURE_STATUS status = ASI_EXP_FAILED;
    int error = ASIGetExpStatus( id, &status );
    if( error == ASI_SUCCESS && status == ASI_EXP_WORKING )
    {
        return;
    }

    a_camera->m_exposing = false;
    if( error == ASI_SUCCESS && status == ASI_EXP_SUCCESS )
    {
        const Format& format = a_camera->m_format;
        const int bytes = bytesPerPixel( static_cast< ASI_IMG_TYPE >( format.m_imageType ) );
        if( a_camera->m_writer->setSize( 0, format.m_width, format.m_height, bytes * 8 ) )
        {
            auto* buffer = reinterpret_cast< unsigned char* >( a_camera->m_writer->getAddress( 0 ) );
            const long size = static_cast< long >( format.m_width ) * format.m_height * bytes;
            error = ASIGetDataAfterExp( id, buffer, size );
        }
        else
        {
            error = ASI_ERROR_INVALID_SIZE;
        }

        if( error == ASI_SUCCESS )
        {
            publishFrame( a_camera );
        }
        else
        {
            status = ASI_EXP_FAILED;
        }
    }

    a_camera->m_exposureStatus = status;
    report( a_camera );
}

void AsiCapture::publishFrame( Camera* a_camera )
{
    const Format& format = a_camera->m_format;
    const auto type = static_cast< ASI_IMG_TYPE >( format.m_imageType );
    timeval now{};
    gettimeofday( &now, nullptr );

    sepia::Stream::image_header_t* header = a_camera->m_writer->getHeader( 0 );
    header->fourcc = fourcc( type, a_camera->m_info.IsColorCam == ASI_TRUE, a_camera->m_info.BayerPattern );
    header->channels = type == ASI_IMG_RGB24 ? 3 : 1;
    header->frame_number = ++a_camera->m_frameNumber;
    header->frame_counter = a_camera->m_frameNumber;
    header->tv_sec = static_cast< uint32_t >( now.tv_sec );
    header->tv_usec = static_cast< uint32_t >( now.tv_usec );
    // The format the frame was read with: its place on the sensor, in binned pixels as ZWO gives it.
    header->offset_x = static_cast< uint32_t >( std::max( 0, format.m_startX ) );
    header->offset_y = static_cast< uint32_t >( std::max( 0, format.m_startY ) );
    header->binning = static_cast< uint32_t >( std::max( 1, format.m_bin ) );
    // RAW16 carries the sensor's bits at the top of 16 bits, or shifted down to their own values.
    const int bits = std::clamp( a_camera->m_info.BitDepth, 8, 16 );
    header->bit_depth = type == ASI_IMG_RAW16 ? static_cast< uint32_t >( bits ) : 8u;
    header->bit_shift = type == ASI_IMG_RAW16 ? static_cast< uint32_t >( 16 - bits ) : 0u;
    if( type == ASI_IMG_RAW16 && bits < 16 && !a_camera->m_shiftBits )
    {
        auto* values = reinterpret_cast< uint16_t* >( a_camera->m_writer->getAddress( 0 ) );
        const size_t count = static_cast< size_t >( format.m_width ) * format.m_height;
        const int shift = 16 - bits;
        for( size_t i = 0; i < count; i++ )
        {
            values[ i ] = static_cast< uint16_t >( values[ i ] >> shift );
        }

        header->bit_shift = 0;
    }

    a_camera->m_writer->update();
}
