#include "scene/scene_impostor.h"

#include <SDL3/SDL.h>

#include "assets/assets.h"
#include "scene/scene_lighting.h"
#include "scene/scene_terrain.h"

#define FADE_LENGTH 0.1f // of the distance
#define CLOSEST 2.0f     // radii : closer, the views are too far from each other, whatever their size
#define CACHE_SIZE 2048  // a power of two

static int previewed = -1;

int scene_impostor_possible(const SceneObject* object)
{
    return object->mesh || (object->model[0] && !object->animation[0]) || object->terrain[0];
}

// --- What an object looks like ------------------------------------------------------------------------------

// Numbers are compared as text : in a file, they only have so many digits. That takes time, and the editor asks for it at
// each frame : done once for the same data.
typedef struct
{
    uint64_t data;
    uint64_t look;
} CachedLook;

static CachedLook cache[CACHE_SIZE];

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = data;

    for (; size >= 8; size -= 8, bytes += 8)
    {
        uint64_t word;
        SDL_memcpy(&word, bytes, 8);
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }

    for (; size > 0; size--, bytes++)
    {
        hash = (hash ^ *bytes) * 1099511628211ull;
    }

    return hash;
}

static uint64_t hash_text(uint64_t hash, const char* text)
{
    do
    {
        hash = (hash ^ (uint8_t)*text) * 1099511628211ull;
    } while (*text++);

    return hash;
}

static uint64_t hash_numbers(uint64_t hash, const float* values, int count)
{
    for (int i = 0; i < count; i++)
    {
        char text[32];
        SDL_snprintf(text, sizeof(text), "%g", values[i]);
        hash = hash_text(hash, text);
    }

    return hash;
}

static uint64_t hash_surface(uint64_t hash, const PbrMaterial* material)
{
    const int flags[2] = { material->ignore_vertex_color, material->normal_y_down };
    hash = hash_numbers(hash, material->base_color, 4);
    hash = hash_numbers(hash, material->emissive, 3);
    hash = hash_numbers(hash, &material->metallic, 1);
    hash = hash_numbers(hash, &material->roughness, 1);
    hash = hash_numbers(hash, &material->normal_scale, 1);
    hash = hash_numbers(hash, &material->occlusion_strength, 1);
    hash = hash_numbers(hash, &material->alpha_cutoff, 1);
    hash = hash_numbers(hash, material->uv_scale, 2);
    hash = hash_numbers(hash, material->uv_offset, 2);
    return hash_bytes(hash, flags, sizeof(flags));
}

// A surface known by its path : its textures' too.
static uint64_t hash_material(uint64_t hash, const char* path)
{
    const MaterialAsset* material = material_is_asset(path) ? assets_material(path) : NULL;
    PbrMaterial surface;
    hash = hash_text(hash, path);

    if (material)
    {
        assets_surface(path, &surface);
        hash = hash_surface(hash, &surface);
        hash = hash_text(hash, material->albedo_texture);
        hash = hash_text(hash, material->normal_texture);
        hash = hash_text(hash, material->metallic_roughness_texture);
        hash = hash_text(hash, material->emissive_texture);
        hash = hash_text(hash, material->occlusion_texture);
    }

    return hash;
}

// Everything that compute_look() reads, as it is in memory.
static uint64_t hash_data(const SceneObject* object, const ModelAsset* model, const LevelMesh* level)
{
    uint64_t hash = 14695981039346656037ull;
    size_t start = offsetof(SceneObject, override_material);
    hash = hash_bytes(hash, object->model, sizeof(object->model));
    hash = hash_bytes(hash, (const uint8_t*)object + start, offsetof(SceneObject, light_type) - start);

    if (object->override_material && object->material[0] && assets_material(object->material))
    {
        hash = hash_bytes(hash, assets_material(object->material), sizeof(MaterialAsset));
    }

    if (model)
    {
        hash = hash_bytes(hash, model->submeshes, sizeof(ModelSubmesh) * (size_t)model->submesh_count);
        hash = hash_bytes(hash, model->materials, sizeof(PbrMaterial) * (size_t)model->material_count);
        return hash_bytes(hash, &model->vertex_count, sizeof(model->vertex_count));
    }

    for (int p = 0; level && p < level->part_count; p++)
    {
        const LevelMeshPart* part = &level->parts[p];
        const MaterialAsset* material = material_is_asset(part->material) ? assets_material(part->material) : NULL;
        hash = hash_bytes(hash, &part->index_count, sizeof(part->index_count));
        hash = hash_text(hash, part->material);
        hash = material ? hash_bytes(hash, material, sizeof(*material)) : hash;
    }

    return level ? hash_bytes(hash, &level->shape, sizeof(level->shape)) : hash;
}

