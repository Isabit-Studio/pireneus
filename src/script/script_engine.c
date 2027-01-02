// What scripts can do : the functions behind `engine` (script/pireneus_script.h). Each one stands on its own : given an
// object that no longer exists, or called while nothing is being played, it does nothing.

#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdio.h>

#include "animation/animation.h"
#include "assets/assets.h"
#include "platforms/platforms_input.h"
#include "scene/scene_animation.h"
#include "scene/scene_runtime_internal.h"
#include "script/script_registry.h"
#include "script/script_runtime.h"

#define ZERO vec3(0.0f, 0.0f, 0.0f)

static SceneObject* find_object(ObjectId object)
{
    int index = runtime_object_index(object);
    return index >= 0 ? &play.scene->objects[index] : NULL;
}

static Vec3 from_floats(const float v[3])
{
    return vec3(v[0], v[1], v[2]);
}

static WorldPos position_of(const SceneObject* object)
{
    return world_from_array(object->position);
}

static void to_floats(Vec3 v, float out[3])
{
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

// --- game ---------------------------------------------------------------------------------------------

static void game_log(const char* format, ...)
{
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    SDL_vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);

    printf("%s\n", line);

    if (scripts_host()->log)
    {
        scripts_host()->log(line);
    }
}

static float game_time(void)
{
    return play.scene ? (float)play.time : 0.0f;
}

static float game_time_scale(void)
{
    return scene_runtime_time_scale();
}

static void game_set_time_scale(float scale)
{
    play.time_scale = SDL_max(scale, 0.0f);
}

static int game_in_editor(void)
{
    return scripts_host()->in_editor;
}

static int game_headless(void)
{
    return scripts_host()->headless;
}

static const char* game_scene(void)
{
    return play.scene ? play.path : "";
}

static void game_load_scene(const char* path)
{
    if (play.scene)
    {
        SDL_snprintf(play.next_scene, sizeof(play.next_scene), "%s", path ? path : play.path);
        play.loads = 1;
    }
}

static void game_quit(void)
{
    play.quits = play.scene != NULL;
}

// --- object -------------------------------------------------------------------------------------------

static ObjectId object_find(const char* name)
{
    return runtime_find_object(name, 0);
}

static ObjectId object_find_from(ObjectId object, const char* name)
{
    const SceneObject* found = find_object(object);
    return runtime_find_object(name, found ? found->instance : 0);
}

// By its place, whether it still exists or not : a loop may destroy what it goes through.
static ObjectId object_next(ObjectId previous)
{
    for (int i = (int)(previous & 0xFFFFu); play.scene && i < play.scene->count; i++)
    {
        if (play.scene->objects[i].state != SCENE_OBJECT_DESTROYED)
        {
            return runtime_object_id(i);
        }
    }

    return 0;
}

static int object_exists(ObjectId object)
{
    return find_object(object) != NULL;
}

static const SceneObject* object_get(ObjectId object)
{
    return find_object(object);
}

static SceneObject* object_edit(ObjectId object)
{
    SceneObject* found = find_object(object);

    if (found)
    {
        runtime_touch(runtime_object_index(object));
    }

    return found;
}

static Scene* object_edit_scene(void)
{
    play.all_changed = 1;
    return play.scene;
}

static WorldPos object_position(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found ? position_of(found) : world_pos(0.0, 0.0, 0.0);
}

static Vec3 object_rotation(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found ? from_floats(found->rotation) : ZERO;
}

static Vec3 object_scale(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found ? from_floats(found->scale) : ZERO;
}

// What doesn't move by itself is only computed once by games : it has to be told.
static void moved(int index)
{
    if (scene_object_is_static(&play.scene->objects[index]))
    {
        runtime_touch(index);
    }
}

static void object_set_position(ObjectId object, WorldPos position)
{
    SceneObject* found = find_object(object);

    if (found)
    {
        world_to_array(position, found->position);
        physics_teleport(play.physics, runtime_object_index(object), found->position, NULL);
        moved(runtime_object_index(object));
    }
}

static void object_set_rotation(ObjectId object, Vec3 rotation)
{
    SceneObject* found = find_object(object);

    if (found)
    {
        to_floats(rotation, found->rotation);
        physics_teleport(play.physics, runtime_object_index(object), NULL, found->rotation);
        moved(runtime_object_index(object));
    }
}

