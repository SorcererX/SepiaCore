#ifndef RECORDING_H
#define RECORDING_H
#include <cstdint>
#include <cstring>

// The start of each recording file. After it, frame by frame: the group header, the image headers (image_header_size
// bytes each) and the images' data. Files without it are recordings from before it: image headers then end before
// image_header_t's offset_x.
struct RecordingHeader
{
    static constexpr char sm_magic[ 8 ] = { 'S', 'E', 'P', 'I', 'A', 'R', 'E', 'C' };
    static constexpr uint32_t sm_version = 1;

    char magic[ 8 ];
    uint32_t version;
    uint32_t image_header_size;

    bool valid() const
    {
        return std::memcmp( magic, sm_magic, sizeof( magic ) ) == 0;
    }
};

#endif // RECORDING_H
