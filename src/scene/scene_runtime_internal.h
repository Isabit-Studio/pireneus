#ifndef _SCENE_RUNTIME_INTERNAL_H_
#define _SCENE_RUNTIME_INTERNAL_H_

// What playing a scene is made of, shared by its loop (scene_runtime.c), its scripts (script/script_runtime.c), and
// what they can do (script/script_engine.c).

#include "audio/audio.h"
#include "physics/physics.h"
#include "scene/scene_runtime.h"
#include "script/pireneus_script.h"

#define RUNTIME_MAX_SOUNDS 64 // as many as the audio can play at once

typedef struct
{
    AudioVoice* voice;       // NULL : none
    ObjectId object;
    int is_3d;
    int is_component;        // the object's Audio Source
    uint16_t generation;
} RuntimeSound;

typedef struct
{
    Scene* scene;            // NULL : nothing is being played
    const ProjectSettings* settings;
    PhysicsWorld* physics;
    char path[SCENE_PATH_SIZE];

    // Handles : an object's index, and how many times that place was given to another. Never reset : those of the
    // previous scene stay invalid.
    uint16_t generations[SCENE_MAX_OBJECTS];
    uint8_t dying[SCENE_MAX_OBJECTS]; // destroyed once every script had its turn
    int any_dying;

    double time;
    float time_scale;
    float accumulator;
    float step;              // seconds between two physics steps

    RuntimeInput input;
    RuntimeInput previous_input;
    int has_input;           // 0 : not one frame yet
    int wants_mouse;

    SceneCamera camera;
    int has_camera;
    SceneView view;
    int has_view;

    RuntimeSound sounds[RUNTIME_MAX_SOUNDS];

    int changed;
    int quits;
    int loads;
    char next_scene[SCENE_PATH_SIZE];
} SceneRuntime;

extern SceneRuntime play;

ObjectId runtime_object_id(int index);
int runtime_object_index(ObjectId object); // -1 : it no longer exists

ObjectId runtime_spawn(const SceneObject* source, const char* name, Vec3 position);
void runtime_destroy(int index);
void runtime_set_active(int index, int active);

SoundId runtime_play_sound(ObjectId object, const char* path, float volume, unsigned flags, int is_component);
RuntimeSound* runtime_find_sound(SoundId sound); // NULL : it's no longer there

#endif // _SCENE_RUNTIME_INTERNAL_H_
