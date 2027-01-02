#include "scene/scene_detail.h"

#include <SDL3/SDL.h>

#include "assets/assets.h"
#include "streaming/asset_streaming.h"

#define EVERYTHING 1e9f // pixels

static Vec3 eye;
static float near_plane;
static int orthographic;
static float pixels;      // that a meter covers, a meter away ; orthographic : anywhere
static float max_error;
static float planes[6][4];

void scene_detail_begin(const Render3DCamera* camera, float height, float mesh_error)
{
    eye = camera->eye;
    near_plane = SDL_max(camera->near_plane, 0.01f);
    orthographic = camera->projection.m[15] != 0.0f;
    pixels = SDL_fabsf(camera->projection.m[5]) * height * 0.5f;
    max_error = mesh_error;
    render3d_frustum_planes(mat4_multiply(camera->projection, camera->view), planes);
}

void scene_detail_find_textures(const PbrMaterial* material, int out_textures[SCENE_DETAIL_TEXTURES])
{
    out_textures[0] = asset_streaming_find_texture(material->base_color_texture);
    out_textures[1] = asset_streaming_find_texture(material->normal_texture);
    out_textures[2] = asset_streaming_find_texture(material->metallic_roughness_texture);
    out_textures[3] = asset_streaming_find_texture(material->emissive_texture);
    out_textures[4] = asset_streaming_find_texture(material->occlusion_texture);
}

// The eye in an object's space, whose meter is at least `shortest` and at most `longest` in the world.
typedef struct
{
    float eye[3];
    float shortest;
    float longest;
} LocalEye;

static LocalEye find_local_eye(const float m[16])
{
    const float from[3] = { eye.x - m[3], eye.y - m[7], eye.z - m[11] };
    LocalEye local;
    float shortest = 1e30f;
    float longest = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float squared = m[axis] * m[axis] + m[4 + axis] * m[4 + axis] + m[8 + axis] * m[8 + axis];
        float along = m[axis] * from[0] + m[4 + axis] * from[1] + m[8 + axis] * from[2];
        local.eye[axis] = squared > 0.0f ? along / squared : 0.0f;
        shortest = SDL_min(shortest, squared);
        longest = SDL_max(longest, squared);
    }

    local.shortest = SDL_sqrtf(shortest);
    local.longest = SDL_sqrtf(longest);
    return local;
}

// How many pixels one of the object's meters covers at that distance, in its space, at most.
static float pixels_per_meter(const LocalEye* local, float distance)
{
    return orthographic ? pixels * local->longest : pixels * local->longest / SDL_max(near_plane, distance * local->shortest);
}

static float box_distance(const float point[3], const float bounds[6])
{
    float squared = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float outside = SDL_max(SDL_max(bounds[axis] - point[axis], point[axis] - bounds[axis + 3]), 0.0f);
        squared += outside * outside;
    }

    return SDL_sqrtf(squared);
}

static int is_in_view(const float m[16], const float b[6])
{
    for (int p = 0; p < 6; p++)
    {
        float distance = planes[p][3];

        // The corner that's the furthest along the plane's normal.
        for (int axis = 0; axis < 3; axis++)
        {
            float along = planes[p][0] * m[axis] + planes[p][1] * m[4 + axis] + planes[p][2] * m[8 + axis];
            distance += along * (along > 0.0f ? b[axis + 3] : b[axis]);
            distance += planes[p][axis] * m[axis * 4 + 3];
        }

        if (distance < 0.0f)
        {
            return 0;
        }
    }

    return 1;
}

