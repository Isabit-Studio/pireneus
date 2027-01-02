#ifndef _SCENE_RUNTIME_INTERNAL_H_
#define _SCENE_RUNTIME_INTERNAL_H_

// What playing a scene is made of, shared by its loop (scene_runtime.c), its scripts (script/script_runtime.c), and
// what they can do (script/script_engine.c).

#include "audio/audio.h"
#include "physics/physics.h"
#include "scene/scene_runtime.h"
#include "scene/scene_streaming.h"
#include "script/pireneus_script.h"
#include "terrain/terrain.h"

#define RUNTIME_MAX_SOUNDS 64 // as many as the audio can play at once
#define RUNTIME_MAX_TERRAINS 16 // changed while playing

typedef struct
{
    AudioVoice* voice;       // NULL : none
    ObjectId object;
    int is_3d;
    int is_component;        // the object's Audio Source
    uint16_t generation;
} RuntimeSound;

// What a terrain was before scripts changed it : assets outlive the scene, and in the editor they're what's being made.
typedef struct
{
    char path[SCENE_PATH_SIZE];
    TerrainPatch patch;
} RuntimeTerrain;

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
    int used;                // objects there are, destroyed ones left out
    int first_free;          // no place before that one is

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
    RuntimeTerrain terrains[RUNTIME_MAX_TERRAINS];
    int terrain_count;

    // What to draw again (scene_runtime_changes()).
    uint8_t is_changed[SCENE_MAX_OBJECTS];
    int changed[SCENE_MAX_OBJECTS];
    int changed_count;
    int all_changed;

    int quits;
    int loads;
    char next_scene[SCENE_PATH_SIZE];
} SceneRuntime;

extern SceneRuntime play;

ObjectId runtime_object_id(int index);
int runtime_object_index(ObjectId object); // -1 : it no longer exists
// By name, active ones first. `instance` : of a placed scene, whose own objects go first (SceneObject::instance).
ObjectId runtime_find_object(const char* name, uint32_t instance);

// Something about it changed, other than where it is if it isn't static : it's drawn again, and remembered.
void runtime_touch(int index);

ObjectId runtime_spawn(const SceneObject* source, const char* name, WorldPos position);
void runtime_destroy(int index);
void runtime_set_active(int index, int active);

// The streaming's : an object as it is, then its body, sounds and scripts ; and all of it out, at once.
int runtime_place(const SceneObject* object); // its index ; -1 : the scene is full
void runtime_begin(int index);
void runtime_take_out(int index);

// scene/scene_streaming.c. None of them does anything if the world isn't partitioned.
int streaming_start(const SceneWorld* world); // NULL : it isn't ; 0 : out of memory
void streaming_stop(void);
void streaming_update(int complete);          // complete : all that's wanted is there when it returns
void streaming_add(int index);                // a script made it
void streaming_touch(int index);
void streaming_forget(int index);             // it's being destroyed
void streaming_set_source(ObjectId object, float distance);
void streaming_remove_source(ObjectId object);

SoundId runtime_play_sound(ObjectId object, const char* path, float volume, unsigned flags, int is_component);
RuntimeSound* runtime_find_sound(SoundId sound); // NULL : it's no longer there

TerrainPatch* runtime_terrain_patch(const char* path); // where to keep what's about to change ; NULL : no room for another terrain

#endif // _SCENE_RUNTIME_INTERNAL_H_
