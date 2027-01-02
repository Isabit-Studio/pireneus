#ifndef _SCENE_RENDER_H_
#define _SCENE_RENDER_H_

#include "project/project_settings.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene.h"
#include "scene/scene_view.h"

#ifdef __cplusplus
extern "C" {
#endif

// Draws a scene : its sky and sun, meshes and models, lights, sprites and tilemaps, with its baked lighting
// (scene/scene_lighting.h). The same in a standalone game and in the editor.
//
// What each object is made of (its parts' materials, textures, lightmaps) is looked up once, into a flat list of what
// to draw. A game keeps that list : each frame, it only computes the matrices of what moves, and looks up again what
// scene_render_touch() tells it about. The editor, where anything can change at any time, asks for a new one every frame
// (SCENE_RENDER_LIVE).
//
// Only what the camera may see, or what may shade it, goes to the renderer : the rest of a large world doesn't.
//
//     scene_render_touch(...);   // what came, left, or changed, other than by what moves
//     scene_render_prepare(...); // before begin_frame() : it may load assets, and draws the pixel-perfect image
//     begin_frame();
//     scene_render_draw(width, height);
//     end_frame();

typedef enum
{
    SCENE_RENDER_LIVE = 1,    // the scene may have changed since the last frame, other than by what moves in it
    SCENE_RENDER_EDITING = 2  // as edited : without what the editor hides, with the tool materials' faces
} SceneRenderFlags;

void scene_render_prepare(const Scene* scene, const ProjectSettings* settings, const SceneView* view, unsigned flags);

// These objects are looked up again by the next prepare(), whether they're still there or not : of the scene it's given.
void scene_render_touch(const int* objects, int count);

// The whole image, in the window.
void scene_render_draw(int width, int height);

// The 3D scene alone, seen from another camera, for render3d_hdr_image() : a reflection probe's capture, with no
// reflection probes, and none of the quality settings that would need several frames. 0 : there's nothing to draw it with.
int scene_render_capture(const Render3DCamera* camera, int size);

// Gives render3d.h an object of the prepared scene, alone, as it is up close and where its own space is the world : to bake
// what stands for it (scene/scene_impostor.h). After render3d_begin() ; 0 : there's nothing to see.
int scene_render_add_object(int object);

// What lights the scene, as last prepared. `out_direction` : toward the sun.
const Environment* scene_render_environment(void); // NULL : none could be loaded
void scene_render_sun(float out_direction[3], float out_color[3]);

// The tilemaps' layers not to draw, a bit each, for one object ; none by default (object = -1). The editor's.
void scene_render_hide_layers(int object, uint32_t layers);

// Another scene : forgets everything about the previous one.
void scene_render_clear(void);
void scene_render_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_RENDER_H_
