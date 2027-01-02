#ifndef _BLOCK_COMPRESSION_H_
#define _BLOCK_COMPRESSION_H_

#include <stdint.h>

#include "renderer/gpu.h" // formats only

#ifdef __cplusplus
extern "C" {
#endif

// An image's level in 4x4 blocks, as GPUs read them : BC1 and BC3 (sRGB or not), or BC5 from its red and green. The last
// blocks repeat the edge's texels, when it isn't a multiple of 4. Writes gpu_format_level_size() bytes at `out`, and returns
// their end.
uint8_t* block_compress(const uint8_t* rgba, int width, int height, GpuFormat format, uint8_t* out);

#ifdef __cplusplus
}
#endif

#endif // _BLOCK_COMPRESSION_H_
