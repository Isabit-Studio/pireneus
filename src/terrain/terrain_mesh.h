#ifndef _TERRAIN_MESH_H_
#define _TERRAIN_MESH_H_

#include <stdint.h>

#include "renderer/renderer.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// The triangles of a terrain's chunk (surface nets : a vertex per cell the ground goes through), in the terrain's local
// space. No GPU needed, and any thread can make them : the renderer, the collisions, the lightmapper and whatever bakes
// terrains all start from here.
//
// The same samples always give the same vertices, in the same order : TerrainMesh::hash tells whether two meshes are
// the same one.
//
// Neighbors share their borders : two chunks at the same level of detail meet exactly. At different ones, the skirts
// (strips going into the ground along the borders) hide the cracks.

#define TERRAIN_LODS 4              // cells of 1, 2, 4, then 8 voxels

// A level of detail : runs of the mesh's vertices and indices. The skirts' come right after the surface's.
typedef struct
{
    int first_vertex;
    int vertex_count;       // of the surface ; indices are from the mesh's first vertex
    int first_index;
    int index_count;        // of the surface
    int skirt_index_count;
} TerrainLod;

// Where a vertex without a lightmap UV of its own takes it from : a place in a triangle of the baked level.
typedef struct
{
    uint32_t vertices[3];   // among the first level's
    float weights[3];
} TerrainLightmapSource;

typedef struct
{
    // Vertex colors : how much of each layer there is (terrain_surface_weights()). No tangents, and no UVs : textures are
    // projected along the three axes (terrain_evaluate() in render3d_common.slang). `u` is how deep a skirt's vertex is.
    MeshVertex* vertices;
    int vertex_count;
    uint32_t* indices;
    int index_count;
    TerrainLod lods[TERRAIN_LODS];
    float bounds[6];        // of all the levels

    // The first level's surface, cut into charts that are nearly flat, for a lightmap : vertices between two charts are
    // there twice. vertex_charts : the chart of each of lods[0]'s vertices.
    int* vertex_charts;
    int chart_count;

    // For the vertices that follow those : all the other levels, and the skirts. They reuse the same lightmap.
    TerrainLightmapSource* lightmap_sources;

    uint32_t hash;          // of the first level's surface
} TerrainMesh;

typedef enum
{
    TERRAIN_MESH_DRAW,      // all the levels, and the skirts : what's drawn without a lightmap. No charts : far faster to make
    TERRAIN_MESH_LIGHTMAPPED, // the same with its charts, and where the other levels take their lightmap
    TERRAIN_MESH_BAKE,      // the first level alone, with its charts : the same vertices as above, without skirts
    TERRAIN_MESH_COLLISION  // the first level alone, without charts, skirts, normals nor colors
} TerrainMeshUse;

// 0 if there's nothing in the chunk (the mesh is then all zeros), or no memory left.
int terrain_mesh_build(const Terrain* terrain, int chunk, TerrainMeshUse use, TerrainMesh* out_mesh);
void terrain_mesh_free(TerrainMesh* mesh);

// Whether the ground goes through a chunk, without making its mesh. 1 when it may.
int terrain_chunk_has_surface(const Terrain* terrain, int chunk);

// What baked data calls a chunk. The first one only depends on where it is ; the second also on its mesh, so that
// what was baked for a chunk no longer applies once it's sculpted, and does again once that's undone.
uint32_t terrain_chunk_key(const char* object_name, int chunk);
uint32_t terrain_chunk_bake_key(const char* object_name, int chunk, uint32_t mesh_hash);

// What a vertex looks like without its textures : its layers' colors. `layer_colors` : usually the materials' average
// ones ; NULL : the terrain's own.
void terrain_vertex_albedo(const Terrain* terrain, const MeshVertex* vertex, const float (*layer_colors)[3], float out_albedo[3]);

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_MESH_H_