static void object_set_scale(ObjectId object, Vec3 scale)
{
    SceneObject* found = find_object(object);
    int index = runtime_object_index(object);

    if (!found)
    {
        return;
    }

    to_floats(scale, found->scale);
    moved(index);

    // Its collider is made for its scale.
    const PhysicsBodyDef* body = physics_body(play.physics, index);

    if (body)
    {
        int active = found->state == SCENE_OBJECT_ACTIVE;
        physics_set_body(play.physics, index, body);
        physics_enable_body(play.physics, index, active);
    }
}

static Mat4 object_matrix(ObjectId object, WorldPos origin)
{
    const SceneObject* found = find_object(object);
    return found ? scene_object_matrix(found, origin) : mat4_identity();
}

static WorldPos object_point(ObjectId object, Vec3 local)
{
    const SceneObject* found = find_object(object);

    if (!found)
    {
        return world_from_vec3(local);
    }

    float point[4];
    mat4_transform(scene_object_matrix(found, position_of(found)), local.x, local.y, local.z, 1.0f, point);
    return world_add(position_of(found), vec3(point[0], point[1], point[2]));
}

static Vec3 object_direction(ObjectId object, Vec3 local)
{
    const SceneObject* found = find_object(object);

    if (!found)
    {
        return local;
    }

    float r[9];
    scene_rotation_from_euler(found->rotation, r);
    return vec3(r[0] * local.x + r[1] * local.y + r[2] * local.z, r[3] * local.x + r[4] * local.y + r[5] * local.z,
        r[6] * local.x + r[7] * local.y + r[8] * local.z);
}

static void object_extent(ObjectId object, Vec3* out_half, Vec3* out_center)
{
    const SceneObject* found = find_object(object);
    float half[3] = { 0.0f, 0.0f, 0.0f };
    float center[3] = { 0.0f, 0.0f, 0.0f };

    if (found)
    {
        physics_object_extent(found, half, center);
    }

    *out_half = from_floats(half);
    *out_center = from_floats(center);
}

static int object_is_active(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found && found->state == SCENE_OBJECT_ACTIVE;
}

static void object_set_active(ObjectId object, int active)
{
    int index = runtime_object_index(object);

    if (index >= 0)
    {
        runtime_set_active(index, active);
    }
}

static ObjectId object_spawn(const SceneObject* source, const char* name, WorldPos position)
{
    return play.scene && source ? runtime_spawn(source, name, position) : 0;
}

static void object_defaults(SceneObject* out_object, const char* name)
{
    scene_object_init(out_object, name);
}

static void object_destroy(ObjectId object)
{
    int index = runtime_object_index(object);

    if (index >= 0)
    {
        runtime_destroy(index);
    }
}

// --- script -------------------------------------------------------------------------------------------

static void* script_data(ObjectId object, const char* name)
{
    int index = runtime_object_index(object);
    return index >= 0 ? script_runtime_data(index, name) : NULL;
}

static void* script_add(ObjectId object, const char* name)
{
    int index = runtime_object_index(object);
    return index >= 0 ? script_runtime_add(index, name) : NULL;
}

static void script_remove(ObjectId object, const char* name)
{
    int index = runtime_object_index(object);

    if (index >= 0)
    {
        script_runtime_remove(index, name);
    }
}

static void script_send(ObjectId object, const char* message, void* argument)
{
    int index = runtime_object_index(object);

    if (play.scene && (index >= 0 || object == 0))
    {
        script_runtime_send(index, message, argument);
    }
}

// --- physics ------------------------------------------------------------------------------------------

static void body_default(ObjectId object, PhysicsBodyDef* out)
{
    const SceneObject* found = find_object(object);
    SDL_zerop(out);

    if (found)
    {
        physics_default_body(found, out);
    }
}

static int body_set(ObjectId object, const PhysicsBodyDef* body)
{
    int index = runtime_object_index(object);
    return index >= 0 && physics_set_body(play.physics, index, body);
}

static int body_get(ObjectId object, PhysicsBodyDef* out)
{
    int index = runtime_object_index(object);
    const PhysicsBodyDef* found = index >= 0 ? physics_body(play.physics, index) : NULL;

    if (found && out)
    {
        *out = *found;
    }

    return found != NULL;
}

static void body_remove(ObjectId object)
{
    physics_remove_body(play.physics, runtime_object_index(object));
}

