#ifndef _HLOD_DATA_H_
#define _HLOD_DATA_H_

#include <stddef.h>
#include <stdint.h>

#include "renderer/renderer.h" // MeshVertex only : this module never calls the renderer
#include "scene/scene.h"
#include "world/world_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene's HLODs (hierarchical levels of detail) : its static objects, gathered by cells of a grid, and each cell baked
// into a proxy, a single mesh with a single set of textures, that replaces them all from afar. Cells twice as wide, made
// of the previous ones' proxies, replace these from twice as far, and so on : a whole city is a few draws on the horizon.
//
// The editor's tools build them (editor/authoring/hlod/hlod_build.h) ; scene/scene_hlod.h draws with them. This is what
// they agree on : the cells' tree, and a cell's mesh, as it's stored. No GPU, no file.

#define HLOD_MAX_LEVELS WORLD_MAX_LEVELS // a partitioned scene has the same cells

void hlod_default_settings(HlodSettings* out_settings);

// What an error of one meter, one meter away, is worth in pixels on that screen.
float hlod_pixels_per_radian(void);
// The error a level's proxies may have, in meters.
float hlod_level_error(const HlodSettings* settings, int level);

// What identifies an object to the HLODs : all that changes what it looks like, but for the contents of its assets. A
// proxy only replaces objects that are still as they were when it was baked. Its level mesh, if it has one : its vertices'
// count and its bounds (LevelMesh, EditMeshGeometry), since handles change from a session to the next.
uint64_t hlod_object_key(const SceneObject* object, int mesh_vertex_count, const float mesh_bounds[6]);
// A terrain's chunk : it changes once it's sculpted. `mesh_hash` : TerrainMesh::hash.
uint64_t hlod_chunk_key(uint64_t object_key, uint32_t mesh_hash);

// A part of an object that a cell gathers : a model's submesh, one of a level mesh's materials, a terrain's chunk.
typedef struct
{
    uint64_t object;         // hlod_object_key()
    int32_t part;
    int32_t reserved;
} HlodMember;

typedef enum
{
    HLOD_NODE_OPEN,          // no proxy, it was worth none : what it stands for is always drawn
    HLOD_NODE_EMPTY,         // nothing can be seen of it from where it would be
    HLOD_NODE_PROXY
} HlodNodeKind;

typedef struct
{
    int32_t x, y, z, level;  // its place in the grid
    int32_t parent;          // -1 : none
    int32_t first_child;     // the others follow it
    int32_t child_count;
    int32_t first_member;    // its own : those of its children are theirs
    int32_t member_count;
    int32_t triangle_count;  // the proxy's
    double corner[3];        // what the bounds and the proxy are relative to, in the world
    float bounds[6];         // all that it stands for : min xyz, max xyz
    float error;             // meters : how much the proxy differs from that, its texels' size included
    float surface_error;     // the same, for its surface alone
    int32_t reserved;
    int32_t kind;            // HlodNodeKind
    uint64_t content;        // changes with what it's made of : whether it has to be built again
    uint64_t offset;         // the proxy's (an HlodMesh), in the file
    uint64_t packed_size;    // LZ4
    uint64_t size;
} HlodNode;

typedef enum
{
    HLOD_BASE_COLOR,         // sRGB ; alpha : the cutouts'
    HLOD_NORMAL,
    HLOD_SURFACE,            // occlusion, roughness, metallic
    HLOD_EMISSIVE,           // sRGB ; optional
    HLOD_LIGHT,              // RGBA16F, half as large : the baked light ; optional
    HLOD_TEXTURE_COUNT
} HlodTextureSlot;

typedef struct
{
    int32_t width, height;
    int32_t format;          // GpuFormat
    int32_t mip_count;
    uint64_t offset;         // from the HlodMesh's start : its levels, one after the other ; 0 : there's none
} HlodTexture;

// A proxy, as it's stored : followed by what it refers to, by offsets from its start.
typedef struct
{
    int32_t vertex_count;
    int32_t index_count;
    int32_t opaque_index_count; // the first ones ; the rest is cut out, at an alpha of 0.5
    int32_t tile_count;
    float emissive_scale;
    int32_t reserved;
    uint64_t vertices;       // MeshVertex
    uint64_t indices;        // uint32
    uint64_t light_rects;    // per vertex, 4 uint16 (Render3DLightmap::rects) ; 0 : none
    uint64_t tiles;          // for the tools, which make coarser proxies out of this one
    HlodTexture textures[HLOD_TEXTURE_COUNT];
} HlodMesh;

// A scene's whole tree : the coarsest nodes first.
#define HLOD_MAGIC "PIRHLOD1"

typedef struct
{
    char magic[8];
    uint32_t layout;         // hlod_layout()
    int32_t node_count;
    int32_t member_count;
    int32_t root_count;      // the first nodes
    HlodSettings settings;
    // The nodes, then the members.
} HlodHeader;

uint32_t hlod_layout(void); // of the structs above : a file made with others isn't read

static inline const HlodNode* hlod_nodes(const HlodHeader* header) { return (const HlodNode*)(header + 1); }
static inline const HlodMember* hlod_members(const HlodHeader* header) { return (const HlodMember*)(hlod_nodes(header) + header->node_count); }
size_t hlod_header_size(const HlodHeader* header); // with what follows it
int hlod_header_valid(const HlodHeader* header, size_t size);

// How far a point is from what a node stands for, in meters ; 0 : inside of its box.
float hlod_node_distance(const HlodNode* node, const double point[3]);

#ifdef __cplusplus
}
#endif

#endif // _HLOD_DATA_H_
