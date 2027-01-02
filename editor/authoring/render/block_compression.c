#include "render/block_compression.h"

#include <SDL3/SDL.h>

#define STB_DXT_IMPLEMENTATION
#include <stb_dxt.h>

uint8_t* block_compress(const uint8_t* rgba, int width, int height, GpuFormat format, uint8_t* out)
{
    for (int by = 0; by < height; by += 4)
    {
        for (int bx = 0; bx < width; bx += 4)
        {
            uint8_t block[64];

            for (int y = 0; y < 4; y++)
            {
                for (int x = 0; x < 4; x++)
                {
                    const uint8_t* texel = &rgba[((size_t)SDL_min(by + y, height - 1) * (size_t)width + (size_t)SDL_min(bx + x, width - 1)) * 4];

                    if (format == GPU_FORMAT_BC5)
                    {
                        block[(y * 4 + x) * 2] = texel[0];
                        block[(y * 4 + x) * 2 + 1] = texel[1];
                    }
                    else
                    {
                        SDL_memcpy(&block[(y * 4 + x) * 4], texel, 4);
                    }
                }
            }

            if (format == GPU_FORMAT_BC5)
            {
                stb_compress_bc5_block(out, block);
                out += 16;
            }
            else
            {
                int alpha = format == GPU_FORMAT_BC3 || format == GPU_FORMAT_BC3_SRGB;
                stb_compress_dxt_block(out, block, alpha, STB_DXT_HIGHQUAL);
                out += alpha ? 16 : 8;
            }
        }
    }

    return out;
}
