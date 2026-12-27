#ifndef _ENVIRONMENT_BUILD_H_
#define _ENVIRONMENT_BUILD_H_

#include "renderer/render3d/environment.h"

#ifdef __cplusplus
extern "C" {
#endif

// Makes environments (renderer/render3d/environment.h) : from an HDR panorama, from pixels, or a computed sky. It
// takes a while (seconds, on every core) : games get theirs already made (compile/game_compiler.h).

// On the CPU alone. environment_data_free() releases the result.
//
// - An equirectangular panorama (.exr, .hdr, or an 8-bit image) ; `path` is absolute. If an HDR panorama
//   contains a sun, it's taken out of the image and becomes the directional light, whose shadows it casts.
// - One already in memory : RGB floats, top row first (a reflection probe's capture).
// - A physically based sky (Rayleigh and Mie single scattering) for a sun in this direction.
int environment_build_file(const char* path, EnvironmentData* out_data); // 0 on failure
int environment_build_pixels(const float* rgb, int width, int height, EnvironmentData* out_data);
void environment_build_procedural(const float sun_direction[3], EnvironmentData* out_data);
void environment_data_free(EnvironmentData* data);

// The same, to the GPU. 0 on failure.
int environment_load(const char* path, Environment* out_environment);
int environment_create_from_pixels(const float* rgb, int width, int height, Environment* out_environment);
int environment_create_procedural(const float sun_direction[3], Environment* out_environment);

#ifdef __cplusplus
}
#endif

#endif // _ENVIRONMENT_BUILD_H_
