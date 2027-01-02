#ifndef _MESH_DETAIL_BUILD_H_
#define _MESH_DETAIL_BUILD_H_

#include "renderer/renderer.h" // MeshVertex only
#include "streaming/mesh_detail.h"

#ifdef __cplusplus
extern "C" {
#endif

// Cuts a model into what's streamed (streaming/mesh_detail.h) : its pieces, their levels of detail, and how dense its
// textures are over it. Uses every core (jobs/jobs.h).
//
// Its vertices change places. Each piece has its own, one piece after the other, and in a piece those of the coarsest
// level come first, then those that each finer one adds : a mesh that only has its coarse levels is the start of the whole
// one. Its indices are sorted the same way.

typedef struct
{
    int first_index;
    int index_count;
} DetailSource;

typedef struct
{
    int first_index;                            // in MeshDetailBuild::indices
    int index_count;
    int base;                                   // the finest of the levels that are always there ; 0 : all of it is
    int vertex_counts[MESH_DETAIL_MAX_LEVELS];  // with each level, and the coarser ones
    int index_counts[MESH_DETAIL_MAX_LEVELS];
} DetailLayout;

typedef struct
{
    MeshDetail detail;                          // its arrays are this one's ; nothing is on the GPU
    DetailLayout* layouts;                      // per piece
    int* sources;                               // per vertex : which of the original ones it is
    int vertex_count;                           // those of a border between two pieces are in both
    uint32_t* indices;                          // from their piece's first vertex
    int index_count;
} MeshDetailBuild;

typedef enum
{
    MESH_DETAIL_LEVELS = 1,                     // simplified levels
    MESH_DETAIL_PIECES = 2                      // what's large is cut, and not all there. Else its vertices stay in memory (a rig's)
} MeshDetailFlags;

// `parts` : the model's submeshes. `charts` : per vertex, its lightmap chart ; NULL if it has no lightmap : its vertices that
// only differ by that are merged. Without flags, vertices and indices stay as they are, and aren't given back. 0 : no memory.
int mesh_detail_build(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, const int* charts, const DetailSource* parts,
    int part_count, unsigned flags, MeshDetailBuild* out_build);
void mesh_detail_free(MeshDetailBuild* build);

#ifdef __cplusplus
}
#endif

#endif // _MESH_DETAIL_BUILD_H_
