#ifndef _SCENE_STREAMING_H_
#define _SCENE_STREAMING_H_

#include <stdint.h>

#include "scene/scene.h"
#include "world/world_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

// The partitioned world of the scene being played (world/world_partition.h) : its cells' objects join the scene when a
// source comes near, and leave it when they're all gone. Part of scene/scene_runtime.h, which calls it every frame.
//
// It draws nothing and needs no camera : a server runs it as it is, with a source per player.
//
// What's static comes and goes with its cell. What isn't goes by where it really is : it leaves when it's far from every
// source, and comes back as it was when one is near, once the ground is there. What scripts made, changed or destroyed is
// remembered as well. Scripts that come back start again, with their properties.
//
// All of it is spread over frames, a couple of milliseconds each, nearest first : only what a source is already in, when
// it's faster than the disk or it was teleported, is waited for.

#define SCENE_MAX_SOURCES 64 // what the world is loaded around, at once : players

// Where cells come from : a game's pack (assets/pak.h), or the project's scenes (editor/authoring/world/world_build.h).
typedef struct
{
    const WorldGrid* grid;
    void* context;
    void (*update)(void* context); // once a frame. NULL : it has nothing to do

    // Called every frame for each cell wanted, nearest first, until it's there. The first call starts reading it, in the
    // background ; what has to be done on this thread is, until `deadline` (SDL_GetPerformanceCounter()) ; UINT64_MAX :
    // it returns once the cell is there. 1 : it is ; 0 : not yet ; -1 : it can't be.
    int (*load)(void* context, int cell, uint64_t deadline);
    const SceneObject* (*objects)(void* context, int cell); // WorldCell::object_count, until release()
    void (*release)(void* context, int cell); // loaded, or on its way

    // An object that's in the scene without its cell, as it moved or a script made it : what it uses (its model...) stays
    // loaded until drop(). NULL : everything always is. held() : as load().
    void* (*hold)(void* context, const SceneObject* object);
    int (*held)(void* context, void* hold, uint64_t deadline);
    void (*drop)(void* context, void* hold);
} SceneWorld;

// What scene_streaming_cell() says of a cell.
typedef enum
{
    SCENE_CELL_OUT,       // none of its objects are in the scene
    SCENE_CELL_ENTERING,  // some of them are
    SCENE_CELL_IN         // all of them are
} SceneCellState;

int scene_streaming_active(void); // the scene being played has a partitioned world
const WorldGrid* scene_streaming_grid(void); // NULL : it doesn't

SceneCellState scene_streaming_cell(int cell); // an index in the grid's cells, see world_find_cell()
uint32_t scene_streaming_revision(void);       // changes whenever a cell's state does

// Whether everything that the world has around there is in the scene : not yet, for a place no source was near of.
int scene_streaming_is_loaded(WorldPos position);

typedef struct
{
    int cells_in;
    int cells_loading;
    int objects;          // in the scene, from cells or roaming
    int remembered;       // not in the scene, but not as the world has them
    float update_ms;      // the last frame's, on the main thread
    float worst_ms;       // since the scene started, once what it starts with was there
} SceneStreamingStats;

void scene_streaming_stats(SceneStreamingStats* out_stats);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_STREAMING_H_
