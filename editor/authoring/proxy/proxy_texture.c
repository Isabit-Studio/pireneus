#include "proxy/proxy_texture.h"

#include <SDL3/SDL.h>

struct ProxyTexture
{
    int width;
    int height;
    int srgb;
    int first_level;             // what was left out
    int level_count;             // of those kept
    uint8_t* levels[GPU_MAX_MIPS];
    PbrTextureInfo info;
};

static float srgb_table[256];
static SDL_InitState srgb_state;

float proxy_srgb_to_linear(float c)
{
    return c <= 0.04045f ? c / 12.92f : SDL_powf((c + 0.055f) / 1.055f, 2.4f);
}

float proxy_linear_to_srgb(float c)
{
    c = SDL_clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * SDL_powf(c, 1.0f / 2.4f) - 0.055f;
}

// Textures are made on several threads at once.
static void prepare_table(void)
{
    if (SDL_ShouldInit(&srgb_state))
    {
        for (int i = 0; i < 256; i++)
        {
            srgb_table[i] = proxy_srgb_to_linear((float)i / 255.0f);
        }

        SDL_SetInitialized(&srgb_state, true);
    }
}

ProxyTexture* proxy_texture_create(const PbrImage* image, int max_size)
{
    if (image->mip_count < 1)
    {
        return NULL;
    }

    prepare_table();
    ProxyTexture* texture = SDL_calloc(1, sizeof(ProxyTexture));
    texture->width = image->width;
    texture->height = image->height;
    texture->info = image->info;
    texture->srgb = image->format == GPU_FORMAT_RGBA8_SRGB || image->format == GPU_FORMAT_BC1_SRGB || image->format == GPU_FORMAT_BC3_SRGB;

    while (max_size > 0 && texture->first_level + 1 < image->mip_count &&
        SDL_max(image->width >> texture->first_level, image->height >> texture->first_level) > max_size)
    {
        texture->first_level++;
    }

    for (int level = texture->first_level; level < image->mip_count; level++)
    {
        int width = SDL_max(1, image->width >> level);
        int height = SDL_max(1, image->height >> level);
        size_t size = (size_t)width * (size_t)height * 4;

        if (gpu_format_is_compressed(image->format))
        {
            texture->levels[texture->level_count++] = pbr_decode_bc(image->format, image->mips[level], width, height);
        }
        else
        {
            uint8_t* copy = SDL_malloc(size);
            SDL_memcpy(copy, image->mips[level], size);
            texture->levels[texture->level_count++] = copy;
        }
    }

    return texture;
}

ProxyTexture* proxy_texture_from_pixels(const uint8_t* rgba, int width, int height, int srgb)
{
    PbrImage image;
    pbr_image_from_pixels(rgba, width, height, srgb, &image);
    ProxyTexture* texture = proxy_texture_create(&image, 0);
    pbr_image_free(&image);
    return texture;
}

void proxy_texture_free(ProxyTexture* texture)
{
    for (int level = 0; texture && level < texture->level_count; level++)
    {
        SDL_free(texture->levels[level]);
    }

    SDL_free(texture);
}

const PbrTextureInfo* proxy_texture_info(const ProxyTexture* texture)
{
    return &texture->info;
}

void proxy_texture_size(const ProxyTexture* texture, int* out_width, int* out_height)
{
    *out_width = texture->width;
    *out_height = texture->height;
}

static int wrap(int i, int size)
{
    i %= size;
    return i < 0 ? i + size : i;
}

static void sample_level(const ProxyTexture* texture, int level, float u, float v, float out[4])
{
    int width = SDL_max(1, texture->width >> (level + texture->first_level));
    int height = SDL_max(1, texture->height >> (level + texture->first_level));
    const uint8_t* pixels = texture->levels[level];

    float x = (u - SDL_floorf(u)) * (float)width - 0.5f;
    float y = (v - SDL_floorf(v)) * (float)height - 0.5f;
    int x0 = (int)SDL_floorf(x);
    int y0 = (int)SDL_floorf(y);
    float fx = x - (float)x0;
    float fy = y - (float)y0;
    int xs[2] = { wrap(x0, width), wrap(x0 + 1, width) };
    int ys[2] = { wrap(y0, height), wrap(y0 + 1, height) };

    SDL_memset(out, 0, sizeof(float) * 4);

    for (int j = 0; j < 2; j++)
    {
        for (int i = 0; i < 2; i++)
        {
            const uint8_t* texel = &pixels[((size_t)ys[j] * (size_t)width + (size_t)xs[i]) * 4];
            float weight = (i ? fx : 1.0f - fx) * (j ? fy : 1.0f - fy);

            for (int c = 0; c < 3; c++)
            {
                out[c] += weight * (texture->srgb ? srgb_table[texel[c]] : (float)texel[c] / 255.0f);
            }

            out[3] += weight * (float)texel[3] / 255.0f;
        }
    }
}

void proxy_texture_sample(const ProxyTexture* texture, float u, float v, float footprint_u, float footprint_v, float out[4])
{
    // A scale that isn't finite (a degenerate triangle's) reads the last level.
    float texels = SDL_max(footprint_u * (float)texture->width, footprint_v * (float)texture->height);
    float level = texels > 1.0f ? SDL_logf(texels) * 1.442695f : 0.0f;
    level = level < 32.0f ? level - (float)texture->first_level : 32.0f;
    level = SDL_clamp(level, 0.0f, (float)(texture->level_count - 1));

    if (!(u > -1e6f && u < 1e6f && v > -1e6f && v < 1e6f))
    {
        u = v = 0.0f;
    }

    int base = (int)level;
    float blend = level - (float)base;
    sample_level(texture, base, u, v, out);

    if (blend > 0.01f && base + 1 < texture->level_count)
    {
        float next[4];
        sample_level(texture, base + 1, u, v, next);

        for (int c = 0; c < 4; c++)
        {
            out[c] += (next[c] - out[c]) * blend;
        }
    }
}
