#ifndef _ASSETS_H_
#define _ASSETS_H_

// What scenes are made of, by asset path ("Assets/Models/crate.fbx", "builtin/cube"), whoever provides it :
// - in a game, its pack (assets/pak.h) : everything was compiled for the GPU and the engine beforehand ;
// - in the editor, the asset database (editor/authoring/assets/asset_database.h), which imports the project's files.
//
// The engine's runtime only ever asks here, so it knows nothing of file formats. Everything is loaded on first use, and
// kept until the source closes. NULL : there's no such asset, or it can't be loaded.

#include <stdint.h>

#include "animation/animation.h"
#include "assets/material.h"
#include "audio/audio.h"
#include "impostor/impostor.h"
#include "renderer/render3d/environment.h"
#include "renderer/render3d/render3d.h"
#include "renderer/renderer.h"
#include "streaming/mesh_detail.h"
#include "terrain/terrain.h"
#include "tiled/tiled_map.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ASSET_PATH_SIZE 192

// A part of a model : a run of its indices, with one material.
typedef struct
{
    int first_index;
    int index_count;
    int material;              // index into the model's materials
    float bounds[6];           // its box : min xyz, max xyz
} ModelSubmesh;

typedef struct
{
    Mesh* mesh;                // with a `detail` : its first piece
    int vertex_count;          // all pieces together
    const ModelSubmesh* submeshes;
    int submesh_count;
    const PbrMaterial* materials;
    int material_count;
    float bounds[6];           // min xyz, max xyz

    // With a skeleton, or moving objects (NULL otherwise) : what animates it (Render3DSkin).
    const AnimRig* rig;
    const MeshVertex* vertices;
    const VertexSkin* skins;
    GpuBuffer* skins_buffer;

    const MeshDetail* detail;  // a compiled one's : its pieces and levels, a part per submesh. NULL : a single mesh, and it's all there
} ModelAsset;

// The level editor's geometry (SceneObject::mesh) : one part per material.
typedef struct
{
    int first_index;
    int index_count;
    const char* material;      // an asset path : see assets_surface()
    int tool;                  // nodraw, clip... : only the editor shows it (a game doesn't even have it)
} LevelMeshPart;

typedef struct
{
    Mesh* mesh;                // NULL : nothing to draw
    int vertex_count;
    const LevelMeshPart* parts;
    int part_count;
    float bounds[6];
    const MeshDetail* detail;  // a compiled one's
    uint32_t shape;            // another one : its geometry isn't the same
} LevelMesh;

// Collision geometry cooked for Box3D.
typedef enum
{
    COLLISION_MESH,            // a b3MeshData : exact triangles, for what doesn't move
    COLLISION_HULL             // a b3HullData : their convex hull
} CollisionKind;

typedef struct
{
    const ModelAsset* (*model)(const char* path);
    const LevelMesh* (*level_mesh)(uint32_t handle);
    Texture* (*texture)(const char* path, int srgb);
    Texture* (*sprite)(const char* path, int* out_width, int* out_height);
    const Environment* (*environment)(const char* path);
    const Environment* (*sky)(const float sun_direction[3]); // the procedural one, for the current scene's sun
    const MaterialAsset* (*material)(const char* path);
    const PhysicsMaterial* (*physics_material)(const char* path);
    const TiledMap* (*tilemap)(const char* path);
    Terrain* (*terrain)(const char* path);
    const Impostor* (*impostor)(const char* path);
    AudioClip* (*audio)(const char* path);

    // For a model, or a level mesh if `mesh` isn't 0. Released once no shape uses it.
    void* (*collision)(const char* model, uint32_t mesh, CollisionKind kind);
    void (*release_collision)(void* data, CollisionKind kind);
} AssetSource;

void assets_set_source(const AssetSource* source); // must stay valid ; NULL : none, nothing is found

const ModelAsset* assets_model(const char* path);
const LevelMesh* assets_level_mesh(uint32_t handle);
Texture* assets_texture(const char* path, int srgb);
Texture* assets_sprite(const char* path, int* out_width, int* out_height);
const Environment* assets_environment(const char* path);
const Environment* assets_sky(const float sun_direction[3]);
const MaterialAsset* assets_material(const char* path);
const PhysicsMaterial* assets_physics_material(const char* path);
const TiledMap* assets_tilemap(const char* path);
Terrain* assets_terrain(const char* path); // it can be changed in place (terrain_apply_brush()) : what's drawn follows
const Impostor* assets_impostor(const char* path);
AudioClip* assets_audio(const char* path);
void* assets_collision(const char* model, uint32_t mesh, CollisionKind kind);
void assets_release_collision(void* data, CollisionKind kind);

// What a surface looks like, from the path of its material : a material asset, or a texture or built-in
// material alone (then rough and dielectric).
void assets_surface(const char* path, PbrMaterial* out_material);

// 64-bit FNV-1a : what paths are found by.
uint64_t assets_hash(const char* text);

#ifdef __cplusplus
}
#endif

#endif // _ASSETS_H_
