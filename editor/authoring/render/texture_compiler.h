#ifndef _TEXTURE_COMPILER_H_
#define _TEXTURE_COMPILER_H_

#include "assets/pak.h"
#include "render/pbr_texture.h"

// Textures as a pack holds them (assets/pak.h's PakTexture) : SDL_free() the results. Thread-safe.

// With its mips, block-compressed if `compress` : BC5 for a normal map (its blue is rebuilt by the shaders), BC3 for what
// has an alpha, BC1 otherwise. An image whose size isn't a multiple of 4 stays as it is, as does one that's already compressed.
void* texture_compile(const PbrImage* image, int is_normal_map, int compress, size_t* out_size);

// What of it is read when it's needed (streaming/asset_streaming.h) : takes the finer levels away from `texture`, for the
// rest to be small, and returns how many there were. `out_levels`, `out_sizes` : room for MAX_MIPS ; each SDL_malloc()ed.
#define TEXTURE_BASE_SIZE (64 * 1024) // bytes : the least that a texture takes in video memory
int texture_split(PakTexture* texture, size_t* size, void** out_levels, size_t* out_sizes);

void* texture_compile_sprite(const uint8_t* rgba, int width, int height, size_t* out_size); // never compressed : pixels stay exact

#endif // _TEXTURE_COMPILER_H_
