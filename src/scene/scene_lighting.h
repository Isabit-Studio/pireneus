#ifndef _SCENE_LIGHTING_H_
#define _SCENE_LIGHTING_H_

#include "bake/bake_data.h"
#include "project/project_settings.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene.h"
#include "streaming/mesh_detail.h"
#include "terrain/terrain_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene's baked lighting, in use : lightmaps, the sun's static shadows, the probe volume, occlusion culling,
// reflection probes. A game gets it ready from its pack, the editor from what it bakes.
//
// It's baked in floats, around the world's origin, for the scene's own objects : those of the scenes placed in it
// (SceneObject::instance) are lit by the probes, or the environment.

typedef struct
{
    BakeResult* bake;
    Texture** pages;          // bake_page_count() of them, RGBA16F
    GpuBuffer* probes;        // the probe volume's data ; NULL : none
    Environment* reflections; // one per baked reflection probe
} SceneLighting;

// Takes it all, in place of what was there ; NULL : nothing baked. Waits for the GPU if something's released.
void scene_lighting_set(const SceneLighting* lighting);
const SceneLighting* scene_lighting(void); // NULL : none

// Per frame, before anything asks for the rest. `sun_direction` : where the sun is now, its baked shadows are only
// right while it stays where it was.
void scene_lighting_update(const ProjectSettings* settings, const float sun_direction[3]);
int scene_lighting_active(void); // there's one, and the project uses it

// The probe volume and the reflection probes, given to the renderer : after render3d_begin(). `eye` : from `origin`.
void scene_lighting_begin(WorldPos origin, Vec3 eye, int with_reflections);

// Whether an object is of those baked : a mesh or a model that doesn't move.
int scene_lighting_bakeable(const SceneObject* object);

// How to draw a part of an object (a model's submesh, 0 for a level mesh). Returns what tells
// scene_lighting_visible() about it, -1 : always visible.
int scene_lighting_options(const SceneObject* object, int vertex_count, int part, const MeshDetail* detail, int alpha_tested,
    Render3DDrawOptions* out_options);
int scene_lighting_visible(int id); // from the last begin()'s eye

// The same for a mesh baked under a key of its own : a terrain's chunk (terrain/terrain_mesh.h). Its first `vertex_count`
// vertices are those that were baked ; the `source_count` ones after them take their lightmap from those.
int scene_lighting_has_mesh(const SceneObject* object, uint32_t key); // whether it's in the bake in use
int scene_lighting_mesh_options(const SceneObject* object, uint32_t key, int vertex_count, const TerrainLightmapSource* sources,
    int source_count, Render3DDrawOptions* out_options);

// The same for the plants of a terrain (BakeCrowd) : a type's, whose light is in the bake.
typedef struct
{
    const BakeCrowdLightmaps* baked;
    GpuBuffer** uvs;          // per piece of its mesh ; NULL : it has no lightmaps
    GpuBuffer** rects;
} SceneCrowdLightmap;

// NULL : its model isn't the one that was baked. `crowd` : of the bake in use (BakeCrowdGroup::crowd).
const SceneCrowdLightmap* scene_lighting_crowd(int crowd, int vertex_count, const MeshDetail* detail);
uint32_t scene_lighting_revision(void); // another one for each bake that's put in use, and for none

int scene_lighting_shadows_baked(void); // whether the sun's shadows on static objects, and theirs, all are (Render3DDrawOptions::static_shadows)
int scene_lighting_light_baked_out(const SceneObject* object); // a light that's all in the bake

#ifdef __cplusplus
}
#endif

#endif // _SCENE_LIGHTING_H_