static void body_move_to(ObjectId object, WorldPos position, Vec3 rotation)
{
    physics_move_to(play.physics, runtime_object_index(object), &position.x, &rotation.x, play.step);
}

static Vec3 body_velocity(ObjectId object)
{
    return physics_velocity(play.physics, runtime_object_index(object));
}

static Vec3 body_velocity_at(ObjectId object, WorldPos point)
{
    return physics_velocity_at(play.physics, runtime_object_index(object), point);
}

static Vec3 body_angular_velocity(ObjectId object)
{
    return physics_angular_velocity(play.physics, runtime_object_index(object));
}

static void body_set_velocity(ObjectId object, Vec3 velocity)
{
    physics_set_velocity(play.physics, runtime_object_index(object), velocity);
}

static void body_set_angular_velocity(ObjectId object, Vec3 velocity)
{
    physics_set_angular_velocity(play.physics, runtime_object_index(object), velocity);
}

static float body_mass(ObjectId object)
{
    return physics_mass(play.physics, runtime_object_index(object));
}

static void body_add_impulse(ObjectId object, Vec3 impulse, const WorldPos* point)
{
    physics_add_impulse(play.physics, runtime_object_index(object), impulse, point);
}

static void body_add_force(ObjectId object, Vec3 force, const WorldPos* point)
{
    physics_add_force(play.physics, runtime_object_index(object), force, point);
}

static void body_add_torque(ObjectId object, Vec3 torque)
{
    physics_add_torque(play.physics, runtime_object_index(object), torque);
}

static void body_add_angular_impulse(ObjectId object, Vec3 impulse)
{
    physics_add_angular_impulse(play.physics, runtime_object_index(object), impulse);
}

static Vec3 world_gravity(int is_2d)
{
    return physics_gravity(play.physics, is_2d);
}

static Vec3 world_gravity_at(WorldPos point)
{
    return physics_gravity_at(play.physics, 0, point);
}

static void world_set_gravity(int is_2d, Vec3 gravity)
{
    physics_set_gravity(play.physics, is_2d, gravity);
}

static PhysicsQuery to_physics_query(const ScriptQuery* query)
{
    PhysicsQuery out = { query->is_2d, query->layers, runtime_object_index(query->ignore) };
    return out;
}

static int world_cast(const ScriptQuery* query, WorldPos from, WorldPos to, float radius, ScriptHit* out)
{
    PhysicsQuery physics_query = to_physics_query(query);
    PhysicsHit hit;
    int found = physics_cast(play.physics, &physics_query, from, to, radius, &hit);

    SDL_zerop(out);

    if (found)
    {
        out->object = runtime_object_id(hit.object);
        out->point = hit.point;
        out->normal = hit.normal;
        out->distance = hit.distance;
    }

    return found;
}

static int world_overlap(const ScriptQuery* query, WorldPos center, Vec3 half, float radius, ObjectId* out_objects, int max)
{
    int indices[SCENE_MAX_OBJECTS];
    PhysicsQuery physics_query = to_physics_query(query);
    int count = physics_overlap(play.physics, &physics_query, center, half, radius, indices, SDL_min(max, SCENE_MAX_OBJECTS));

    for (int i = 0; i < count; i++)
    {
        out_objects[i] = runtime_object_id(indices[i]);
    }

    return count;
}

static int world_find_layer(const char* name)
{
    for (int i = 0; play.scene && i < PROJECT_MAX_LAYERS; i++)
    {
        if (name[0] && SDL_strcmp(play.settings->layer_names[i], name) == 0)
        {
            return i;
        }
    }

    return -1;
}

static uint32_t world_layers(ObjectId object)
{
    const SceneObject* found = find_object(object);
    const PhysicsBodyDef* body = found ? physics_body(play.physics, runtime_object_index(object)) : NULL;
    return found ? physics_layers(play.physics, body ? body->layer : found->layer) : 0;
}

// --- terrain ------------------------------------------------------------------------------------------

// An object's terrain, and how to go to its space and back.
typedef struct
{
    Terrain* terrain;
    const SceneObject* object;
    WorldPos origin;         // the object's position : the matrices are around it
    Mat4 to_world;
    Mat4 to_local;
    float scale;             // the mean one : brushes stay round
} PlacedTerrain;

