// The asset browser's previews : images reduced, panoramas tone-mapped, materials on a sphere.

#include "assets/asset_thumbnails.h"

#include <SDL3/SDL.h>

#include "assets/asset_database.h"
#include "assets/builtin_materials.h"
#include "assets/hdr_image.h"
#include "assets/image_file.h"
#include "math/math3d.h"

#define THUMBNAIL_SIZE 128

// HDR panoramas are tone mapped for their preview.
static Texture* hdr_thumbnail(const char* absolute)
{
    HdrImage image;

    if (!hdr_image_load(absolute, &image))
    {
        return NULL;
    }

    int width = THUMBNAIL_SIZE;
    int height = THUMBNAIL_SIZE / 2;
    uint8_t* pixels = SDL_malloc((size_t)width * (size_t)height * 4);

    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            const float* p = &image.pixels[((size_t)(y * image.height / height) * (size_t)image.width + (size_t)(x * image.width / width)) * 3];
            uint8_t* o = &pixels[((size_t)y * (size_t)width + (size_t)x) * 4];

            for (int c = 0; c < 3; c++)
            {
                float mapped = p[c] / (1.0f + p[c]);
                o[c] = (uint8_t)(SDL_powf(mapped, 1.0f / 2.2f) * 255.0f);
            }

            o[3] = 255;
        }
    }

    Texture* texture = create_texture_from_pixels(pixels, width, height);

    SDL_free(pixels);
    hdr_image_free(&image);

    return texture;
}

typedef struct
{
    uint8_t* pixels; // RGBA8, SDL_free() them
    int width;
    int height;
} Pixels;

// A material's albedo texture ; 0 if there's none that can be read.
static int albedo_pixels(const MaterialAsset* material, Pixels* out)
{
    if (!material->albedo_texture[0])
    {
        return 0;
    }

    out->width = out->height = 64;
    out->pixels = asset_builtin_pixels(material->albedo_texture, 64);

    if (!out->pixels)
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(material->albedo_texture, absolute, sizeof(absolute));
        out->pixels = image_load(absolute, &out->width, &out->height);
    }

    return out->pixels != NULL;
}

// A material's preview : a sphere, lit on the CPU by a lamp and a simple sky. Nothing like the renderer, but
// enough to tell materials apart by their color, texture, roughness and metalness.
static Texture* material_thumbnail(const MaterialAsset* material)
{
    const int size = THUMBNAIL_SIZE;
    const Vec3 lamp = vec3_normalize(vec3(-0.45f, 0.65f, 0.6f));
    const Vec3 half_vector = vec3_normalize(vec3_add(lamp, vec3(0.0f, 0.0f, 1.0f)));
    const float roughness = SDL_clamp(material->roughness, 0.05f, 1.0f);
    const float shininess = 2.0f / (roughness * roughness * roughness * roughness);
    Pixels albedo;
    int textured = albedo_pixels(material, &albedo);
    uint8_t* pixels = SDL_calloc((size_t)size * (size_t)size, 4);

    for (int y = 0; y < size; y++)
    {
        for (int x = 0; x < size; x++)
        {
            float nx = ((float)x + 0.5f) / (float)size * 2.0f - 1.0f;
            float ny = 1.0f - ((float)y + 0.5f) / (float)size * 2.0f;
            float radius = SDL_sqrtf(nx * nx + ny * ny);
            float coverage = SDL_clamp((1.0f - radius) * (float)size * 0.5f, 0.0f, 1.0f);

            if (coverage <= 0.0f)
            {
                continue;
            }

            float nz = SDL_sqrtf(SDL_max(0.0f, 1.0f - radius * radius));
            float color[3] = { material->base_color[0], material->base_color[1], material->base_color[2] };

            if (textured)
            {
                // Twice around : a tile stays about as wide as it's tall.
                float u = (0.5f + SDL_atan2f(nx, nz) / (2.0f * SDL_PI_F)) * 2.0f * material->uv_scale[0] + material->uv_offset[0];
                float v = (0.5f - SDL_asinf(SDL_clamp(ny, -1.0f, 1.0f)) / SDL_PI_F) * material->uv_scale[1] + material->uv_offset[1];
                int tx = SDL_clamp((int)((u - SDL_floorf(u)) * (float)albedo.width), 0, albedo.width - 1);
                int ty = SDL_clamp((int)((v - SDL_floorf(v)) * (float)albedo.height), 0, albedo.height - 1);
                const uint8_t* texel = &albedo.pixels[((size_t)ty * (size_t)albedo.width + (size_t)tx) * 4];

                for (int c = 0; c < 3; c++)
                {
                    color[c] *= SDL_powf((float)texel[c] / 255.0f, 2.2f);
                }
            }

            float diffuse = SDL_max(0.0f, nx * lamp.x + ny * lamp.y + nz * lamp.z) + 0.25f + 0.15f * ny;
            float highlight = SDL_powf(SDL_max(0.0f, nx * half_vector.x + ny * half_vector.y + nz * half_vector.z), shininess) *
                SDL_min((shininess + 8.0f) / 25.0f, 20.0f);

            // The sky seen in the reflection : its horizon is as sharp as the surface is smooth.
            float up = 2.0f * nz * ny;
            float sky = 0.15f + 0.85f * SDL_clamp(0.5f + up / (2.0f * (roughness + 0.05f)), 0.0f, 1.0f);
            float fresnel = SDL_powf(1.0f - nz, 5.0f) * (1.0f - roughness);

            uint8_t* out = &pixels[((size_t)y * (size_t)size + (size_t)x) * 4];

            for (int c = 0; c < 3; c++)
            {
                float f0 = 0.04f + (color[c] - 0.04f) * material->metallic;
                float reflected = f0 + (1.0f - f0) * fresnel;
                float light = color[c] * (1.0f - material->metallic) * diffuse + reflected * (sky + highlight) + material->emissive[c];
                out[c] = (uint8_t)(SDL_powf(SDL_clamp(light, 0.0f, 1.0f), 1.0f / 2.2f) * 255.0f);
            }

            out[3] = (uint8_t)(coverage * 255.0f);
        }
    }

    Texture* texture = create_texture_from_pixels(pixels, size, size);
    SDL_free(pixels);

    if (textured)
    {
        SDL_free(albedo.pixels);
    }

    return texture;
}

