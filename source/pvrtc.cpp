#include <cstdint>
#include "../vendor/pvrtc/PVRTDecompress.h"

extern "C" uint32_t decode_pvrtc(const void *data, unsigned two_bit, unsigned width,
                                 unsigned height, uint8_t *rgba)
{
    return pvr::PVRTDecompressPVRTC(data, two_bit, width, height, rgba);
}
