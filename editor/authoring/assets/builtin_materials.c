#include "assets/builtin_materials.h"

#include <SDL3/SDL.h>

typedef enum
{
    PATTERN_GRID,
    PATTERN_NODRAW,
    PATTERN_CLIP
} MaterialPattern;

typedef struct
{
    BuiltinMaterial info;
    int pattern;
} BuiltinMaterialDefinition;

static const BuiltinMaterialDefinition builtin_materials[] = {
    { { ASSET_BUILTIN_MATERIALS "dev_grey", "Dev Grey", { 0.56f, 0.56f, 0.56f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_light", "Dev Light", { 0.80f, 0.79f, 0.76f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_dark", "Dev Dark", { 0.27f, 0.28f, 0.30f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_orange", "Dev Orange", { 0.92f, 0.47f, 0.13f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_blue", "Dev Blue", { 0.22f, 0.44f, 0.84f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_green", "Dev Green", { 0.33f, 0.62f, 0.29f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_red", "Dev Red", { 0.76f, 0.20f, 0.17f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "dev_yellow", "Dev Yellow", { 0.90f, 0.78f, 0.22f }, 0 }, PATTERN_GRID },
    { { ASSET_BUILTIN_MATERIALS "tool_nodraw", "Nodraw", { 0.85f, 0.80f, 0.30f }, 1 }, PATTERN_NODRAW },
    { { ASSET_BUILTIN_MATERIALS "tool_clip", "Clip", { 0.62f, 0.32f, 0.78f }, 1 }, PATTERN_CLIP }
};

#define BUILTIN_MATERIAL_COUNT ((int)(sizeof(builtin_materials) / sizeof(builtin_materials[0])))

int asset_builtin_material_count(void)
{
    return BUILTIN_MATERIAL_COUNT;
}

const BuiltinMaterial* asset_builtin_material(int index)
{
    return index >= 0 && index < BUILTIN_MATERIAL_COUNT ? &builtin_materials[index].info : NULL;
}

static const BuiltinMaterialDefinition* find_builtin_definition(const char* path)
{
    if (SDL_strncmp(path, ASSET_BUILTIN_MATERIALS, SDL_strlen(ASSET_BUILTIN_MATERIALS)) != 0)
    {
        return NULL;
    }

    for (int i = 0; i < BUILTIN_MATERIAL_COUNT; i++)
    {
        if (SDL_strcmp(builtin_materials[i].info.path, path) == 0)
        {
            return &builtin_materials[i];
        }
    }

    return NULL;
}

const BuiltinMaterial* asset_find_builtin_material(const char* path)
{
    const BuiltinMaterialDefinition* definition = find_builtin_definition(path);
    return definition ? &definition->info : NULL;
}

int asset_is_tool_material(const char* path)
{
    const BuiltinMaterial* material = asset_find_builtin_material(path);
    return material && material->tool;
}

static uint8_t shade(float value, float factor)
{
    return (uint8_t)SDL_clamp((int)(value * factor * 255.0f + 0.5f), 0, 255);
}

// A dev texture : one meter, with lines every 25 cm and fainter ones every 6.25 cm, a darker border.
uint8_t* asset_builtin_pixels(const char* path, int size)
{
    const BuiltinMaterialDefinition* definition = find_builtin_definition(path);

    if (!definition)
    {
        return NULL;
    }

    uint8_t* pixels = SDL_malloc((size_t)size * (size_t)size * 4);
    const float* color = definition->info.color;

    for (int y = 0; y < size; y++)
    {
        for (int x = 0; x < size; x++)
        {
            float factor = 1.0f;
            int quarter = size / 4;
            int sixteenth = SDL_max(1, size / 16);
            int border = SDL_max(1, size / 64);

            if (x < border || y < border || x >= size - border || y >= size - border)
            {
                factor = 0.68f;
            }
            else if (x % quarter < border || y % quarter < border)
            {
                factor = 0.82f;
            }
            else if (x % sixteenth == 0 || y % sixteenth == 0)
            {
                factor = 0.93f;
            }

            if (definition->pattern == PATTERN_NODRAW)
            {
                // Two diagonals across the tile.
                int d1 = SDL_abs(x - y);
                int d2 = SDL_abs(x + y - (size - 1));

                if (d1 < border * 2 || d2 < border * 2)
                {
                    factor = 0.45f;
                }
            }
            else if (definition->pattern == PATTERN_CLIP)
            {
                if (((x + y) / (size / 8)) % 2 == 0)
                {
                    factor *= 0.78f;
                }
            }

            uint8_t* p = &pixels[((size_t)y * (size_t)size + (size_t)x) * 4];
            p[0] = shade(color[0], factor);
            p[1] = shade(color[1], factor);
            p[2] = shade(color[2], factor);
            p[3] = 255;
        }
    }

    return pixels;
}