static int find_terrain(ObjectId id, PlacedTerrain* out)
{
    out->object = find_object(id);
    out->terrain = out->object && out->object->terrain[0] ? assets_terrain(out->object->terrain) : NULL;

    if (!out->terrain)
    {
        return 0;
    }

    const float* scale = out->object->scale;
    out->origin = world_from_array(out->object->position);
    out->to_world = scene_object_matrix(out->object, out->origin);
    out->to_local = mat4_inverse(out->to_world);
    out->scale = (SDL_fabsf(scale[0]) + SDL_fabsf(scale[1]) + SDL_fabsf(scale[2])) / 3.0f;
    return out->scale > 0.0f;
}

static Vec3 transform(const Mat4* matrix, Vec3 v, float w)
{
    float out[4];
    mat4_transform(*matrix, v.x, v.y, v.z, w, out);
    return vec3(out[0], out[1], out[2]);
}

static Vec3 to_terrain(const PlacedTerrain* placed, WorldPos point)
{
    return transform(&placed->to_local, world_sub(point, placed->origin), 1.0f);
}

static int terrain_api_sculpt(ObjectId object, const TerrainBrush* brush)
{
    PlacedTerrain placed;

    if (!find_terrain(object, &placed))
    {
        return 0;
    }

    TerrainPatch* patch = runtime_terrain_patch(placed.object->terrain);

    if (!patch)
    {
        return 0; // it couldn't be put back
    }

    TerrainBrush local = *brush;
    local.center = to_terrain(&placed, world_from_vec3(brush->center));
    local.target = to_terrain(&placed, world_from_vec3(brush->target));
    local.normal = transform(&placed.to_local, brush->normal, 0.0f);
    local.radius = brush->radius / placed.scale;

    if (brush->mode == TERRAIN_BRUSH_RAISE || brush->mode == TERRAIN_BRUSH_NOISE)
    {
        local.strength = brush->strength / placed.scale; // meters
    }

    return terrain_apply_brush(placed.terrain, &local, patch);
}

static float terrain_api_distance(ObjectId object, WorldPos point)
{
    PlacedTerrain placed;
    return find_terrain(object, &placed) ? terrain_distance(placed.terrain, to_terrain(&placed, point)) * placed.scale : 0.0f;
}

static Vec3 terrain_api_up(ObjectId object, WorldPos point)
{
    PlacedTerrain placed;

    if (!find_terrain(object, &placed))
    {
        return vec3(0.0f, 1.0f, 0.0f);
    }

    Vec3 up = terrain_up(placed.terrain, to_terrain(&placed, point));
    return vec3_normalize(transform(&placed.to_world, up, 0.0f));
}

static int terrain_api_raycast(ObjectId object, WorldPos from, WorldPos to, ScriptHit* out)
{
    PlacedTerrain placed;
    SDL_zerop(out);

    if (!find_terrain(object, &placed))
    {
        return 0;
    }

    Vec3 origin = to_terrain(&placed, from);
    Vec3 way = transform(&placed.to_local, world_sub(to, from), 0.0f);
    float length = vec3_length(way);
    float distance;
    Vec3 normal;

    if (length < 1e-6f || !terrain_raycast(placed.terrain, origin, vec3_scale(way, 1.0f / length), length, &distance, &normal))
    {
        return 0;
    }

    // Normals go the other way through the scale.
    Mat4 to_normals = mat4_transpose(placed.to_local);
    out->object = object;
    out->point = world_add(from, vec3_scale(world_sub(to, from), distance / length));
    out->normal = vec3_normalize(transform(&to_normals, normal, 0.0f));
    out->distance = (float)world_distance(out->point, from);
    return 1;
}

static int terrain_api_layer(ObjectId object, WorldPos point, float out_weights[TERRAIN_LAYERS])
{
    PlacedTerrain placed;
    float weights[TERRAIN_LAYERS];
    int best = -1;
    SDL_zeroa(weights);

    if (find_terrain(object, &placed))
    {
        Vec3 local = to_terrain(&placed, point);
        terrain_surface_weights(placed.terrain, terrain_to_voxels(placed.terrain, local), terrain_normal(placed.terrain, local), weights);
        best = 0;
    }

    for (int i = 0; i < TERRAIN_LAYERS; i++)
    {
        best = best >= 0 && weights[i] > weights[best] ? i : best;

        if (out_weights)
        {
            out_weights[i] = weights[i];
        }
    }

    return best;
}

