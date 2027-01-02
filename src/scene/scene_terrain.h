#ifndef _SCENE_TERRAIN_H_
#define _SCENE_TERRAIN_H_

#include "math/math3d.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene.h"
#include "terrain/terrain_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

// The terrains of a scene (SceneObject::terrain), on the GPU : a mesh per chunk, with its levels of detail, made again
// when the chunk changes, whoever changed it.

// Makes the meshes that aren't there yet, or no longer right, on every core. Before begin_frame(), every frame.
void scene_terrain_update(const Terrain* terrain);

// Gives render3d.h the chunks, each at the level of detail that suits how far it is from `eye`. `index` : the object's.
// `fade` : Render3DDrawOptions::fade.
void scene_terrain_add(const SceneObject* object, int index, const Terrain* terrain, const Mat4* matrix, Vec3 eye, float fade);
// The same with everything at its finest, wherever it's seen from : to bake images of it (scene/scene_impostor.h).
void scene_terrain_add_whole(const SceneObject* object, int index, const Terrain* terrain, const Mat4* matrix);

// What tells how it looks, once updated, from how it would after any change : to its ground, or to its layers. 0 : it isn't
// there.
uint64_t scene_terrain_look(const Terrain* terrain);
int scene_terrain_lightmapped(const SceneObject* object, const Terrain* terrain); // whether some of it has a lightmap

// Once all of the frame's terrains were updated : forgets those that no longer are, once the GPU is done with them.
void scene_terrain_end_update(void);
void scene_terrain_clear(void); // the GPU must be idle

// How far the camera has to see : all of the scene's terrains. 0 without any.
float scene_terrain_view_distance(const Scene* scene, WorldPos eye);

// For what stands for chunks that are far away : returns 1 for those not to draw. NULL : none.
typedef int (*SceneTerrainFilter)(int object, int chunk);
void scene_terrain_set_filter(SceneTerrainFilter filter);

// What tells a chunk's mesh from the others (TerrainMesh::hash), as last updated. 0 : there's nothing to draw in it.
int scene_terrain_chunk_hash(const Terrain* terrain, int chunk, uint32_t* out_hash);

typedef struct
{
    int chunks;              // with something to draw
    int levels[TERRAIN_LODS]; // how many were drawn at each, by the last scene_terrain_add()
    int triangles;
} SceneTerrainStats;

void scene_terrain_get_stats(const Terrain* terrain, SceneTerrainStats* out_stats);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_TERRAIN_H_
