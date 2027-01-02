#include "hlod/hlod_data.h"

#include <SDL3/SDL.h>

// The screen that errors are measured on : 1080 pixels for a vertical field of view of 50 degrees (SCENE_FIELD_OF_VIEW).
#define SCREEN_HEIGHT 1080.0f
#define HALF_ANGLE_TANGENT 0.4663077f

void hlod_default_settings(HlodSettings* settings)
{
    SDL_zerop(settings);
    settings->cell_size = 32.0f;
    settings->distance = 96.0f;
    settings->pixel_error = 1.0f;
    settings->max_texture_size = 1024;
    settings->foliage = 1;
}

float hlod_pixels_per_radian(void)
{
    return SCREEN_HEIGHT * 0.5f / HALF_ANGLE_TANGENT;
}

float hlod_level_error(const HlodSettings* settings, int level)
{
    return settings->distance * (float)(1 << level) * settings->pixel_error / hlod_pixels_per_radian();
}

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
    }

    return hash;
}

static uint64_t hash_text(uint64_t hash, const char* text)
{
    return hash_bytes(hash, text, SDL_strlen(text) + 1);
}

uint64_t hlod_object_key(const SceneObject* object, int mesh_vertex_count, const float mesh_bounds[6])
{
    uint64_t hash = hash_text(14695981039346656037ull, object->name);

    for (int axis = 0; axis < 3; axis++)
    {
        double position = object->position[axis];
        hash = hash_bytes(hash, &position, sizeof(position));
    }

    hash = hash_bytes(hash, object->rotation, sizeof(object->rotation));
    hash = hash_bytes(hash, object->scale, sizeof(object->scale));
    hash = hash_text(hash, object->model);
    hash = hash_text(hash, object->terrain);

    if (object->mesh)
    {
        hash = hash_bytes(hash, &mesh_vertex_count, sizeof(mesh_vertex_count));
        hash = hash_bytes(hash, mesh_bounds, sizeof(float) * 6);
    }

    if (object->override_material)
    {
        hash = hash_text(hash, object->material);
        hash = hash_bytes(hash, object->base_color, sizeof(object->base_color));
        hash = hash_bytes(hash, object->emissive, sizeof(object->emissive));
        hash = hash_bytes(hash, &object->metallic, sizeof(object->metallic));
        hash = hash_bytes(hash, &object->roughness, sizeof(object->roughness));
        hash = hash_bytes(hash, object->uv_scale, sizeof(object->uv_scale));
        hash = hash_text(hash, object->albedo_texture);
        hash = hash_text(hash, object->normal_texture);
        hash = hash_text(hash, object->metallic_roughness_texture);
    }

    return hash;
}

uint64_t hlod_chunk_key(uint64_t object_key, uint32_t mesh_hash)
{
    return hash_bytes(object_key, &mesh_hash, sizeof(mesh_hash));
}

uint32_t hlod_layout(void)
{
    const uint32_t sizes[] = { sizeof(HlodHeader), sizeof(HlodNode), sizeof(HlodMember), sizeof(HlodMesh), sizeof(MeshVertex), HLOD_TEXTURE_COUNT };
    return (uint32_t)hash_bytes(14695981039346656037ull, sizes, sizeof(sizes));
}

size_t hlod_header_size(const HlodHeader* header)
{
    return sizeof(HlodHeader) + sizeof(HlodNode) * (size_t)header->node_count + sizeof(HlodMember) * (size_t)header->member_count;
}

int hlod_header_valid(const HlodHeader* header, size_t size)
{
    return size >= sizeof(HlodHeader) && SDL_memcmp(header->magic, HLOD_MAGIC, sizeof(header->magic)) == 0 && header->layout == hlod_layout() &&
        header->node_count >= 0 && header->member_count >= 0 && header->root_count >= 0 && header->root_count <= header->node_count &&
        size >= hlod_header_size(header);
}

float hlod_node_distance(const HlodNode* node, const double point[3])
{
    double sum = 0.0;

    for (int axis = 0; axis < 3; axis++)
    {
        double p = point[axis] - node->corner[axis];
        double outside = SDL_max(SDL_max(node->bounds[axis] - p, p - node->bounds[axis + 3]), 0.0);
        sum += outside * outside;
    }

    return (float)SDL_sqrt(sum);
}
