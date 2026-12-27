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

// --- Playing them by hand (script/pireneus_script.h). A clip that's asked for starts with the next update. ----------

void scene_animation_play(SceneObject* object, int object_index, const char* clip, int loop, float fade); // "" : none
void scene_animation_set_time(int object_index, float seconds);
float scene_animation_time(int object_index);
int scene_animation_finished(int object_index); // one that doesn't loop, and reached its end

// Where a node of an object's model is, in the model's space, in its current pose. 0 : there's no such node.
int scene_animation_node(const SceneObject* object, int object_index, const char* name, Mat4* out_matrix);

// Another object is in that place now.
void scene_animation_forget(int object_index);

// Forgets them all : they start again at the next update. Needed before a model is unloaded.
void scene_animation_clear(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_ANIMATION_H_
