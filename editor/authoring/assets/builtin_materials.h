#ifndef _BUILTIN_MATERIALS_H_
#define _BUILTIN_MATERIALS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The level editor's "dev" materials, Hammer-style : grids in flat colors whose textures the engine
// generates (a 1 m tile, lines every 25 cm), and tool materials, drawn in the editor only.
// Known as ASSET_BUILTIN_MATERIALS + name, e.g. "builtin/materials/dev_grey", wherever a texture's path is.

#define ASSET_BUILTIN_MATERIALS "builtin/materials/"
#define ASSET_DEFAULT_MATERIAL ASSET_BUILTIN_MATERIALS "dev_grey"

typedef struct
{
    const char* path;
    const char* label;
    float color[3];          // sRGB : what the texture averages to
    int tool;                // not drawn in the game (still collides), like Hammer's nodraw and clip
} BuiltinMaterial;

int asset_builtin_material_count(void);
const BuiltinMaterial* asset_builtin_material(int index);
const BuiltinMaterial* asset_find_builtin_material(const char* path); // NULL if it isn't one
int asset_is_tool_material(const char* path);

#define ASSET_BUILTIN_TEXTURE_SIZE 256
uint8_t* asset_builtin_pixels(const char* path, int size); // its texture, size x size, sRGB RGBA8 ; SDL_free() it. NULL if it isn't one

#ifdef __cplusplus
}
#endif

#endif // _BUILTIN_MATERIALS_H_