// Averages the pixels each one of the smaller image covers.
static Texture* image_thumbnail(const char* absolute)
{
    int width = 0;
    int height = 0;
    uint8_t* pixels = image_load(absolute, &width, &height);

    if (!pixels)
    {
        return NULL;
    }

    float scale = (float)THUMBNAIL_SIZE / (float)SDL_max(width, height);

    if (scale < 1.0f)
    {
        int small_width = SDL_max(1, (int)((float)width * scale));
        int small_height = SDL_max(1, (int)((float)height * scale));
        uint8_t* small = SDL_malloc((size_t)small_width * (size_t)small_height * 4);

        for (int y = 0; y < small_height; y++)
        {
            int y0 = y * height / small_height;
            int y1 = SDL_max(y0 + 1, (y + 1) * height / small_height);

            for (int x = 0; x < small_width; x++)
            {
                int x0 = x * width / small_width;
                int x1 = SDL_max(x0 + 1, (x + 1) * width / small_width);
                uint32_t sum[4] = { 0, 0, 0, 0 };

                for (int sy = y0; sy < y1; sy++)
                {
                    for (int sx = x0; sx < x1; sx++)
                    {
                        const uint8_t* p = &pixels[((size_t)sy * (size_t)width + (size_t)sx) * 4];

                        for (int c = 0; c < 4; c++)
                        {
                            sum[c] += p[c];
                        }
                    }
                }

                for (int c = 0; c < 4; c++)
                {
                    small[((size_t)y * (size_t)small_width + (size_t)x) * 4 + (size_t)c] = (uint8_t)(sum[c] / (uint32_t)((x1 - x0) * (y1 - y0)));
                }
            }
        }

        SDL_free(pixels);
        pixels = small;
        width = small_width;
        height = small_height;
    }

    Texture* texture = create_texture_from_pixels(pixels, width, height);
    SDL_free(pixels);

    return texture;
}

Texture* asset_create_thumbnail(const char* path, const char* absolute)
{
    uint8_t* builtin = asset_builtin_pixels(path, 64);

    if (builtin)
    {
        Texture* texture = create_texture_from_pixels(builtin, 64, 64);
        SDL_free(builtin);
        return texture;
    }

    switch (asset_type_for_file(path))
    {
    case ASSET_MATERIAL:
    {
        const MaterialAsset* material = asset_get_material(path);
        return material ? material_thumbnail(material) : NULL;
    }

    case ASSET_SKYBOX:
        return hdr_thumbnail(absolute);

    default:
        return image_thumbnail(absolute);
    }
}
