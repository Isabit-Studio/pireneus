// Playing a scene : its scripts' turns, a fixed-step physics loop with interpolation for drawing, objects that come and
// go, sounds.

#include "scene/scene_runtime.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "assets/assets.h"
#include "platforms/platforms_input.h"
#include "scene/scene_animation.h"
#include "scene/scene_runtime_internal.h"
#include "script/script_runtime.h"
#include "debug.h"

#define MAX_STEPS_PER_FRAME 8 // past this, the simulation slows down rather than spiraling

SceneRuntime play;

// --- Objects ------------------------------------------------------------------------------------------

ObjectId runtime_object_id(int index)
{
    return ((ObjectId)play.generations[index] << 16) | (ObjectId)(index + 1);
}

int runtime_object_index(ObjectId object)
{
    int index = (int)(object & 0xFFFFu) - 1;

    if (!play.scene || index < 0 || index >= play.scene->count || play.generations[index] != object >> 16 ||
        play.scene->objects[index].state == SCENE_OBJECT_DESTROYED)
    {
        return -1;
    }

    return index;
}

static int is_name_taken(const char* name)
{
    for (int i = 0; i < play.scene->count; i++)
    {
        if (SDL_strcmp(play.scene->objects[i].name, name) == 0)
        {
            return 1;
        }
    }

    return 0;
}

// Names tell objects apart in the baked lighting : a copy with its source's would get its lightmap.
static void name_copy(const char* source, char* out, size_t out_size)
{
    static int copies;

    do
    {
        SDL_snprintf(out, out_size, "%.40s (%d)", source[0] ? source : "Object", ++copies);
    }
    while (is_name_taken(out));
}

// What an object has besides its fields.
static void create_parts(int index)
{
    const SceneObject* object = &play.scene->objects[index];

    if (object->body_type != SCENE_BODY_NONE && !physics_body(play.physics, index))
    {
        PhysicsBodyDef def;
        physics_default_body(object, &def);
        physics_set_body(play.physics, index, &def);
    }

    if (object->audio[0] && object->audio_autoplay)
    {
        unsigned flags = (object->audio_loop ? SCRIPT_SOUND_LOOP : 0u) | (object->audio_is_music ? SCRIPT_SOUND_MUSIC : 0u) |
            (object->audio_3d ? SCRIPT_SOUND_3D : 0u);
        runtime_play_sound(runtime_object_id(index), object->audio, object->audio_volume, flags, 1);
    }
}

ObjectId runtime_spawn(const SceneObject* source, const char* name, Vec3 position)
{
    int index = 0;

    while (index < play.scene->count && play.scene->objects[index].state != SCENE_OBJECT_DESTROYED)
    {
        index++;
    }

    if (index == SCENE_MAX_OBJECTS)
    {
        printf("The scene is full : no more than %d objects.\n", SCENE_MAX_OBJECTS);
        return 0;
    }

    // Copied first : the source may well be in the scene.
    static SceneObject object;
    object = *source;
    object.state = SCENE_OBJECT_ACTIVE;
    object.hidden = object.selected = 0;
    object.position[0] = position.x;
    object.position[1] = position.y;
    object.position[2] = position.z;

    if (name)
    {
        SDL_snprintf(object.name, sizeof(object.name), "%s", name);
    }
    else
    {
        name_copy(source->name, object.name, sizeof(object.name));
    }

    play.scene->objects[index] = object;
    play.scene->count = SDL_max(play.scene->count, index + 1);
    play.changed = 1;
    scene_animation_forget(index);
    create_parts(index);
    script_runtime_add_object(index);
    return runtime_object_id(index);
}

void runtime_destroy(int index)
{
    play.dying[index] = 1;
    play.any_dying = 1;
}

void runtime_set_active(int index, int active)
{
    SceneObject* object = &play.scene->objects[index];

    if ((object->state == SCENE_OBJECT_ACTIVE) == (active != 0))
    {
        return;
    }

    object->state = active ? SCENE_OBJECT_ACTIVE : SCENE_OBJECT_INACTIVE;
    play.changed = 1;

    if (!active)
    {
        physics_enable_body(play.physics, index, 0);
        return;
    }

    if (physics_body(play.physics, index))
    {
        // It may have been moved meanwhile.
        physics_teleport(play.physics, index, object->position, object->rotation);
        physics_enable_body(play.physics, index, 1);
    }

    create_parts(index);
}

