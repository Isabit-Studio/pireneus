#include "assets/assets.h"

#include <SDL3/SDL.h>

static const AssetSource* source;

void assets_set_source(const AssetSource* new_source)
{
    source = new_source;
}

const ModelAsset* assets_model(const char* path)
{
    return source && path[0] ? source->model(path) : NULL;
}

const LevelMesh* assets_level_mesh(uint32_t handle)
{
    return source && handle ? source->level_mesh(handle) : NULL;
}

Texture* assets_texture(const char* path, int srgb)
{
    return source && path[0] ? source->texture(path, srgb) : NULL;
}

Texture* assets_sprite(const char* path, int* out_width, int* out_height)
{
    return source && path[0] ? source->sprite(path, out_width, out_height) : NULL;
}

const Environment* assets_environment(const char* path)
{
    return source && path[0] ? source->environment(path) : NULL;
}

const Environment* assets_sky(const float sun_direction[3])
{
    return source ? source->sky(sun_direction) : NULL;
}

const MaterialAsset* assets_material(const char* path)
{
    return source && path[0] ? source->material(path) : NULL;
}

const PhysicsMaterial* assets_physics_material(const char* path)
{
    return source && path[0] ? source->physics_material(path) : NULL;
}

const TiledMap* assets_tilemap(const char* path)
{
    return source && path[0] ? source->tilemap(path) : NULL;
}

const Impostor* assets_impostor(const char* path)
{
    return source && path[0] ? source->impostor(path) : NULL;
}

Terrain* assets_terrain(const char* path)
{
    return source && path[0] ? source->terrain(path) : NULL;
}

AudioClip* assets_audio(const char* path)
{
    return source && path[0] ? source->audio(path) : NULL;
}

void* assets_collision(const char* model, uint32_t mesh, CollisionKind kind)
{
    return source ? source->collision(model, mesh, kind) : NULL;
}

void assets_release_collision(void* data, CollisionKind kind)
{
    if (source && data)
    {
        source->release_collision(data, kind);
    }
}

void assets_surface(const char* path, PbrMaterial* out)
{
    render3d_default_material(out);
    out->ignore_vertex_color = 1;

    if (!material_is_asset(path))
    {
        out->roughness = 0.85f;
        out->base_color_texture = assets_texture(path, 1);
        return;
    }

    const MaterialAsset* material = assets_material(path);

    if (!material)
    {
        return;
    }

    SDL_memcpy(out->base_color, material->base_color, sizeof(out->base_color));
    SDL_memcpy(out->emissive, material->emissive, sizeof(out->emissive));
    SDL_memcpy(out->uv_scale, material->uv_scale, sizeof(out->uv_scale));
    SDL_memcpy(out->uv_offset, material->uv_offset, sizeof(out->uv_offset));
    out->metallic = material->metallic;
    out->roughness = material->roughness;
    out->normal_scale = material->normal_scale;
    out->occlusion_strength = material->occlusion_strength;
    out->alpha_cutoff = material->alpha_cutoff;
    out->normal_y_down = material->normal_y_down;
    out->base_color_texture = assets_texture(material->albedo_texture, 1);
    out->normal_texture = assets_texture(material->normal_texture, 0);
    out->metallic_roughness_texture = assets_texture(material->metallic_roughness_texture, 0);
    out->emissive_texture = assets_texture(material->emissive_texture, 1);
    out->occlusion_texture = assets_texture(material->occlusion_texture, 0);
}

int material_is_asset(const char* path)
{
    size_t length = SDL_strlen(path);
    size_t extension = SDL_strlen(MATERIAL_EXTENSION);
    return length > extension && SDL_strcasecmp(path + length - extension, MATERIAL_EXTENSION) == 0;
}

uint64_t assets_hash(const char* text)
{
    uint64_t hash = 14695981039346656037ull;

    for (const char* c = text; *c; c++)
    {
        hash = (hash ^ (uint8_t)*c) * 1099511628211ull;
    }

    return hash;
}
