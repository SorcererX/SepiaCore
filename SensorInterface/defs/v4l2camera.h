#ifndef V4L2CAMERA_H
#define V4L2CAMERA_H
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/videodev2.h>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// A V4L2 video capture device (a UVC webcam, a capture card): its formats, frame sizes, frame rates and controls,
// and streaming into memory-mapped buffers. Not thread safe, except wait(): V4L2Capture locks around it. Errors
// throw V4L2Camera::Error with the device's and the system's message.
class V4L2Camera
{
public:
    // An error of the device, with the system's error number (ENODEV once it is unplugged).
    class Error : public std::runtime_error
    {
    public:
        Error( const std::string& a_message, int a_errno )
            : std::runtime_error( a_message )
            , m_errno( a_errno )
        {
        }

        bool gone() const
        {
            return m_errno == ENODEV || m_errno == ENOENT;
        }

        int m_errno;
    };

    // The video device nodes, /dev/video0, 1, ... in order (capture devices or not).
    static std::vector< std::string > nodes();

    struct Size
    {
        uint32_t m_width = 0;
        uint32_t m_height = 0;
    };

    // A frame interval: m_numerator / m_denominator seconds.
    struct Interval
    {
        uint32_t m_numerator = 0;
        uint32_t m_denominator = 0;
    };

    // A filled buffer, valid until release().
    struct Frame
    {
        const uint8_t* m_data = nullptr;
        std::size_t m_size = 0;
        uint32_t m_index = 0;
    };

    explicit V4L2Camera( const std::string& a_device );
    ~V4L2Camera();
    V4L2Camera( const V4L2Camera& ) = delete;
    V4L2Camera& operator=( const V4L2Camera& ) = delete;

    // Whether a_device captures video (UVC cameras also have a metadata node, which does not).
    static bool isCapture( const std::string& a_device );

    const std::string& device() const;
    const std::string& card() const;
    const std::string& driver() const;
    const std::string& busInfo() const;
    // The USB serial number, from sysfs, or empty.
    const std::string& serial() const;

    std::vector< v4l2_fmtdesc > formats() const;
    // The frame sizes of a format; stepwise ranges as the common sizes within them, and their ends.
    std::vector< Size > sizes( uint32_t a_format ) const;
    // The frame intervals of a format and size, shortest first; a range as its ends.
    std::vector< Interval > intervals( uint32_t a_format, Size a_size ) const;

    v4l2_pix_format format() const;
    // The device takes the nearest format it has, and says which (only while not streaming).
    v4l2_pix_format setFormat( uint32_t a_format, Size a_size );
    // The current frame interval, or 0/0 when the device has none.
    Interval interval() const;
    void setInterval( Interval a_interval );

    // The controls, classes included (their names), as VIDIOC_QUERY_EXT_CTRL gives them.
    std::vector< v4l2_query_ext_ctrl > controls() const;
    // A menu control's entries (some indices are skipped by the driver).
    std::vector< v4l2_querymenu > menu( const v4l2_query_ext_ctrl& a_control ) const;
    // Integer, boolean, menu and 64-bit controls.
    int64_t control( const v4l2_query_ext_ctrl& a_control ) const;
    void setControl( const v4l2_query_ext_ctrl& a_control, int64_t a_value );
    std::string stringControl( const v4l2_query_ext_ctrl& a_control ) const;

    void start( unsigned a_buffers );
    void stop();
    bool streaming() const;
    // Whether a frame is ready within a_timeoutMs (also false on an error: dequeue() then says which).
    bool wait( int a_timeoutMs ) const;
    // The next filled buffer, or false when there is none yet.
    bool dequeue( Frame& a_frame );
    void release( const Frame& a_frame );

private:
    void request( unsigned long a_request, void* a_argument, const char* a_what ) const;

    int m_fd = -1;
    std::string m_device;
    std::string m_card;
    std::string m_driver;
    std::string m_busInfo;
    std::string m_serial;
    // The controls whose values are negated (their direction is the other way than V4L2's on this camera).
    std::set< uint32_t > m_reversed;

    // The controls that move in coarser steps than they say, and how they are sent.
    struct Step
    {
        int64_t m_step;
        int64_t m_maximum;
        int64_t m_sendOffset;
    };

    std::map< uint32_t, Step > m_stepped;
    // The controls that take only some values (ascending).
    std::map< uint32_t, std::vector< int64_t > > m_listed;

    // The controls that are automatic unless another control (m_on) has a value: inactive otherwise.
    struct Dependency
    {
        uint32_t m_on;
        int64_t m_value;
    };

    std::map< uint32_t, Dependency > m_dependent;

    struct Buffer
    {
        void* m_start = nullptr;
        std::size_t m_length = 0;
    };

    std::vector< Buffer > m_buffers;
    bool m_streaming = false;
};

#endif // V4L2CAMERA_H
