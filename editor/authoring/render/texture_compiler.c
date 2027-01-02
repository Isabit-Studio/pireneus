#include "render/texture_compiler.h"

#include <SDL3/SDL.h>

#define STB_DXT_IMPLEMENTATION
#include <stb_dxt.h>

static void* store(int width, int height, int mip_count, GpuFormat format, const uint8_t* const* mips, size_t* out_size)
{
    size_t size = sizeof(PakTexture);

    for (int m = 0; m < mip_count; m++)
    {
        size += gpu_format_level_size(format, SDL_max(1, width >> m), SDL_max(1, height >> m));
    }

    PakTexture* texture = SDL_calloc(1, size);
    texture->width = width;
    texture->height = height;
    texture->format = format;
    texture->mip_count = mip_count;

    uint8_t* out = (uint8_t*)(texture + 1);

    for (int m = 0; mips && m < mip_count; m++)
    {
        size_t level = gpu_format_level_size(format, SDL_max(1, width >> m), SDL_max(1, height >> m));
        SDL_memcpy(out, mips[m], level);
        out += level;
    }

    *out_size = size;
    return texture;
}

static int has_alpha(const PbrImage* image)
{
    size_t count = (size_t)image->width * (size_t)image->height;

    for (size_t i = 0; i < count; i++)
    {
        if (image->mips[0][i * 4 + 3] != 255)
        {
            return 1;
        }
    }

    return 0;
}

// A level's blocks ; the last ones repeat the edge's texels, in levels smaller than a block.
static uint8_t* compress_level(const uint8_t* rgba, int width, int height, GpuFormat format, uint8_t* out)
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

void* texture_compile(const PbrImage* image, int is_normal_map, int compress, size_t* out_size)
{
    int srgb = image->format == GPU_FORMAT_RGBA8_SRGB;

    if (!compress || (image->format != GPU_FORMAT_RGBA8 && !srgb) || image->width % 4 != 0 || image->height % 4 != 0)
    {
        return store(image->width, image->height, image->mip_count, image->format, (const uint8_t* const*)image->mips, out_size);
    }

    GpuFormat format = is_normal_map ? GPU_FORMAT_BC5 : has_alpha(image) ? (srgb ? GPU_FORMAT_BC3_SRGB : GPU_FORMAT_BC3) :
        srgb ? GPU_FORMAT_BC1_SRGB : GPU_FORMAT_BC1;
    PakTexture* texture = store(image->width, image->height, image->mip_count, format, NULL, out_size);
    uint8_t* out = (uint8_t*)(texture + 1);

    for (int m = 0; m < image->mip_count; m++)
    {
        out = compress_level(image->mips[m], SDL_max(1, image->width >> m), SDL_max(1, image->height >> m), format, out);
    }

    return texture;
}

int texture_split(PakTexture* texture, size_t* size, void** out_levels, size_t* out_sizes)
{
    const GpuFormat format = (GpuFormat)texture->format;
    const int block = gpu_format_is_compressed(format) ? 4 : 1;
    uint8_t* level = (uint8_t*)(texture + 1);
    size_t rest = *size - sizeof(PakTexture);
    int count = 0;

    // Each level kept is exactly half the one before, and made of whole blocks : what the GPU wants of a texture's first.
    while (rest > TEXTURE_BASE_SIZE && count + 1 < texture->mip_count && (texture->width >> count) % (2 * block) == 0 &&
        (texture->height >> count) % (2 * block) == 0)
    {
        out_sizes[count] = gpu_format_level_size(format, texture->width >> count, texture->height >> count);
        out_levels[count] = SDL_memcpy(SDL_malloc(out_sizes[count]), level, out_sizes[count]);
        level += out_sizes[count];
        rest -= out_sizes[count];
        count++;
    }

    SDL_memmove(texture + 1, level, rest);
    texture->first_mip = count;
    *size = sizeof(PakTexture) + rest;
    return count;
}

void* texture_compile_sprite(const uint8_t* rgba, int width, int height, size_t* out_size)
{
    return store(width, height, 1, GPU_FORMAT_RGBA8, &rgba, out_size);
}
