#ifndef _SCENE_FILE_H_
#define _SCENE_FILE_H_

#include "scene/scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// Scenes' files : JSON. Paths are absolute.
//
// Loading adds the scene's editable meshes to the mesh store (meshedit/edit_mesh.h) : the previous scene's stay there
// until collected (edit_mesh_store_collect()).
int scene_save(const Scene* scene, const char* path); // 0 on failure
int scene_load(Scene* scene, const char* path);       // 0 on failure

#ifdef __cplusplus
}
#endif

#endif // _SCENE_FILE_H_
