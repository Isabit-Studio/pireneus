#ifndef _ENVIRONMENT_H_
#define _ENVIRONMENT_H_

#include <stdint.h>

#include "renderer/renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

// What lights a 3D scene from afar : a sky, or what a reflection probe captured. Its images are computed ahead, on
// the CPU, identically for every backend : by the editor and the tools (editor/authoring/render/environment_build.h).

#define ENVIRONMENT_MAX_MIPS 8

typedef struct
{
    Texture* panorama;      // RGBA16F equirectangular image, the background
    Texture* prefiltered;   // RGBA16F, one mip per roughness : GGX-convolved reflections
    int prefiltered_mips;
    float sh[9][3];         // irradiance / PI, as spherical harmonics : diffuse light
    float average_luminance;
    int has_sun;            // a sun was found in the panorama, or computed
    float sun_direction[3]; // toward the sun
    float sun_color[3];     // its irradiance at normal incidence
    int show_sun_disk;      // the panorama doesn't contain the sun's disk : the renderer draws it
} Environment;

// The same, before it's on the GPU : images are RGBA16F, tightly packed.
typedef struct
{
    int width, height;
    const uint16_t* panorama;
    int prefiltered_width, prefiltered_height; // of the first mip
    int prefiltered_mips;
    const uint16_t* prefiltered[ENVIRONMENT_MAX_MIPS];
    float sh[9][3];
    float average_luminance;
    int has_sun;
    float sun_direction[3];
    float sun_color[3];
    int show_sun_disk;
} EnvironmentData;

int environment_create(const EnvironmentData* data, Environment* out_environment); // 0 on failure
void environment_destroy(Environment* environment); // the GPU must be done with it

#ifdef __cplusplus
}
#endif

#endif // _ENVIRONMENT_H_
