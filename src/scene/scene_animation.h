#ifndef _SCENE_ANIMATION_H_
#define _SCENE_ANIMATION_H_

#include "renderer/render3d/render3d.h"
#include "scene/scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// The animated objects of a scene (SceneObject::animation) : an animator each, created when they're first seen,
// following what the objects ask for. Changing an object's clip while it plays fades from one to the other.

// Once per frame : advances every animation by `delta_time` seconds (0 : they stay where they are, on their
// first pose at first).
void scene_animation_update(const Scene* scene, float delta_time);

// How to draw an object in its current pose (Render3DDrawOptions::skin), valid until the next update. NULL : it
// isn't animated.
const Render3DSkin* scene_animation_skin(int object_index);

// Forgets them all : they start again at the next update. Needed before a model is unloaded.
void scene_animation_clear(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_ANIMATION_H_
