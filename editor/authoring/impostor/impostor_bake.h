#ifndef _IMPOSTOR_BAKE_H_
#define _IMPOSTOR_BAKE_H_

#include "impostor/impostor.h"

#ifdef __cplusplus
extern "C" {
#endif

// Makes impostors (impostor/impostor.h). The object is drawn from each view by the renderer's own shaders, with its
// materials and its lightmap as they are in the scene ; then what was seen is compressed on the CPU.
//
//     impostor_capture_start(&source);
//     each frame, between begin_frame() and end_frame() :
//         render3d_begin(&camera); scene_render_add_object(object); // or whatever else calls render3d_add()
//         done = impostor_capture_render();
//     and once it's done, out of a frame :
//         data = impostor_capture_finish(&size); // a whole .impostor file

typedef struct
{
    int frames;              // the grid has frames * frames views
    int frame_size;          // texels : a power of two
    int from_above;          // only the views from the horizon up : what stands on the ground is never seen from below it
} ImpostorSettings;

typedef struct
{
    ImpostorSettings settings;
    float center[3];         // of the sphere that holds the object, in its space ; radius = 0 : found from what's drawn
    float radius;
    uint64_t look;           // scene_impostor_look()
    uint64_t light;          // scene_impostor_light() ; 0 : its light isn't baked with it
} ImpostorSource;

void impostor_default_settings(ImpostorSettings* out_settings, int from_above);
size_t impostor_file_size(const ImpostorSettings* settings, int with_light, int with_emissive);

// --- On the GPU (impostor_capture.c) : one at a time --------------------------------------------------------

int impostor_capture_start(const ImpostorSource* source); // 0 on failure
int impostor_capture_render(void); // as many views as a frame has time for ; 1 : that was the last one
float impostor_capture_progress(void); // 0 to 1
void* impostor_capture_finish(size_t* out_size); // SDL_free() it ; NULL : nothing was seen, or it failed
void impostor_capture_cancel(void);
void impostor_capture_shutdown(void); // the GPU must be idle

// --- On the CPU (impostor_build.c) --------------------------------------------------------------------------

// What was captured : the whole grid, RGBA16F.
typedef struct
{
    const uint16_t* color;    // linear ; alpha : coverage
    const uint16_t* geometry; // the normal, to the right and to the top ; depth, 1 the closest to the view, -1 the farthest
    const uint16_t* surface;  // occlusion, roughness, metallic
    const uint16_t* emissive; // NULL : none
    const uint16_t* light;    // NULL : none
} ImpostorImages;

// `source` with its sphere, and `bounds` the object's box.
void* impostor_build(const ImpostorSource* source, const float bounds[6], const ImpostorImages* images, size_t* out_size);

#ifdef __cplusplus
}
#endif

#endif // _IMPOSTOR_BAKE_H_