// --- animation ----------------------------------------------------------------------------------------

static const AnimRig* find_rig(ObjectId object)
{
    const SceneObject* found = find_object(object);
    const ModelAsset* model = found && found->model[0] ? assets_model(found->model) : NULL;
    return model ? model->rig : NULL;
}

static void animation_play(ObjectId object, const char* clip, int loop, float fade)
{
    SceneObject* found = find_object(object);

    if (found)
    {
        if (!found->animation[0])
        {
            runtime_touch(runtime_object_index(object)); // it wasn't drawn as something animated
        }

        scene_animation_play(found, runtime_object_index(object), clip, loop, fade);
    }
}

static void animation_stop(ObjectId object)
{
    animation_play(object, "", 1, 0.0f);
}

static const char* animation_clip(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found ? found->animation : "";
}

static float animation_time(ObjectId object)
{
    int index = runtime_object_index(object);
    return index >= 0 ? scene_animation_time(index) : 0.0f;
}

static void animation_set_time(ObjectId object, float seconds)
{
    int index = runtime_object_index(object);

    if (index >= 0)
    {
        scene_animation_set_time(index, seconds);
    }
}

static void animation_set_speed(ObjectId object, float speed)
{
    SceneObject* found = find_object(object);

    if (found)
    {
        found->animation_speed = speed;
    }
}

static int animation_finished(ObjectId object)
{
    int index = runtime_object_index(object);
    return index >= 0 && scene_animation_finished(index);
}

static int animation_clip_count(ObjectId object)
{
    const AnimRig* rig = find_rig(object);
    return rig ? rig->clip_count : 0;
}

static const char* animation_clip_name(ObjectId object, int index)
{
    const AnimRig* rig = find_rig(object);
    return rig && index >= 0 && index < rig->clip_count ? rig->clips[index].name : "";
}

static float animation_duration(ObjectId object, const char* clip)
{
    const AnimRig* rig = find_rig(object);
    int index = rig ? anim_rig_find_clip(rig, clip) : -1;
    return index >= 0 ? rig->clips[index].duration : 0.0f;
}

static int animation_node(ObjectId object, const char* name, WorldPos origin, Mat4* out_matrix)
{
    const SceneObject* found = find_object(object);
    Mat4 node;

    if (!found || !scene_animation_node(found, runtime_object_index(object), name, &node))
    {
        *out_matrix = mat4_identity();
        return 0;
    }

    *out_matrix = mat4_multiply(scene_object_matrix(found, origin), node);
    return 1;
}

// --- camera -------------------------------------------------------------------------------------------

static void camera_set(const SceneCamera* camera)
{
    if (play.scene)
    {
        play.camera = *camera;
        play.has_camera = 1;
    }
}

static void camera_get(SceneCamera* out)
{
    SDL_zerop(out);

    if (play.scene && play.has_camera)
    {
        *out = play.camera;
    }
    else if (play.scene && play.has_view)
    {
        out->eye = world_add(play.view.origin, play.view.eye);
        out->target = world_add(play.view.origin, play.view.target);
        out->orthographic = play.view.orthographic;
        out->half_height = play.view.half_height;
        out->field_of_view = play.view.field_of_view;
        out->view_distance = play.view.far_plane;
    }
}

static void camera_release(void)
{
    play.has_camera = 0;
}

static WorldPos camera_orbit(WorldPos target, float yaw, float pitch, float distance)
{
    return scene_view_orbit(target, yaw * SDL_PI_F / 180.0f, pitch * SDL_PI_F / 180.0f, distance);
}

static void camera_size(float* out_width, float* out_height)
{
    *out_width = play.has_view ? play.view.area[2] : 0.0f;
    *out_height = play.has_view ? play.view.area[3] : 0.0f;
}

static int camera_to_screen(WorldPos point, float* out_x, float* out_y)
{
    float position[2] = { 0.0f, 0.0f };
    int visible = play.has_view && scene_view_to_screen(&play.view, point, position);
    *out_x = position[0];
    *out_y = position[1];
    return visible;
}

static void camera_ray(float x, float y, WorldPos* out_origin, Vec3* out_direction)
{
    scene_view_ray(&play.view, x, y, out_origin, out_direction);
}

// --- audio --------------------------------------------------------------------------------------------