static void stop_sounds_of(ObjectId object)
{
    for (int i = 0; i < RUNTIME_MAX_SOUNDS; i++)
    {
        RuntimeSound* sound = &play.sounds[i];

        if (sound->voice && sound->object == object && sound->is_component)
        {
            audio_stop(sound->voice);
            sound->voice = NULL;
        }
    }
}

// Removes what was destroyed, once nothing goes through the objects anymore. Scripts told about it may destroy others.
static void bury(void)
{
    while (play.any_dying)
    {
        play.any_dying = 0;

        for (int i = 0; i < play.scene->count; i++)
        {
            if (!play.dying[i])
            {
                continue;
            }

            play.dying[i] = 0;

            if (play.scene->objects[i].state == SCENE_OBJECT_DESTROYED)
            {
                continue;
            }

            script_runtime_remove_object(i);
            physics_remove_body(play.physics, i);
            script_runtime_contacts(); // the end of its own : while it still has its handle
            stop_sounds_of(runtime_object_id(i));
            scene_animation_forget(i);

            SDL_zero(play.scene->objects[i]);
            play.scene->objects[i].state = SCENE_OBJECT_DESTROYED;
            play.generations[i]++;
            play.changed = 1;
        }
    }
}

// --- Sounds -------------------------------------------------------------------------------------------

SoundId runtime_play_sound(ObjectId object, const char* path, float volume, unsigned flags, int is_component)
{
    AudioClip* clip = assets_audio(path);
    AudioVoice* voice = clip ? audio_play(clip, (flags & SCRIPT_SOUND_MUSIC) ? AUDIO_BUS_MUSIC : AUDIO_BUS_SOUND, volume, (flags & SCRIPT_SOUND_LOOP) != 0) : NULL;
    RuntimeSound* sound = NULL;

    if (!voice)
    {
        return 0;
    }

    // Voices are used again once they're finished : this one may still be known as another sound.
    for (int i = 0; i < RUNTIME_MAX_SOUNDS; i++)
    {
        if (play.sounds[i].voice == voice)
        {
            play.sounds[i].voice = NULL;
        }

        if (!play.sounds[i].voice && !sound)
        {
            sound = &play.sounds[i];
        }
    }

    if (!sound)
    {
        audio_stop(voice);
        return 0;
    }

    sound->voice = voice;
    sound->object = object;
    sound->is_3d = (flags & SCRIPT_SOUND_3D) != 0;
    sound->is_component = is_component;
    sound->generation++;
    return ((SoundId)sound->generation << 16) | (SoundId)(sound - play.sounds + 1);
}

RuntimeSound* runtime_find_sound(SoundId id)
{
    int index = (int)(id & 0xFFFFu) - 1;

    if (index < 0 || index >= RUNTIME_MAX_SOUNDS || !play.sounds[index].voice || play.sounds[index].generation != id >> 16)
    {
        return NULL;
    }

    return &play.sounds[index];
}

// 3D sounds, relative to the listener : the camera, or what it looks at in 2D, where it's only far enough to see.
static void place_sounds(void)
{
    if (!play.has_camera && !play.has_view)
    {
        return;
    }

    Vec3 eye = play.has_camera ? play.camera.eye : play.view.eye;
    Vec3 target = play.has_camera ? play.camera.target : play.view.target;
    int orthographic = play.has_camera ? play.camera.orthographic : play.view.orthographic;
    Vec3 forward = vec3_normalize(vec3_sub(target, eye));
    Vec3 right = vec3_normalize(vec3_cross(forward, vec3(0.0f, 1.0f, 0.0f)));
    Vec3 up = vec3_cross(right, forward);
    Vec3 listener = orthographic ? target : eye;

    for (int i = 0; i < RUNTIME_MAX_SOUNDS; i++)
    {
        const RuntimeSound* sound = &play.sounds[i];
        int index = sound->voice && sound->is_3d ? runtime_object_index(sound->object) : -1;

        if (index >= 0)
        {
            const float* p = play.scene->objects[index].position;
            Vec3 relative = vec3_sub(vec3(p[0], p[1], p[2]), listener);
            audio_set_voice_position(sound->voice, vec3_dot(relative, right), vec3_dot(relative, up), -vec3_dot(relative, forward));
        }
    }
}

// --- The scene ----------------------------------------------------------------------------------------

