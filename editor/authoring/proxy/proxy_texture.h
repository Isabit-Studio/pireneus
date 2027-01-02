#ifndef _PROXY_TEXTURE_H_
#define _PROXY_TEXTURE_H_

#include <stddef.h>
#include <stdint.h>

#include "render/pbr_texture.h"

#ifdef __cplusplus
extern "C" {
#endif

// A material's texture read on the CPU, to be baked into another (proxy/proxy_bake.h) : its levels in RGBA8, whatever
// the file had.
typedef struct ProxyTexture ProxyTexture;

// `max_size` : levels wider or higher than this are left out (a surface seen from afar never needs them, and they're
// most of a texture's memory) ; 0 : all are kept.
ProxyTexture* proxy_texture_create(const PbrImage* image, int max_size); // NULL on failure. The image isn't kept
ProxyTexture* proxy_texture_from_pixels(const uint8_t* rgba, int width, int height, int srgb);
void proxy_texture_free(ProxyTexture* texture);

const PbrTextureInfo* proxy_texture_info(const ProxyTexture* texture);
void proxy_texture_size(const ProxyTexture* texture, int* out_width, int* out_height); // the whole texture's, left out levels or not

// Its color there, over `footprint` of the image's height and width (in UV units) : colors decoded to linear, 0 to 1.
// It repeats past its borders.
void proxy_texture_sample(const ProxyTexture* texture, float u, float v, float footprint_u, float footprint_v, float out[4]);

// Colors between linear and sRGB, 0 to 1.
float proxy_srgb_to_linear(float value);
float proxy_linear_to_srgb(float value);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_TEXTURE_H_
