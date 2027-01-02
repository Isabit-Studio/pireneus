#ifndef _HLOD_SCENE_H_
#define _HLOD_SCENE_H_

#include "hlod/hlod_build.h"
#include "world/world_build.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene's HLODs, from its objects to the file next to it (hlod/hlod_build.h does the work). The same for the editor and
// for games' packs.
//
// What goes into them : the meshes, models and terrains that are static for it (scene_object_is_static_for()), those of
// the scenes placed in it included. In a partitioned scene, cells are the world's own, so that a proxy stands for what a
// cell holds while it isn't loaded.
//
//     HlodScene* hlod = hlod_scene_create(world, &scene, "Assets/Scenes/Town.scene"); // where the scene is edited
//     result = hlod_scene_build(hlod, &progress);                                     // on any thread
//     if (result == HLOD_BUILD_DONE) hlod_build_commit(path);                         // once the file isn't in use
//     hlod_scene_free(hlod);

typedef struct HlodScene HlodScene;

// A copy of all it needs. `world` : the scene's, partitioned.
HlodScene* hlod_scene_create(const WorldBuild* world, const Scene* scene, const char* scene_path);
void hlod_scene_free(HlodScene* hlod);
HlodBuildResult hlod_scene_build(HlodScene* hlod, HlodProgress* progress);

// Where a scene's HLODs are. Absolute.
void hlod_scene_path(const char* scene_path, char* out, size_t size);

#ifdef __cplusplus
}
#endif

#endif // _HLOD_SCENE_H_