int scene_runtime_start(Scene* scene, const char* path, const ProjectSettings* settings)
{
    play.scene = scene;
    play.settings = settings;
    play.time = 0.0;
    play.time_scale = 1.0f;
    play.accumulator = 0.0f;
    play.step = 1.0f / (float)SDL_max(1, settings->physics_rate);
    play.wants_mouse = 0;
    play.has_camera = 0;
    play.has_view = 0;
    play.changed = 1;
    play.quits = 0;
    play.loads = 0;
    play.any_dying = 0;
    SDL_zero(play.dying);
    SDL_zero(play.input);
    SDL_zero(play.previous_input);
    play.has_input = 0;
    SDL_snprintf(play.path, sizeof(play.path), "%s", path);

    play.physics = physics_create(scene, settings);

    if (!play.physics)
    {
        play.scene = NULL;
        return 0;
    }

    audio_set_volumes(settings->master_volume, settings->music_volume, settings->sound_volume);

    for (int i = 0; i < scene->count; i++)
    {
        if (scene->objects[i].state == SCENE_OBJECT_ACTIVE)
        {
            create_parts(i);
        }
    }

    // Started right away : what they ask for (a camera, the mouse) is known from the first frame.
    int count = scene->count;

    for (int i = 0; i < count; i++)
    {
        script_runtime_add_object(i);
    }

    script_runtime_start_new();
    bury();

    DEBUG_LOG("[runtime] started : '%s'\n", play.path);

    return 1;
}

void scene_runtime_stop(void)
{
    if (!play.scene)
    {
        return;
    }

    script_runtime_clear();
    audio_stop_all();
    SDL_memset(play.dying, 0, sizeof(play.dying));

    for (int i = 0; i < RUNTIME_MAX_SOUNDS; i++)
    {
        play.sounds[i].voice = NULL;
    }

    for (int i = 0; i < SCENE_MAX_OBJECTS; i++)
    {
        play.generations[i]++;
    }

    physics_destroy(play.physics);
    play.physics = NULL;
    play.scene = NULL;
    play.wants_mouse = 0;
    play.has_camera = 0;

    DEBUG_LOG("[runtime] stopped\n");
}

void scene_runtime_read_input(RuntimeInput* out)
{
    SDL_zerop(out);

    for (int key = 0; key < SCANCODE_COUNT; key++)
    {
        out->keys[key] = (uint8_t)input_is_key_down((Scancode)key);
    }

    for (int button = 0; button < MOUSE_BUTTON_COUNT; button++)
    {
        out->buttons[button] = (uint8_t)input_is_mouse_down((MouseButton)button);
    }

    input_get_mouse_delta(&out->mouse_dx, &out->mouse_dy);
    input_get_mouse_position(&out->mouse_x, &out->mouse_y);
    out->mouse_wheel = input_get_mouse_wheel();
}

void scene_runtime_update(const RuntimeInput* input, float delta_time)
{
    if (!play.scene)
    {
        return;
    }

    // What's held as the scene starts was pressed before it : not again.
    play.previous_input = play.has_input ? play.input : *input;
    play.input = *input;
    play.has_input = 1;

    delta_time *= play.time_scale;
    play.time += delta_time;

    script_runtime_start_new();
    script_runtime_update(delta_time);
    bury();

    play.accumulator += SDL_min(delta_time, play.step * MAX_STEPS_PER_FRAME);

    // While stepping, objects are where the simulation has them, rather than where they're drawn.
    if (play.accumulator >= play.step)
    {
        physics_update_scene(play.physics, 1.0f);
    }

    while (play.accumulator >= play.step)
    {
        script_runtime_start_new();
        script_runtime_fixed_update(play.step);
        bury();

        physics_step(play.physics, play.step);
        physics_update_scene(play.physics, 1.0f);
        script_runtime_contacts();
        bury();

        play.accumulator -= play.step;
    }

    physics_update_scene(play.physics, play.accumulator / play.step);

    script_runtime_start_new();
    script_runtime_late_update(delta_time);
    bury();

    place_sounds();
}

int scene_runtime_camera(SceneCamera* out_camera)
{
    if (!play.scene || !play.has_camera)
    {
        return 0;
    }

    *out_camera = play.camera;
    return 1;
}

void scene_runtime_set_view(const SceneView* view)
{
    play.view = *view;
    play.has_view = 1;
}

int scene_runtime_wants_mouse(void)
{
    return play.scene && play.wants_mouse;
}

float scene_runtime_time_scale(void)
{
    return play.scene ? play.time_scale : 1.0f;
}

int scene_runtime_changed(void)
{
    int changed = play.changed;
    play.changed = 0;
    return changed;
}

int scene_runtime_quits(void)
{
    return play.scene && play.quits;
}

const char* scene_runtime_next_scene(void)
{
    return play.scene && play.loads ? play.next_scene : NULL;
}
