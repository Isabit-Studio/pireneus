#ifndef _MESH_DETAIL_H_
#define _MESH_DETAIL_H_

#include <stdint.h>

#include "renderer/renderer.h" // Mesh

#ifdef __cplusplus
extern "C" {
#endif

// What a mesh needs for only as much of it, and of its textures, to be there as is seen. Computed when a game is built
// (editor/authoring/detail), used by scene/scene_detail.h.

#define MESH_DETAIL_MAX_LEVELS 8

// A few hundred neighboring triangles at most, and how large their textures are on them.
typedef struct
{
    float bounds[6];      // their box, in the mesh's space : min, max. A wall's is as flat as the wall
    float density;        // texture coordinates per meter, where there are the least : where texels are the largest. 0 : none
} DetailCluster;

// The same surface with fewer triangles : other indices of the same vertices.
typedef struct
{
    int32_t first_index;
    int32_t index_count;
    float error;          // meters that it's away from the surface, at most
} DetailLevel;

// A submesh of a model, a part of a level mesh.
typedef struct
{
    int32_t piece;
    int32_t first_cluster;
    int32_t cluster_count;
    DetailLevel levels[MESH_DETAIL_MAX_LEVELS]; // the finest first : as many as its piece has. The last ones may be the same
} DetailPart;

// A model's parts are spread over several meshes, by where they are : what's far away in a large one doesn't have to be
// there in full because something else is near. Small ones have a single piece.
typedef struct
{
    int32_t first_vertex; // in the model's : what's per vertex besides the mesh starts there
    int32_t vertex_count;
    int32_t level_count;
    int32_t asset;        // asset_streaming.h's number ; -1 : all of it is there
    Mesh* mesh;
} DetailPiece;

typedef struct
{
    const DetailPart* parts;
    const DetailCluster* clusters;
    DetailPiece* pieces;
    int32_t part_count;
    int32_t cluster_count;
    int32_t piece_count;
} MeshDetail;

#ifdef __cplusplus
}
#endif

#endif // _MESH_DETAIL_H_
