#ifndef _SCENE_RUNTIME_H_
#define _SCENE_RUNTIME_H_

#include "math/math3d.h"
#include "project/project_settings.h"
#include "scene/scene.h"
#include "scene/scene_view.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene being played : physics stepped at a fixed rate, sounds, the player's character. Used by standalone
// games and by the editor's play mode. It modifies `scene` as objects move : the caller
// plays on a copy if it wants the original back.

typedef struct
{
    float move_forward;  // -1 to 1
    float move_right;    // -1 to 1
    float look_x;        // radians this frame
    float look_y;
    int jump;
    int sprint;
} RuntimeInput;

int scene_runtime_start(Scene* scene, const ProjectSettings* settings);
void scene_runtime_stop(void);

// What the player's keyboard and mouse ask for, this frame.
void scene_runtime_read_input(RuntimeInput* out_input);

void scene_runtime_update(const RuntimeInput* input, float delta_time);

// Whether a character drives the camera, and where. 0 if there's no character.
int scene_runtime_camera(SceneCamera* out_camera);
int scene_runtime_character_grounded(void);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_RUNTIME_H_