void scene_detail_want(const SceneDetailUse* use)
{
    const MeshDetail* detail = use->detail;
    float size = 0.0f;
    int has_textures = 0;

    for (int t = 0; t < SCENE_DETAIL_TEXTURES; t++)
    {
        has_textures |= use->textures[t] >= 0;
    }

    if (!has_textures && (!detail || detail->pieces[detail->parts[use->part].piece].asset < 0))
    {
        return;
    }

    LocalEye local = find_local_eye(use->matrix);
    int is_visible = !use->is_hidden && is_in_view(use->matrix, use->bounds);

    if (!detail)
    {
        size = EVERYTHING;
    }
    else
    {
        const DetailPart* part = &detail->parts[use->part];
        const DetailPiece* piece = &detail->pieces[part->piece];

        for (int c = 0; has_textures && c < part->cluster_count; c++)
        {
            const DetailCluster* cluster = &detail->clusters[part->first_cluster + c];

            if (cluster->density > 0.0f)
            {
                size = SDL_max(size, pixels_per_meter(&local, box_distance(local.eye, cluster->bounds)) / cluster->density);
            }
        }

        size /= SDL_max(1e-6f, SDL_min(SDL_fabsf(use->uv_scale[0]), SDL_fabsf(use->uv_scale[1])));

        if (piece->asset >= 0)
        {
            float error = max_error / pixels_per_meter(&local, box_distance(local.eye, use->bounds));
            int level = piece->level_count - 1;

            while (level > 0 && part->levels[level].error > error)
            {
                level--;
            }

            asset_streaming_want_level(piece->asset, level, is_visible);
        }
    }

    for (int t = 0; has_textures && t < SCENE_DETAIL_TEXTURES; t++)
    {
        asset_streaming_want_texture(use->textures[t], size, is_visible);
    }
}

void scene_detail_want_terrain(const Terrain* terrain, const float* matrix)
{
    // From its nearest piece of ground : the whole of its box would be around the camera.
    LocalEye local = find_local_eye(matrix);
    float above = terrain_distance(terrain, vec3(local.eye[0], local.eye[1], local.eye[2])); // of it : as far as it tells
    float nearest = 1e30f;
    float nearest_visible = 1e30f;

    for (int i = 0; i < terrain_chunk_count(terrain); i++)
    {
        if (terrain->data[i].distances)
        {
            float bounds[6];
            terrain_chunk_bounds(terrain, i, bounds);
            float distance = SDL_max(above, box_distance(local.eye, bounds));

            if (distance < nearest_visible && is_in_view(matrix, bounds))
            {
                nearest_visible = distance;
            }

            nearest = SDL_min(nearest, distance);
        }
    }

    for (int l = 0; l < TERRAIN_LAYERS && nearest < 1e30f; l++)
    {
        const TerrainLayer* layer = &terrain->layers[l];
        PbrMaterial material;
        int textures[SCENE_DETAIL_TEXTURES];

        if (!layer->material[0])
        {
            continue;
        }

        render3d_default_material(&material);
        assets_surface(layer->material, &material);
        scene_detail_find_textures(&material, textures);

        for (int t = 0; t < SCENE_DETAIL_TEXTURES; t++)
        {
            float size = SDL_max(layer->size, 0.01f);
            asset_streaming_want_texture(textures[t], size * pixels_per_meter(&local, nearest), 0);

            if (nearest_visible < 1e30f)
            {
                asset_streaming_want_texture(textures[t], size * pixels_per_meter(&local, nearest_visible), 1);
            }
        }
    }
}

const DetailLevel* scene_detail_level(const MeshDetail* detail, int part_index, const float* matrix, const float* bounds)
{
    const DetailPart* part = &detail->parts[part_index];
    const DetailPiece* piece = &detail->pieces[part->piece];
    int finest = piece->asset >= 0 ? asset_streaming_level(piece->asset) : 0;
    int level = piece->level_count - 1;

    if (level <= finest)
    {
        return &part->levels[finest];
    }

    LocalEye local = find_local_eye(matrix);
    float error = max_error / pixels_per_meter(&local, box_distance(local.eye, bounds));

    while (level > finest && part->levels[level].error > error)
    {
        level--;
    }

    return &part->levels[level];
}

int scene_detail_finest(const MeshDetail* detail, int part)
{
    const DetailPiece* piece = &detail->pieces[detail->parts[part].piece];
    return piece->asset >= 0 ? SDL_min(asset_streaming_level(piece->asset), piece->level_count - 1) : 0;
}

float scene_detail_distance(float error, float reach, const float* matrix)
{
    LocalEye local = find_local_eye(matrix);
    float distance = error * pixels * local.longest / SDL_max(max_error, 1e-3f);

    if (orthographic)
    {
        return distance <= 1.0f ? 0.0f : 1e30f;
    }

    return distance + reach * local.longest;
}
