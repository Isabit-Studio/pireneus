#ifndef _IMAGE_FILE_H_
#define _IMAGE_FILE_H_

#include <stdint.h>

#include "renderer/renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

// Image files (PNG, JPEG, TGA, BMP), as they are : for sprites, tilesets and the like. Material textures, with their
// mips and block compression, are render/pbr_texture.h's.

uint8_t* image_load(const char* path, int* out_width, int* out_height); // RGBA8, SDL_free() it ; NULL on failure. `path` is absolute

// `path` is relative to the executable. NULL on failure.
Texture* image_create_texture(const char* path, int* out_width, int* out_height);

#ifdef __cplusplus
}
#endif

#endif // _IMAGE_FILE_H_
