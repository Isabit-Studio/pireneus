#ifndef _SCENE_HLOD_H_
#define _SCENE_HLOD_H_

#include "hlod/hlod_data.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene_view.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene's HLODs (hlod/hlod_data.h), in use. Every frame, it goes down the tree of cells from the coarsest, and stops
// where a proxy is close enough to what it replaces, seen from there : that proxy is drawn, and none of the objects it
// stands for. Closer, objects are drawn as they are.
//
// Proxies are read in the background, those needed soon first, and released when they have been of no use for a while.
// Nothing ever goes missing meanwhile : what a proxy replaces is drawn until it's there, and in a partitioned world
// (scene/scene_streaming.h), a proxy stays until the objects of its cell are all in the scene.
//
// An object that changed since (moved, deleted, with another material) is drawn itself, and so is all that shares its
// cell : a proxy with something wrong in it is never shown, unless the cell isn't loaded.
//
// Part of scene/scene_render.h, which tells it what's in the scene, and asks it what to draw.

// Where the proxies come from : a game's pack, or a file of the editor's.
typedef struct
{
    const HlodHeader* header; // copied
    void* context;
    HlodMesh* (*read)(void* context, int node); // from a thread of its own. SDL_free()d ; NULL on failure
    void (*release)(void* context);             // no longer used
} SceneHlodSource;

// In place of the previous one's ; NULL : none. The proxies that are the same in both stay.
void scene_hlod_set(const SceneHlodSource* source);
// Releases the source (its file can be replaced) : what's already loaded goes on being drawn, until scene_hlod_set().
void scene_hlod_detach(void);
int scene_hlod_active(void);

// --- What's in the scene : the parts of objects that the cells are made of ---

int scene_hlod_enter(uint64_t object_key, int part); // hlod_object_key(). Returns a member, or -1 : it's in no cell
void scene_hlod_leave(int member);
void scene_hlod_leave_all(void);

// --- Per frame ---

typedef struct
{
    Mesh* mesh;
    int first_index;
    int index_count;
    int level;
    double corner[3];        // what the mesh is relative to, in the world
    float bounds[6];         // the mesh's
    PbrMaterial material;
    Render3DLightmap lightmap;
    int has_lightmap;
} SceneHlodDraw;

// Before begin_frame() : chooses what's drawn, and gives the GPU what was read. `wait` : for all the proxies that should
// be there (a scene that starts) ; otherwise it takes a millisecond or two, at most.
void scene_hlod_update(const SceneView* view, int wait);

int scene_hlod_replaced(int member); // 1 : by a proxy, it isn't to be drawn
int scene_hlod_draws(const SceneHlodDraw** out_draws); // the proxies

// --- The editor's ---

typedef enum
{
    SCENE_HLOD_AUTOMATIC,
    SCENE_HLOD_OFF,          // objects only
    SCENE_HLOD_LEVEL         // the proxies of one level, wherever they are
} SceneHlodMode;

// `colors` : tints each level's proxies.
void scene_hlod_set_mode(SceneHlodMode mode, int level, int colors);

typedef struct
{
    int proxies;             // drawn
    int replaced;            // parts of objects they stand for
    int triangles;
    int loading;
    size_t memory;           // bytes, on the GPU
} SceneHlodStats;

void scene_hlod_get_stats(SceneHlodStats* out_stats);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_HLOD_H_
