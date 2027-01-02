#include "v4l2camera.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

namespace
{
    // An ioctl, again when a signal interrupted it.
    int xioctl( int a_fd, unsigned long a_request, void* a_argument )
    {
        int result;
        do
        {
            result = ioctl( a_fd, a_request, a_argument );
        } while( result == -1 && errno == EINTR );

        return result;
    }

    std::string text( const uint8_t* a_bytes, std::size_t a_size )
    {
        return std::string( reinterpret_cast< const char* >( a_bytes ), strnlen( reinterpret_cast< const char* >( a_bytes ), a_size ) );
    }

    // An attribute of the USB device a video node belongs to, such as its serial (/sys/class/video4linux/videoN/device
    // is its interface; the device is the folder above), or empty.
    std::string usbAttribute( const std::string& a_device, const char* a_name )
    {
        const std::string node = a_device.substr( a_device.find_last_of( '/' ) + 1 );
        char path[ PATH_MAX ];
        if( !realpath( ( "/sys/class/video4linux/" + node + "/device" ).c_str(), path ) )
        {
            return {};
        }

        std::ifstream file( std::string( path ) + "/../" + a_name );
        std::string value;
        std::getline( file, value );
        return value;
    }

    // Cameras whose controls go the other way than V4L2 says (by USB vendor:product): their values are negated,
    // so clients see V4L2's direction.
    struct Reversed
    {
        const char* m_usbId;
        uint32_t m_control;
    };

    const Reversed sm_reversed[] = {
        // Logitech C910: its digital pan moves the view left for greater values (V4L2: right); its tilt is right.
        { "046d:0821", V4L2_CID_PAN_ABSOLUTE },
    };

