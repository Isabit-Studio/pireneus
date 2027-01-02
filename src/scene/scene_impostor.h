#ifndef _SCENE_IMPOSTOR_H_
#define _SCENE_IMPOSTOR_H_

#include "impostor/impostor.h"
#include "math/math3d.h"
#include "scene/scene.h"
#include "scene/scene_view.h"

#ifdef __cplusplus
extern "C" {
#endif

// What stands for a scene's objects from afar (SceneObject::impostor, impostor/impostor.h) : when, and whether it still
// looks like them. The object is never changed : its collisions, its scripts and its light go on.

// Whether an object can have one : a level mesh, a model that isn't animated, a terrain.
int scene_impostor_possible(const SceneObject* object);

// What tells how an object looks from how it would after any change : what it's made of, and its materials. Not where it
// is, nor its size. 0 : there's nothing to see, or its terrain isn't ready (scene_terrain_update()).
//
// An impostor is only used while it's the one it was baked with : an object that was changed, a terrain that was dug are
// drawn as they are, until they're back to what they were, or baked again.
uint64_t scene_impostor_look(const SceneObject* object);
uint64_t scene_impostor_light(const SceneObject* object); // the same for its lightmap. 0 : it has none

// From how far it's drawn instead of the object : SceneObject::impostor_distance, or where its images become as sharp as the
// view. Meters, to the middle of the object ; over the next tenth, one fades into the other.
float scene_impostor_distance(const SceneObject* object, const ImpostorHeader* impostor, const Mat4* matrix, const SceneView* view);

// How much of the object is left to its impostor, seen from there : 0 to 1.
float scene_impostor_fade(const SceneObject* object, const ImpostorHeader* impostor, const Mat4* matrix, const SceneView* view);

// An object that's always drawn as its impostor, for the editor to show it ; -1 : none.
void scene_impostor_preview(int object);
int scene_impostor_previewed(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_IMPOSTOR_H_
