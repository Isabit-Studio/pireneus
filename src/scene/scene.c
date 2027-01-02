#include "scene/scene.h"

#include <SDL3/SDL.h>
#include <stddef.h>

#include "bake/bake_data.h"
#include "hlod/hlod_data.h"

#define DEG_TO_RAD (SDL_PI_F / 180.0f)
#define RAD_TO_DEG (180.0f / SDL_PI_F)

void scene_init(Scene* scene)
{
    SDL_memset(&scene->count, 0, sizeof(Scene) - offsetof(Scene, count)); // objects are initialized as they're added
    scene->selected = -1;
    scene->sun_yaw = 0.8f;
    scene->sun_pitch = 0.75f;
    scene->sun_intensity = 1.0f;
    scene->use_environment_sun = 1;
    scene->clouds.density = 0.6f;
    scene->clouds.altitude = 1500.0f;
    scene->clouds.scale = 900.0f;
    scene->clouds.wind[0] = 8.0f;
    scene->clouds.wind[1] = 3.0f;
    scene->clouds.shadows = 0.6f;
    scene->partition.cell_size = 64.0f;
    scene->partition.load_distance = 192.0f;
    scene->partition.view_distance = 500.0f;
    hlod_default_settings(&scene->hlod);
}

void scene_object_init(SceneObject* object, const char* name)
{
    SDL_zerop(object);
    SDL_snprintf(object->name, sizeof(object->name), "%s", name);
    object->scale[0] = object->scale[1] = object->scale[2] = 1.0f;
    object->animation_speed = 1.0f;
    object->animation_loop = 1;
    object->sprite_size[0] = object->sprite_size[1] = 1.0f;
    object->tile_size = 1.0f;
    object->base_color[0] = object->base_color[1] = object->base_color[2] = object->base_color[3] = 1.0f;
    object->roughness = 0.5f;
    object->uv_scale[0] = object->uv_scale[1] = 1.0f;
    object->density = 1.0f;
    object->friction = 0.6f;
    object->audio_volume = 1.0f;
    object->light_color[0] = object->light_color[1] = object->light_color[2] = 1.0f;
    object->light_intensity = 10.0f;
    object->light_range = 10.0f;
    object->light_spot_angle = 60.0f;
    object->light_spot_softness = 0.3f;
    object->light_mode = SCENE_LIGHT_MIXED;
    object->probe_box[0] = object->probe_box[1] = object->probe_box[2] = 10.0f;
    object->probe_blend = 1.0f;
    object->probe_resolution = 128;
    object->probe_volume_size[0] = object->probe_volume_size[2] = 10.0f;
    object->probe_volume_size[1] = 5.0f;
    object->probe_volume_levels[1] = BAKE_MAX_PROBE_LEVELS - 1;
}

int scene_object_is_static(const SceneObject* object)
{
    if (object->static_mode == SCENE_STATIC_NEVER || object->animation[0] || (object->body_type != SCENE_BODY_NONE && object->body_type != SCENE_BODY_STATIC))
    {
        return 0;
    }

    return object->static_mode == SCENE_STATIC_ALWAYS || !object->scripts[0].name[0];
}

int scene_object_is_static_for(const SceneObject* object, int use)
{
    return !(object->static_exclude & use) && scene_object_is_static(object);
}

int scene_object_script_count(const SceneObject* object)
{
    int count = 0;

    while (count < SCENE_MAX_SCRIPTS && object->scripts[count].name[0])
    {
        count++;
    }

    return count;
}

SceneScript* scene_object_find_script(SceneObject* object, const char* name)
{
    int count = scene_object_script_count(object);

    for (int i = 0; i < count; i++)
    {
        if (SDL_strcmp(object->scripts[i].name, name) == 0)
        {
            return &object->scripts[i];
        }
    }

    return NULL;
}

SceneScript* scene_object_add_script(SceneObject* object, const char* name)
{
    int count = scene_object_script_count(object);

    if (count == SCENE_MAX_SCRIPTS || !name[0])
    {
        return NULL;
    }

    SceneScript* script = &object->scripts[count];
    SDL_zerop(script);
    SDL_snprintf(script->name, sizeof(script->name), "%s", name);
    return script;
}

void scene_object_remove_script(SceneObject* object, int index)
{
    int count = scene_object_script_count(object);

    if (index < 0 || index >= count)
    {
        return;
    }

    SDL_memmove(&object->scripts[index], &object->scripts[index + 1], sizeof(SceneScript) * (size_t)(count - index - 1));
    SDL_zero(object->scripts[count - 1]);
}

void scene_rotation_from_euler(const float degrees[3], float out[9])
{
    float cx = SDL_cosf(degrees[0] * DEG_TO_RAD), sx = SDL_sinf(degrees[0] * DEG_TO_RAD);
    float cy = SDL_cosf(degrees[1] * DEG_TO_RAD), sy = SDL_sinf(degrees[1] * DEG_TO_RAD);
    float cz = SDL_cosf(degrees[2] * DEG_TO_RAD), sz = SDL_sinf(degrees[2] * DEG_TO_RAD);

    // R = Rz * Ry * Rx, the convention of ImGuizmo's RecomposeMatrixFromComponents().
    out[0] = cz * cy;
    out[1] = cz * sy * sx - sz * cx;
    out[2] = cz * sy * cx + sz * sx;
    out[3] = sz * cy;
    out[4] = sz * sy * sx + cz * cx;
    out[5] = sz * sy * cx - cz * sx;
    out[6] = -sy;
    out[7] = cy * sx;
    out[8] = cy * cx;
}

void scene_euler_from_rotation(const float r[9], float out_degrees[3])
{
    out_degrees[0] = RAD_TO_DEG * SDL_atan2f(r[7], r[8]);
    out_degrees[1] = RAD_TO_DEG * SDL_atan2f(-r[6], SDL_sqrtf(r[7] * r[7] + r[8] * r[8]));
    out_degrees[2] = RAD_TO_DEG * SDL_atan2f(r[3], r[0]);
}

Mat4 scene_object_matrix(const SceneObject* object, WorldPos origin)
{
    float r[9];
    scene_rotation_from_euler(object->rotation, r);

    const float* s = object->scale;
    Vec3 t = world_sub(world_from_array(object->position), origin);

    Mat4 m = { {
        r[0] * s[0], r[1] * s[1], r[2] * s[2], t.x,
        r[3] * s[0], r[4] * s[1], r[5] * s[2], t.y,
        r[6] * s[0], r[7] * s[1], r[8] * s[2], t.z,
        0.0f, 0.0f, 0.0f, 1.0f
    } };

    return m;
}
