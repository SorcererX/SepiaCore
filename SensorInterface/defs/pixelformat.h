#ifndef PIXELFORMAT_H
#define PIXELFORMAT_H

// The pixel formats SepiaStream's frames are tagged with are V4L2's codes (four characters), on every platform.
// Linux has them in linux/videodev2.h; elsewhere the ones SensorInterface uses are defined here, with V4L2's values.
#if __has_include( <linux/videodev2.h> )
#include <linux/videodev2.h>
#else
#include <cstdint>

constexpr uint32_t pixelFormatCode( char a_a, char a_b, char a_c, char a_d )
{
    return static_cast< uint32_t >( a_a ) | ( static_cast< uint32_t >( a_b ) << 8 ) | ( static_cast< uint32_t >( a_c ) << 16 ) |
           ( static_cast< uint32_t >( a_d ) << 24 );
}

constexpr uint32_t V4L2_PIX_FMT_GREY = pixelFormatCode( 'G', 'R', 'E', 'Y' );
constexpr uint32_t V4L2_PIX_FMT_Y16 = pixelFormatCode( 'Y', '1', '6', ' ' );
constexpr uint32_t V4L2_PIX_FMT_RGB24 = pixelFormatCode( 'R', 'G', 'B', '3' );
constexpr uint32_t V4L2_PIX_FMT_BGR24 = pixelFormatCode( 'B', 'G', 'R', '3' );
constexpr uint32_t V4L2_PIX_FMT_SBGGR8 = pixelFormatCode( 'B', 'A', '8', '1' );
constexpr uint32_t V4L2_PIX_FMT_SGBRG8 = pixelFormatCode( 'G', 'B', 'R', 'G' );
constexpr uint32_t V4L2_PIX_FMT_SGRBG8 = pixelFormatCode( 'G', 'R', 'B', 'G' );
constexpr uint32_t V4L2_PIX_FMT_SRGGB8 = pixelFormatCode( 'R', 'G', 'G', 'B' );
constexpr uint32_t V4L2_PIX_FMT_SBGGR16 = pixelFormatCode( 'B', 'Y', 'R', '2' );
constexpr uint32_t V4L2_PIX_FMT_SGBRG16 = pixelFormatCode( 'G', 'B', '1', '6' );
constexpr uint32_t V4L2_PIX_FMT_SGRBG16 = pixelFormatCode( 'G', 'R', '1', '6' );
constexpr uint32_t V4L2_PIX_FMT_SRGGB16 = pixelFormatCode( 'R', 'G', '1', '6' );
#endif

#endif // PIXELFORMAT_H
