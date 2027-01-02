#ifndef _SCENE_RUNTIME_H_
#define _SCENE_RUNTIME_H_

#include <stdint.h>

#include "math/math3d.h"
#include "platforms/platforms_scancodes.h"
#include "project/project_settings.h"
#include "scene/scene.h"
#include "scene/scene_streaming.h"
#include "scene/scene_view.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene being played : its scripts (script/pireneus_script.h), physics stepped at a fixed rate, sounds. Used by
// standalone games and by the editor's play mode. It modifies `scene` as things happen : the caller plays on a copy if
// it wants the original back.
//
//     scene_runtime_start(&scene, path, settings, NULL);
//
//     // every frame :
//     scene_runtime_read_input(&input);
//     scene_runtime_update(&input, delta_time);
//     scene_animation_update(&scene, delta_time * scene_runtime_time_scale());
//     ... scene_runtime_camera() or the host's own, scene_runtime_set_view(), scene_render_touch() for what
//     scene_runtime_changes() says, scene_render_prepare()
//     ... then what scripts asked for : scene_runtime_quits(), scene_runtime_next_scene()

// What the player does, this frame. All zeros : nothing.
typedef struct
{
    uint8_t keys[SCANCODE_COUNT];
    uint8_t buttons[MOUSE_BUTTON_COUNT];
    float mouse_dx;      // pixels
    float mouse_dy;
    float mouse_x;       // in the window, pixels
    float mouse_y;
    float mouse_wheel;   // notches
} RuntimeInput;

// `world` : where the rest of a partitioned scene comes from (scene/scene_streaming.h), `scene` only having what's always
// there ; copied. NULL : all of it is there. 0 on failure.
int scene_runtime_start(Scene* scene, const char* path, const ProjectSettings* settings, const SceneWorld* world);
void scene_runtime_stop(void);

void scene_runtime_read_input(RuntimeInput* out_input);
void scene_runtime_update(const RuntimeInput* input, float delta_time);

// The camera a script set. 0 : none did.
int scene_runtime_camera(SceneCamera* out_camera);
// How the scene is seen this frame, whoever's camera it is : what scripts and sounds go by.
void scene_runtime_set_view(const SceneView* view);

// Whether a script wants the mouse for itself : hidden, only its motion counting.
int scene_runtime_wants_mouse(void);

float scene_runtime_time_scale(void);

// The objects that came, left, or changed since the last call, other than by moving what isn't static. -1 : all of them
// may have. Returns how many there are ; until the next update.
int scene_runtime_changes(const int** out_objects);

// What scripts asked for, once the frame is over : to stop there, or to go on with another scene (NULL : no).
int scene_runtime_quits(void);
const char* scene_runtime_next_scene(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_RUNTIME_H_
