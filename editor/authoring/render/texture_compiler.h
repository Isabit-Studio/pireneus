#ifndef _TEXTURE_COMPILER_H_
#define _TEXTURE_COMPILER_H_

#include "render/pbr_texture.h"

// Textures as a pack holds them (assets/pak.h's PakTexture) : SDL_free() the results. Thread-safe.

// With its mips, block-compressed if `compress` : BC5 for a normal map (its blue is rebuilt by the shaders), BC3 for what
// has an alpha, BC1 otherwise. An image whose size isn't a multiple of 4 stays as it is, as does one that's already compressed.
void* texture_compile(const PbrImage* image, int is_normal_map, int compress, size_t* out_size);

void* texture_compile_sprite(const uint8_t* rgba, int width, int height, size_t* out_size); // never compressed : pixels stay exact

#endif // _TEXTURE_COMPILER_H_