static SoundId audio_api_play(ObjectId object, const char* path, float volume, unsigned flags)
{
    return play.scene ? runtime_play_sound(object, path, volume, flags, 0) : 0;
}

static void audio_api_stop(SoundId id)
{
    RuntimeSound* sound = runtime_find_sound(id);

    if (sound)
    {
        audio_stop(sound->voice);
        sound->voice = NULL;
    }
}

static int audio_api_is_playing(SoundId id)
{
    const RuntimeSound* sound = runtime_find_sound(id);
    return sound && audio_is_playing(sound->voice);
}

static SoundId audio_api_object_sound(ObjectId object)
{
    for (int i = 0; i < RUNTIME_MAX_SOUNDS; i++)
    {
        const RuntimeSound* sound = &play.sounds[i];

        if (sound->voice && sound->is_component && sound->object == object)
        {
            return ((SoundId)sound->generation << 16) | (SoundId)(i + 1);
        }
    }

    return 0;
}

static void audio_api_set_volumes(float master, float music, float sounds)
{
    if (play.scene)
    {
        audio_set_volumes(master, music, sounds);
    }
}

// --- input --------------------------------------------------------------------------------------------

static int key_in(const RuntimeInput* input, Scancode key)
{
    return key > SCANCODE_UNKNOWN && key < SCANCODE_COUNT && input->keys[key];
}

static int button_in(const RuntimeInput* input, MouseButton button)
{
    return button >= 0 && button < MOUSE_BUTTON_COUNT && input->buttons[button];
}

static int input_api_key_down(Scancode key)
{
    return key_in(&play.input, key);
}

static int input_api_key_pressed(Scancode key)
{
    return key_in(&play.input, key) && !key_in(&play.previous_input, key);
}

static int input_api_key_released(Scancode key)
{
    return !key_in(&play.input, key) && key_in(&play.previous_input, key);
}

static int input_api_mouse_down(MouseButton button)
{
    return button_in(&play.input, button);
}

static int input_api_mouse_pressed(MouseButton button)
{
    return button_in(&play.input, button) && !button_in(&play.previous_input, button);
}

static int input_api_mouse_released(MouseButton button)
{
    return !button_in(&play.input, button) && button_in(&play.previous_input, button);
}

static void input_api_mouse_motion(float* out_x, float* out_y)
{
    *out_x = play.input.mouse_dx;
    *out_y = play.input.mouse_dy;
}

static void input_api_mouse_position(float* out_x, float* out_y)
{
    *out_x = play.input.mouse_x - (play.has_view ? play.view.area[0] : 0.0f);
    *out_y = play.input.mouse_y - (play.has_view ? play.view.area[1] : 0.0f);
}

static float input_api_mouse_wheel(void)
{
    return play.input.mouse_wheel;
}

static void input_api_capture_mouse(int capture)
{
    play.wants_mouse = capture != 0;
}

// --- world --------------------------------------------------------------------------------------------

static void world_api_set_source(ObjectId object, float distance)
{
    if (find_object(object))
    {
        streaming_set_source(object, distance);
    }
}

static uint32_t world_api_id(ObjectId object)
{
    const SceneObject* found = find_object(object);
    return found ? found->world_id : 0;
}

static ObjectId world_api_find(uint32_t id)
{
    for (int i = 0; id && play.scene && i < play.scene->count; i++)
    {
        if (play.scene->objects[i].world_id == id && play.scene->objects[i].state != SCENE_OBJECT_DESTROYED)
        {
            return runtime_object_id(i);
        }
    }

    return 0;
}

// --- build --------------------------------------------------------------------------------------------

static int build_start(const char* output, ScriptLink link)
{
    return scripts_host()->start_build && scripts_host()->start_build(output, (int)link);
}

static int build_add_scene(ScriptBuild* build, const char* path)
{
    for (int i = 0; i < build->scene_count; i++)
    {
        if (SDL_strcmp(build->scenes[i], path) == 0)
        {
            return 1;
        }
    }

    if (build->scene_count == SCRIPT_BUILD_MAX_SCENES || SDL_strlen(path) >= SCENE_PATH_SIZE)
    {
        return 0;
    }

    SDL_snprintf(build->scenes[build->scene_count++], SCENE_PATH_SIZE, "%s", path);
    return 1;
}

static int build_add_asset(ScriptBuild* build, const char* path)
{
    (void)build;
    return scripts_host()->add_asset && scripts_host()->add_asset(path);
}

