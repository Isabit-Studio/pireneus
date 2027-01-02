#ifndef _PAK_H_
#define _PAK_H_

#include <stddef.h>
#include <stdint.h>

#include "assets/assets.h"
#include "project/project_settings.h"
#include "scene/scene.h"
#include "scene/scene_streaming.h"

#ifdef __cplusplus
extern "C" {
#endif

// A standalone game's pack : one file with its settings, scenes, assets and shaders, compiled by the editor's tools
// (editor/build-tool) into what the engine and the GPU use directly. Nothing is parsed, converted or searched for at
// runtime : textures are block-compressed with their mips, models are vertex and index buffers with their materials
// ready, collision geometry is Box3D's own, the lighting and the skies are precomputed.
//
// Loading a scene reads what it needs that isn't there yet, in large sequential reads (its assets follow each other in
// the file), decompresses it on every core, and hands it to the GPU ; what only the previous scene used is released.
//
// A partitioned scene (world/world_partition.h) is loaded that way for what's always there only. Its cells come and go
// while it's played, with what they need : a thread of its own reads and decompresses it, and the GPU gets it a couple of
// milliseconds at a time. What several cells use is only there once, for as long as one of them is.
//
// Of textures and models, only the coarse levels are loaded that way. The finer ones are entries of their own, read when
// what shows them is seen from close enough (streaming/asset_streaming.h).
//
//     game = pak_open(path);         // before create_renderer() : it also provides the shaders
//     ...
//     pak_load_scene(game->startup_scene, &scene);
//     scene_runtime_start(&scene, game->startup_scene, &game->settings, pak_scene_world());

#define PAK_FILE_NAME "game.pak"

// Where the project's scripts are (script/pireneus_script.h).
typedef enum
{
    PAK_NO_SCRIPTS,
    PAK_SCRIPTS_IN_LIBRARY,  // SCRIPT_LIBRARY_FILE_NAME, next to the executable
    PAK_SCRIPTS_IN_PROGRAM   // linked into it
} PakScripts;

typedef struct
{
    char name[64];
    char startup_scene[SCENE_PATH_SIZE];
    ProjectSettings settings;
    int scripts;             // PakScripts
} PakGame;

const PakGame* pak_open(const char* path); // NULL on failure : no such file, or another version of the engine's. Becomes the assets' source
void pak_close(void);                      // the GPU must be idle, and the scene's rendering cleared

// For a server, without a renderer : images, sounds and lighting aren't loaded, and models only for what they collide as.
// Before any scene is.
void pak_set_headless(int headless);

int pak_has_scene(const char* path);
// 0 : the game has no such scene. Waits for the GPU. No scene may be playing (scene_runtime_stop()).
int pak_load_scene(const char* path, Scene* out_scene);
const SceneWorld* pak_scene_world(void); // the rest of that scene. NULL : all of it is there

// --- The file ---------------------------------------------------------------------------------------------
// A header, the entries' data, then the table of contents : sorted by key, so that an asset is found by a binary search
// on the hash of its path. It's only for the engine that made it (pak_layout()) : structs are stored as they are in
// memory, on a 64-bit little-endian machine, with offsets from the entry's start in place of their pointers.

#define PAK_MAGIC "PIRENPAK"
#define PAK_ALIGNMENT 16

typedef enum
{
    PAK_GAME,               // a PakGame
    PAK_SHADER,             // a compiled shader, by file name
    PAK_SCENE,              // a PakScene
    PAK_TEXTURE,            // a PakTexture : data (normals...)
    PAK_TEXTURE_SRGB,       // the same : colors
    PAK_SPRITE,             // the same, without mips
    PAK_ENVIRONMENT,        // an EnvironmentData, and its images
    PAK_MATERIAL,           // a MaterialAsset
    PAK_PHYSICS_MATERIAL,   // a PhysicsMaterial
    PAK_TILEMAP,            // a TiledMap, and its layers' tiles
    PAK_TERRAIN,            // terrain_serialize()'s : its meshes and collisions are made from it
    PAK_IMPOSTOR,           // an ImpostorHeader, and its textures
    PAK_AUDIO,              // PakEntry::info : a PakAudioFormat, and for samples their rate and channels
    PAK_MODEL,              // a PakModel
    PAK_LEVEL_MESH,         // a PakLevelMesh, by "<scene>#<handle>"
    PAK_COLLISION_MESH,     // a b3MeshData, by its model's or its level mesh's name
    PAK_COLLISION_HULL,     // a b3HullData
    PAK_LIGHTING,           // a BakeCompiledHeader, by scene
    PAK_LIGHTMAP,           // a PakTexture, by "<scene>#<page>"
    PAK_PROBES,             // the probe volume's data, by scene
    PAK_WORLD,              // a PakWorld, by scene : the partitioned ones'
    PAK_CELL,               // the SceneObjects of one of its cells, by "<scene>@<index>"
    PAK_HLOD,               // an HlodHeader, by scene (scene/scene_hlod.h)
    PAK_HLOD_PROXY,         // an HlodMesh, by "<scene>%<node>"
    PAK_STREAMED            // a level of a texture or of a model's mesh, by pak_level_key()
} PakKind;

typedef enum
{
    PAK_AUDIO_FILE,         // a sound file, decoded while playing : music
    PAK_AUDIO_PCM16         // interleaved samples : short sounds
} PakAudioFormat;

typedef struct
{
    char magic[8];
    uint32_t layout;        // pak_layout()
    uint32_t entry_count;
    uint64_t toc_offset;    // of the PakEntry array
    uint64_t links_offset;  // of what entries need to be used : other entries, as uint32_t indices
    uint64_t link_count;
} PakHeader;

typedef struct
{
    uint64_t key;           // pak_key()
    uint64_t offset;
    uint64_t packed_size;   // LZ4 ; the same as `size` : stored as it is
    uint64_t size;
    uint32_t kind;          // PakKind
    uint32_t info[3];
    uint32_t first_link;    // a model's textures, a scene's models...
    uint32_t link_count;
} PakEntry;

typedef struct
{
    int32_t width;
    int32_t height;
    int32_t format;         // GpuFormat
    int32_t mip_count;
    int32_t first_mip;      // the finer ones are PAK_STREAMED entries
    int32_t reserved[3];
    // The levels from there follow, one after the other (gpu_format_level_size()).
} PakTexture;

#define PAK_MATERIAL_TEXTURES 5 // base color, emissive, normal, metallic-roughness, occlusion

// A piece of a model. Each of its finer levels is a PAK_STREAMED entry : the vertices it adds, then its indices.
typedef struct
{
    int32_t base;           // the finest of the levels that are in the model's entry
    int32_t vertex_counts[MESH_DETAIL_MAX_LEVELS]; // with each level, and the coarser ones
    int32_t index_counts[MESH_DETAIL_MAX_LEVELS];
    uint64_t vertices;      // offsets
    uint64_t indices;
} PakPiece;

typedef struct
{
    ModelAsset asset;       // without its mesh, textures, skins buffer and detail
    MeshDetail detail;      // without its pieces' meshes
    AnimRig rig;            // node_count = 0 : none
    uint32_t kept_size;     // what's still needed once it's on the GPU : the geometry comes last (first, a rig's)
    uint64_t pieces;        // offsets ; of the PakPieces
    uint64_t vertices;      // a rig's
    uint64_t skins;
    uint64_t texture_keys;  // PAK_MATERIAL_TEXTURES per material ; 0 : none
} PakModel;

typedef struct
{
    LevelMesh level;
    MeshDetail detail;
    int32_t index_count;
    uint32_t kept_size;
    uint64_t vertices;
    uint64_t indices;
} PakLevelMesh;

// Followed by what a Scene has after its objects (from Scene::count). Its links : what all of its objects need.
typedef struct
{
    int32_t object_count;
    int32_t level_mesh_count;
    int32_t has_lighting;
    int32_t has_hlod;
    uint64_t objects;       // offset
} PakScene;

typedef struct
{
    ScenePartition settings;
    int32_t cell_count;
    uint32_t object_count;  // WorldGrid::object_count
    uint64_t cells;         // offset of the WorldCells
} PakWorld;

uint64_t pak_key(PakKind kind, const char* name);
uint64_t pak_level_key(uint64_t key, int piece, int level); // of the entry `key` ; `piece` : of a model (streaming/mesh_detail.h), 0 for a texture
uint32_t pak_layout(void);

#ifdef __cplusplus
}
#endif

#endif // _PAK_H_
