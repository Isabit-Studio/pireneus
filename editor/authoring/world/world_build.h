#ifndef _WORLD_BUILD_H_
#define _WORLD_BUILD_H_

#include "scene/scene.h"
#include "scene/scene_streaming.h"
#include "world/world_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

// From a scene, as it's edited, to the world that's played : the scenes placed in it (SceneObject::scene) are put in
// their place, as many times as they are, and if it's partitioned (ScenePartition), its objects are sorted into the cells
// of the grid. The same for a standalone game, compiled into its pack, and for the editor's play mode.
//
//     WorldBuild* world = world_build_create(&scene, path, &options);
//     world_build_partition(world);
//     for each cell : world_build_cell() gives its objects, world_build_object() each of them
//
// Only what places an object is kept for each of them, not its thousands of bytes : a world may have a million.
//
// What's always loaded, rather than with its cell :
// - objects said to be (SceneObject::always_loaded), and the players' (ScriptClass::always_loaded) ;
// - inactive ones : scripts look for them, to make copies ;
// - reflection probes, probe volumes and music, which aren't anywhere in particular ;
// - what's larger than the largest cells ;
// - what the scripts of any of those refer to.
// Other objects whose scripts refer to each other share a cell, and come into the scene together.

typedef struct WorldBuild WorldBuild;

typedef struct
{
    // Half an object's size and its center from its position, scale applied, rotation not : physics_object_extent(), or
    // the same.
    void (*extent)(void* context, const SceneObject* object, float out_half[3], float out_center[3]);
    // A placed scene was read : what's changed in it is in the world. NULL : nothing is.
    void (*loaded)(void* context, const char* path, Scene* scene);
    void* context;
} WorldBuildOptions;

// What can't be placed (a file that can't be read, a scene that contains itself) is left out, with a message.
WorldBuild* world_build_create(const Scene* scene, const char* path, const WorldBuildOptions* options);
void world_build_free(WorldBuild* build);

// The scenes it's made of, as they're in their files : its own first, then those placed in it, however deep.
int world_build_scene_count(const WorldBuild* build);
const char* world_build_scene(const WorldBuild* build, int index, const SceneObject** out_objects, int* out_count); // its path

int world_build_count(const WorldBuild* build);
// Where it is in the world, with its instance, its world_id and its group. Not from several threads at once.
void world_build_object(const WorldBuild* build, int index, SceneObject* out_object);

// Needs the extents of every object.
void world_build_partition(WorldBuild* build);

const WorldGrid* world_build_grid(const WorldBuild* build); // without cells, if the scene isn't partitioned
// The objects of a cell of the grid, for world_build_object() ; WORLD_ALWAYS_LOADED : those without one. Returns how many.
#define WORLD_ALWAYS_LOADED -1
int world_build_cell(const WorldBuild* build, int cell, const int** out_objects);

// To play it from memory : gives `scene` the objects that are always loaded, in place of its own. 0 : there are too many.
int world_build_fill(const WorldBuild* build, Scene* scene);
const SceneWorld* world_build_scene_world(WorldBuild* build); // the rest of them. NULL : there's none

// Whether all there is to an object is the scene it places : it isn't in the world itself then.
int world_places_only(const SceneObject* object);
// An object of the scene that `placing` places : put where it is in the world.
void world_place_object(const SceneObject* placing, SceneObject* object);

#ifdef __cplusplus
}
#endif

#endif // _WORLD_BUILD_H_