static int build_add_file(ScriptBuild* build, const char* source, const char* destination)
{
    (void)build;
    return scripts_host()->add_file && scripts_host()->add_file(source, destination);
}

// --- The table ----------------------------------------------------------------------------------------

static const ScriptEngine table = {
    .game = {
        .log = game_log,
        .time = game_time,
        .time_scale = game_time_scale,
        .set_time_scale = game_set_time_scale,
        .in_editor = game_in_editor,
        .headless = game_headless,
        .scene = game_scene,
        .load_scene = game_load_scene,
        .quit = game_quit
    },
    .object = {
        .find = object_find,
        .find_from = object_find_from,
        .next = object_next,
        .exists = object_exists,
        .get = object_get,
        .edit = object_edit,
        .edit_scene = object_edit_scene,
        .position = object_position,
        .rotation = object_rotation,
        .scale = object_scale,
        .set_position = object_set_position,
        .set_rotation = object_set_rotation,
        .set_scale = object_set_scale,
        .matrix = object_matrix,
        .point = object_point,
        .direction = object_direction,
        .extent = object_extent,
        .is_active = object_is_active,
        .set_active = object_set_active,
        .spawn = object_spawn,
        .defaults = object_defaults,
        .destroy = object_destroy
    },
    .script = {
        .data = script_data,
        .add = script_add,
        .remove = script_remove,
        .send = script_send
    },
    .physics = {
        .default_body = body_default,
        .set_body = body_set,
        .body = body_get,
        .remove_body = body_remove,
        .move_to = body_move_to,
        .velocity = body_velocity,
        .velocity_at = body_velocity_at,
        .angular_velocity = body_angular_velocity,
        .set_velocity = body_set_velocity,
        .set_angular_velocity = body_set_angular_velocity,
        .mass = body_mass,
        .add_impulse = body_add_impulse,
        .add_force = body_add_force,
        .add_torque = body_add_torque,
        .add_angular_impulse = body_add_angular_impulse,
        .gravity = world_gravity,
        .set_gravity = world_set_gravity,
        .gravity_at = world_gravity_at,
        .cast = world_cast,
        .overlap = world_overlap,
        .find_layer = world_find_layer,
        .layers = world_layers
    },
    .terrain = {
        .sculpt = terrain_api_sculpt,
        .distance = terrain_api_distance,
        .up = terrain_api_up,
        .raycast = terrain_api_raycast,
        .layer = terrain_api_layer
    },
    .animation = {
        .play = animation_play,
        .stop = animation_stop,
        .clip = animation_clip,
        .time = animation_time,
        .set_time = animation_set_time,
        .set_speed = animation_set_speed,
        .finished = animation_finished,
        .clip_count = animation_clip_count,
        .clip_name = animation_clip_name,
        .duration = animation_duration,
        .node = animation_node
    },
    .camera = {
        .set = camera_set,
        .get = camera_get,
        .release = camera_release,
        .orbit = camera_orbit,
        .size = camera_size,
        .to_screen = camera_to_screen,
        .ray = camera_ray
    },
    .audio = {
        .play = audio_api_play,
        .stop = audio_api_stop,
        .is_playing = audio_api_is_playing,
        .object_sound = audio_api_object_sound,
        .set_volumes = audio_api_set_volumes
    },
    .input = {
        .key_down = input_api_key_down,
        .key_pressed = input_api_key_pressed,
        .key_released = input_api_key_released,
        .key_label = input_key_label,
        .mouse_down = input_api_mouse_down,
        .mouse_pressed = input_api_mouse_pressed,
        .mouse_released = input_api_mouse_released,
        .mouse_motion = input_api_mouse_motion,
        .mouse_position = input_api_mouse_position,
        .mouse_wheel = input_api_mouse_wheel,
        .capture_mouse = input_api_capture_mouse
    },
    .world = {
        .is_partitioned = scene_streaming_active,
        .set_source = world_api_set_source,
        .remove_source = streaming_remove_source,
        .is_loaded = scene_streaming_is_loaded,
        .id = world_api_id,
        .find = world_api_find
    },
    .build = {
        .start = build_start,
        .add_scene = build_add_scene,
        .add_asset = build_add_asset,
        .add_file = build_add_file
    }
};

const ScriptEngine* engine = &table;