    // Common frame sizes, for devices that give a range of sizes.
    const V4L2Camera::Size sm_commonSizes[] = { { 320, 240 }, { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 960 }, { 1280, 1024 }, { 1600, 1200 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
}

V4L2Camera::V4L2Camera( const std::string& a_device )
    : m_device( a_device )
{
    m_fd = ::open( a_device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC );
    if( m_fd < 0 )
    {
        throw Error( a_device + ": " + std::strerror( errno ), errno );
    }

    v4l2_capability capability{};
    try
    {
        request( VIDIOC_QUERYCAP, &capability, "VIDIOC_QUERYCAP" );
    }
    catch( ... )
    {
        ::close( m_fd );
        throw;
    }

    const uint32_t caps = ( capability.capabilities & V4L2_CAP_DEVICE_CAPS ) ? capability.device_caps : capability.capabilities;
    if( !( caps & V4L2_CAP_VIDEO_CAPTURE ) || !( caps & V4L2_CAP_STREAMING ) )
    {
        ::close( m_fd );
        throw std::runtime_error( a_device + ": not a video capture device with streaming" );
    }

    m_card = text( capability.card, sizeof( capability.card ) );
    m_driver = text( capability.driver, sizeof( capability.driver ) );
    m_busInfo = text( capability.bus_info, sizeof( capability.bus_info ) );
    m_serial = usbAttribute( a_device, "serial" );
    const std::string usbId = usbAttribute( a_device, "idVendor" ) + ":" + usbAttribute( a_device, "idProduct" );
    for( const Reversed& reversed : sm_reversed )
    {
        if( usbId == reversed.m_usbId )
        {
            m_reversed.insert( reversed.m_control );
        }
    }
}

V4L2Camera::~V4L2Camera()
{
    try
    {
        stop();
    }
    catch( ... )
    {
    }

    ::close( m_fd );
}

std::vector< std::string > V4L2Camera::nodes()
{
    std::vector< int > numbers;
    if( DIR* folder = opendir( "/dev" ) )
    {
        while( const dirent* entry = readdir( folder ) )
        {
            int number = 0;
            char rest = 0;
            if( std::sscanf( entry->d_name, "video%d%c", &number, &rest ) == 1 )
            {
                numbers.push_back( number );
            }
        }

        closedir( folder );
    }

    std::sort( numbers.begin(), numbers.end() );
    std::vector< std::string > list;
    for( const int number : numbers )
    {
        list.push_back( "/dev/video" + std::to_string( number ) );
    }

    return list;
}

bool V4L2Camera::isCapture( const std::string& a_device )
{
    const int fd = ::open( a_device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC );
    if( fd < 0 )
    {
        return false;
    }

    v4l2_capability capability{};
    const bool ok = xioctl( fd, VIDIOC_QUERYCAP, &capability ) == 0;
    ::close( fd );
    const uint32_t caps = ( capability.capabilities & V4L2_CAP_DEVICE_CAPS ) ? capability.device_caps : capability.capabilities;
    return ok && ( caps & V4L2_CAP_VIDEO_CAPTURE ) && ( caps & V4L2_CAP_STREAMING );
}

const std::string& V4L2Camera::device() const
{
    return m_device;
}

const std::string& V4L2Camera::card() const
{
    return m_card;
}

const std::string& V4L2Camera::driver() const
{
    return m_driver;
}

const std::string& V4L2Camera::busInfo() const
{
    return m_busInfo;
}

const std::string& V4L2Camera::serial() const
{
    return m_serial;
}

void V4L2Camera::request( unsigned long a_request, void* a_argument, const char* a_what ) const
{
    if( xioctl( m_fd, a_request, a_argument ) == -1 )
    {
        throw Error( std::string( a_what ) + ": " + std::strerror( errno ), errno );
    }
}

std::vector< v4l2_fmtdesc > V4L2Camera::formats() const
{
    std::vector< v4l2_fmtdesc > list;
    for( uint32_t index = 0;; index++ )
    {
        v4l2_fmtdesc format{};
        format.index = index;
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if( xioctl( m_fd, VIDIOC_ENUM_FMT, &format ) == -1 )
        {
            break;
        }

        list.push_back( format );
    }

    return list;
}

std::vector< V4L2Camera::Size > V4L2Camera::sizes( uint32_t a_format ) const
{
    std::vector< Size > list;
    for( uint32_t index = 0;; index++ )
    {
        v4l2_frmsizeenum size{};
        size.index = index;
        size.pixel_format = a_format;
        if( xioctl( m_fd, VIDIOC_ENUM_FRAMESIZES, &size ) == -1 )
        {
            break;
        }

        if( size.type == V4L2_FRMSIZE_TYPE_DISCRETE )
        {
            list.push_back( { size.discrete.width, size.discrete.height } );
            continue;
        }

        // A range: its ends, and the common sizes in it.
        const v4l2_frmsize_stepwise& range = size.stepwise;
        const auto fits = [ & ]( const Size& a_size )
        {
            return a_size.m_width >= range.min_width && a_size.m_width <= range.max_width && a_size.m_height >= range.min_height &&
                   a_size.m_height <= range.max_height && ( range.step_width == 0 || ( a_size.m_width - range.min_width ) % range.step_width == 0 ) &&
                   ( range.step_height == 0 || ( a_size.m_height - range.min_height ) % range.step_height == 0 );
        };

        list.push_back( { range.min_width, range.min_height } );
        for( const Size& common : sm_commonSizes )
        {
            if( fits( common ) )
            {
                list.push_back( common );
            }
        }

        list.push_back( { range.max_width, range.max_height } );
        break;
    }

    return list;
}

std::vector< V4L2Camera::Interval > V4L2Camera::intervals( uint32_t a_format, Size a_size ) const
{
    std::vector< Interval > list;
    for( uint32_t index = 0;; index++ )
    {
        v4l2_frmivalenum interval{};
        interval.index = index;
        interval.pixel_format = a_format;
        interval.width = a_size.m_width;
        interval.height = a_size.m_height;
        if( xioctl( m_fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval ) == -1 )
        {
            break;
        }

        if( interval.type == V4L2_FRMIVAL_TYPE_DISCRETE )
        {
            list.push_back( { interval.discrete.numerator, interval.discrete.denominator } );
            continue;
        }

        list.push_back( { interval.stepwise.min.numerator, interval.stepwise.min.denominator } );
        list.push_back( { interval.stepwise.max.numerator, interval.stepwise.max.denominator } );
        break;
    }

    // Shortest (fastest) first.
    std::stable_sort( list.begin(), list.end(), []( const Interval& a_a, const Interval& a_b )
    { return uint64_t( a_a.m_numerator ) * a_b.m_denominator < uint64_t( a_b.m_numerator ) * a_a.m_denominator; } );
    return list;
}

v4l2_pix_format V4L2Camera::format() const
{
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request( VIDIOC_G_FMT, &format, "VIDIOC_G_FMT" );
    return format.fmt.pix;
}

v4l2_pix_format V4L2Camera::setFormat( uint32_t a_format, Size a_size )
{
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    format.fmt.pix.pixelformat = a_format;
    format.fmt.pix.width = a_size.m_width;
    format.fmt.pix.height = a_size.m_height;
    format.fmt.pix.field = V4L2_FIELD_NONE;
    request( VIDIOC_S_FMT, &format, "VIDIOC_S_FMT" );
    return format.fmt.pix;
}

V4L2Camera::Interval V4L2Camera::interval() const
{
    v4l2_streamparm parameters{};
    parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if( xioctl( m_fd, VIDIOC_G_PARM, &parameters ) == -1 || !( parameters.parm.capture.capability & V4L2_CAP_TIMEPERFRAME ) )
    {
        return {};
    }

    return { parameters.parm.capture.timeperframe.numerator, parameters.parm.capture.timeperframe.denominator };
}

void V4L2Camera::setInterval( Interval a_interval )
{
    v4l2_streamparm parameters{};
    parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parameters.parm.capture.timeperframe.numerator = a_interval.m_numerator;
    parameters.parm.capture.timeperframe.denominator = a_interval.m_denominator;
    request( VIDIOC_S_PARM, &parameters, "VIDIOC_S_PARM" );
}

std::vector< v4l2_query_ext_ctrl > V4L2Camera::controls() const
{
    std::vector< v4l2_query_ext_ctrl > list;
    v4l2_query_ext_ctrl control{};
    control.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    while( xioctl( m_fd, VIDIOC_QUERY_EXT_CTRL, &control ) == 0 )
    {
        if( m_reversed.count( control.id ) )
        {
            // The range as the negated values see it.
            const int64_t minimum = control.minimum;
            control.minimum = -control.maximum;
            control.maximum = -minimum;
            control.default_value = -control.default_value;
        }

        list.push_back( control );
        const uint32_t id = control.id;
        control = v4l2_query_ext_ctrl{};
        control.id = id | V4L2_CTRL_FLAG_NEXT_CTRL;
    }

    return list;
}

std::vector< v4l2_querymenu > V4L2Camera::menu( const v4l2_query_ext_ctrl& a_control ) const
{
    std::vector< v4l2_querymenu > list;
    for( int64_t index = a_control.minimum; index <= a_control.maximum; index++ )
    {
        v4l2_querymenu entry{};
        entry.id = a_control.id;
        entry.index = static_cast< uint32_t >( index );
        if( xioctl( m_fd, VIDIOC_QUERYMENU, &entry ) == 0 )
        {
            list.push_back( entry );
        }
    }

    return list;
}

int64_t V4L2Camera::control( const v4l2_query_ext_ctrl& a_control ) const
{
    v4l2_ext_control value{};
    value.id = a_control.id;
    v4l2_ext_controls controls{};
    controls.which = V4L2_CTRL_WHICH_CUR_VAL;
    controls.count = 1;
    controls.controls = &value;
    request( VIDIOC_G_EXT_CTRLS, &controls, a_control.name );
    const int64_t result = a_control.type == V4L2_CTRL_TYPE_INTEGER64 ? value.value64 : value.value;
    return m_reversed.count( a_control.id ) ? -result : result;
}

void V4L2Camera::setControl( const v4l2_query_ext_ctrl& a_control, int64_t a_value )
{
    if( m_reversed.count( a_control.id ) )
    {
        a_value = -a_value;
    }

    v4l2_ext_control value{};
    value.id = a_control.id;
    if( a_control.type == V4L2_CTRL_TYPE_INTEGER64 )
    {
        value.value64 = a_value;
    }
    else
    {
        value.value = static_cast< int32_t >( a_value );
    }

    v4l2_ext_controls controls{};
    controls.which = V4L2_CTRL_WHICH_CUR_VAL;
    controls.count = 1;
    controls.controls = &value;
    request( VIDIOC_S_EXT_CTRLS, &controls, a_control.name );
}

std::string V4L2Camera::stringControl( const v4l2_query_ext_ctrl& a_control ) const
{
    std::vector< char > bytes( static_cast< std::size_t >( a_control.maximum ) + 1, 0 );
    v4l2_ext_control value{};
    value.id = a_control.id;
    value.size = static_cast< uint32_t >( bytes.size() );
    value.string = bytes.data();
    v4l2_ext_controls controls{};
    controls.which = V4L2_CTRL_WHICH_CUR_VAL;
    controls.count = 1;
    controls.controls = &value;
    request( VIDIOC_G_EXT_CTRLS, &controls, a_control.name );
    return std::string( bytes.data() );
}

void V4L2Camera::start( unsigned a_buffers )
{
    if( m_streaming )
    {
        return;
    }

    v4l2_requestbuffers buffers{};
    buffers.count = a_buffers;
    buffers.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffers.memory = V4L2_MEMORY_MMAP;
    request( VIDIOC_REQBUFS, &buffers, "VIDIOC_REQBUFS" );
    try
    {
        for( uint32_t i = 0; i < buffers.count; i++ )
        {
            v4l2_buffer buffer{};
            buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buffer.memory = V4L2_MEMORY_MMAP;
            buffer.index = i;
            request( VIDIOC_QUERYBUF, &buffer, "VIDIOC_QUERYBUF" );
            void* start = mmap( nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, buffer.m.offset );
            if( start == MAP_FAILED )
            {
                throw Error( std::string( "mmap: " ) + std::strerror( errno ), errno );
            }

            m_buffers.push_back( { start, buffer.length } );
            request( VIDIOC_QBUF, &buffer, "VIDIOC_QBUF" );
        }

        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        request( VIDIOC_STREAMON, &type, "VIDIOC_STREAMON" );
        m_streaming = true;
    }
    catch( ... )
    {
        m_streaming = true;
        stop();
        throw;
    }
}

void V4L2Camera::stop()
{
    if( !m_streaming )
    {
        return;
    }

    m_streaming = false;
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    xioctl( m_fd, VIDIOC_STREAMOFF, &type );
    for( const Buffer& buffer : m_buffers )
    {
        munmap( buffer.m_start, buffer.m_length );
    }

    m_buffers.clear();
    // Frees the buffers, so the format can change.
    v4l2_requestbuffers buffers{};
    buffers.count = 0;
    buffers.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffers.memory = V4L2_MEMORY_MMAP;
    xioctl( m_fd, VIDIOC_REQBUFS, &buffers );
}

bool V4L2Camera::streaming() const
{
    return m_streaming;
}

bool V4L2Camera::wait( int a_timeoutMs ) const
{
    fd_set read;
    FD_ZERO( &read );
    FD_SET( m_fd, &read );
    timeval timeout{ a_timeoutMs / 1000, ( a_timeoutMs % 1000 ) * 1000 };
    return select( m_fd + 1, &read, nullptr, nullptr, &timeout ) > 0;
}

bool V4L2Camera::dequeue( Frame& a_frame )
{
    if( !m_streaming )
    {
        return false;
    }

    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    if( xioctl( m_fd, VIDIOC_DQBUF, &buffer ) == -1 )
    {
        if( errno == EAGAIN )
        {
            return false;
        }

        throw Error( std::string( "VIDIOC_DQBUF: " ) + std::strerror( errno ), errno );
    }

    // A buffer the device marked as broken is given back at once.
    if( ( buffer.flags & V4L2_BUF_FLAG_ERROR ) || buffer.index >= m_buffers.size() )
    {
        xioctl( m_fd, VIDIOC_QBUF, &buffer );
        return false;
    }

    a_frame.m_data = static_cast< const uint8_t* >( m_buffers[ buffer.index ].m_start );
    a_frame.m_size = buffer.bytesused;
    a_frame.m_index = buffer.index;
    return true;
}

void V4L2Camera::release( const Frame& a_frame )
{
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = a_frame.m_index;
    request( VIDIOC_QBUF, &buffer, "VIDIOC_QBUF" );
}
