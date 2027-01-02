#ifndef _TERRAIN_BAKE_H_
#define _TERRAIN_BAKE_H_

#include "bake/bake.h"
#include "math/math3d.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// What baking a scene with terrains takes : the baker (bake/bake.h) only knows of triangles, so that each chunk is a
// mesh of its own for it, and what comes out is made ready for the levels of detail, that weren't baked.
//
// It only relies on what the baker promises : its meshes, and its pages and UVs. Whatever traces the rays will do.
//
//     TerrainBake* bake = terrain_bake_create();
//     count += terrain_bake_add(bake, terrain, object->name, &matrix, colors, &meshes[count]); ... for each one
//     job = bake_start(meshes, count, ...);
//     terrain_bake_started(bake);
//     ...
//     result = bake_finish(job);
//     terrain_bake_finish(bake, result); // before it's saved or used ; it frees `bake`

typedef struct TerrainBake TerrainBake;

TerrainBake* terrain_bake_create(void);

// A terrain's chunks, into `out_meshes` (room for terrain_chunk_count() of them), that point into `bake`. Returns how
// many. `layer_colors` : terrain_vertex_albedo()'s.
int terrain_bake_add(TerrainBake* bake, const Terrain* terrain, const char* object_name, const Mat4* matrix, const float (*layer_colors)[3],
    BakeMesh* out_meshes);

void terrain_bake_started(TerrainBake* bake); // the baker has its own copies : the largest part is freed
void terrain_bake_finish(TerrainBake* bake, BakeResult* result); // NULL as the result : only frees it

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_BAKE_H_