static uint64_t compute_look(const SceneObject* object, const ModelAsset* model, const LevelMesh* level)
{
    uint64_t hash = 14695981039346656037ull;

    if (model)
    {
        hash = hash_text(hash, object->model);
        hash = hash_bytes(hash, &model->vertex_count, sizeof(model->vertex_count));

        for (int s = 0; s < model->submesh_count; s++)
        {
            const ModelSubmesh* submesh = &model->submeshes[s];
            hash = hash_bytes(hash, &submesh->index_count, sizeof(submesh->index_count));
            hash = hash_numbers(hash, submesh->bounds, 6);
            hash = hash_surface(hash, &model->materials[submesh->material]);
        }
    }
    else
    {
        hash = hash_bytes(hash, &level->shape, sizeof(level->shape));

        for (int p = 0; p < level->part_count; p++)
        {
            // Only the editor has those : a game wouldn't find the same.
            if (!level->parts[p].tool)
            {
                hash = hash_bytes(hash, &level->parts[p].index_count, sizeof(level->parts[p].index_count));
                hash = hash_material(hash, level->parts[p].material);
            }
        }
    }

    if (object->override_material && object->material[0])
    {
        hash = hash_material(hash, object->material);
    }
    else if (object->override_material)
    {
        hash = hash_numbers(hash, object->base_color, 4);
        hash = hash_numbers(hash, object->emissive, 3);
        hash = hash_numbers(hash, &object->metallic, 1);
        hash = hash_numbers(hash, &object->roughness, 1);
        hash = hash_numbers(hash, object->uv_scale, 2);
        hash = hash_text(hash, object->albedo_texture);
        hash = hash_text(hash, object->normal_texture);
        hash = hash_text(hash, object->metallic_roughness_texture);
    }

    return hash | 1u;
}

uint64_t scene_impostor_look(const SceneObject* object)
{
    if (object->terrain[0] && !object->mesh && !object->model[0])
    {
        const Terrain* terrain = assets_terrain(object->terrain);
        return terrain ? scene_terrain_look(terrain) : 0;
    }

    const LevelMesh* level = object->mesh ? assets_level_mesh(object->mesh) : NULL;
    const ModelAsset* model = !object->mesh && object->model[0] ? assets_model(object->model) : NULL;

    if (!model && !(level && level->mesh))
    {
        return 0;
    }

    uint64_t data = hash_data(object, model, level) | 1u;
    CachedLook* cached = &cache[(data >> 20) & (CACHE_SIZE - 1)];

    if (cached->data != data)
    {
        cached->data = data;
        cached->look = compute_look(object, model, level);
    }

    return cached->look;
}

uint64_t scene_impostor_light(const SceneObject* object)
{
    if (!scene_lighting_active())
    {
        return 0;
    }

    int has = 0;

    if (object->terrain[0] && !object->mesh && !object->model[0])
    {
        const Terrain* terrain = assets_terrain(object->terrain);
        has = terrain && scene_terrain_lightmapped(object, terrain);
    }
    else
    {
        const LevelMesh* level = object->mesh ? assets_level_mesh(object->mesh) : NULL;
        const ModelAsset* model = !object->mesh && object->model[0] ? assets_model(object->model) : NULL;
        int part_count = level ? level->part_count : model ? model->submesh_count : 0;

        for (int p = 0; p < part_count && !has; p++)
        {
            Render3DDrawOptions options;
            scene_lighting_options(object, level ? level->vertex_count : model->vertex_count, p, level ? level->detail : model->detail, 0, &options);
            has = options.lightmap != NULL;
        }
    }

    // The object's own : another one, as similar as it may be, isn't lit the same.
    return has ? ((uint64_t)bake_id(scene_lighting()->bake) << 32) | bake_key(object->name) : 0;
}

// --- When it's drawn ------------------------------------------------------------------------------------------

static void placed_sphere(const ImpostorHeader* impostor, const Mat4* matrix, Vec3* out_center, float* out_radius)
{
    const float* m = matrix->m;
    float center[4];
    mat4_transform(*matrix, impostor->center[0], impostor->center[1], impostor->center[2], 1.0f, center);
    *out_center = vec3(center[0], center[1], center[2]);

    float scale = SDL_max(vec3_length(vec3(m[0], m[4], m[8])), SDL_max(vec3_length(vec3(m[1], m[5], m[9])), vec3_length(vec3(m[2], m[6], m[10]))));
    *out_radius = impostor->radius * scale;
}

// How many pixels of the view a meter is, 1 m away ; orthographic : anywhere.
static float pixels_per_meter(const SceneView* view)
{
    return view->orthographic ? view->window[1] / SDL_max(2.0f * view->half_height, 1e-3f) :
        view->window[1] * 0.5f / SDL_tanf(view->field_of_view * 0.5f * SDL_PI_F / 180.0f);
}

float scene_impostor_distance(const SceneObject* object, const ImpostorHeader* impostor, const Mat4* matrix, const SceneView* view)
{
    Vec3 center;
    float radius;
    placed_sphere(impostor, matrix, &center, &radius);
    float distance = object->impostor_distance > 0.0f ? object->impostor_distance :
        2.0f * radius * pixels_per_meter(view) / (float)impostor->frame_size;
    return SDL_max(distance, radius * CLOSEST);
}

float scene_impostor_fade(const SceneObject* object, const ImpostorHeader* impostor, const Mat4* matrix, const SceneView* view)
{
    Vec3 center;
    float radius;
    placed_sphere(impostor, matrix, &center, &radius);

    // Seen from everywhere at the same size : only that tells.
    if (view->orthographic)
    {
        return 2.0f * radius * pixels_per_meter(view) <= (float)impostor->frame_size ? 1.0f : 0.0f;
    }

    float start = scene_impostor_distance(object, impostor, matrix, view);
    return SDL_clamp((vec3_length(vec3_sub(center, view->eye)) / start - 1.0f) / FADE_LENGTH, 0.0f, 1.0f);
}

void scene_impostor_preview(int object)
{
    previewed = object;
}

int scene_impostor_previewed(void)
{
    return previewed;
}
