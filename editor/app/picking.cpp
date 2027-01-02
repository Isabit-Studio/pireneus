// What's under the mouse : rays against the scene's objects.

#include "editor.h"

#include "scene/scene_tilemap.h"


// Ray / triangle intersection (Möller–Trumbore) : the ray parameter t of the hit, or -1.
static float intersect_triangle(Vec3 origin, Vec3 direction, Vec3 a, Vec3 b, Vec3 c)
{
    Vec3 edge1 = vec3_sub(b, a);
    Vec3 edge2 = vec3_sub(c, a);
    Vec3 p = vec3_cross(direction, edge2);
    float determinant = vec3_dot(edge1, p);

    if (SDL_fabsf(determinant) < 1e-9f)
    {
        return -1.0f;
    }

    float inverse = 1.0f / determinant;
    Vec3 s = vec3_sub(origin, a);
    float u = vec3_dot(s, p) * inverse;

    if (u < 0.0f || u > 1.0f)
    {
        return -1.0f;
    }

    Vec3 q = vec3_cross(s, edge1);
    float v = vec3_dot(direction, q) * inverse;

    if (v < 0.0f || u + v > 1.0f)
    {
        return -1.0f;
    }

    float t = vec3_dot(edge2, q) * inverse;
    return t > 0.0f ? t : -1.0f;
}

// Ray / axis-aligned box (slab test) : whether the ray hits the box at all, as an early-out.
// out_t (may be NULL) : where the ray enters the box, 0 if it starts inside.
static bool intersects_box(Vec3 origin, Vec3 direction, const float bounds[6], float* out_t = NULL)
{
    float t_min = 0.0f;
    float t_max = 1e30f;
    const float o[3] = { origin.x, origin.y, origin.z };
    const float d[3] = { direction.x, direction.y, direction.z };

    for (int axis = 0; axis < 3; axis++)
    {
        float lo = bounds[axis] - 1e-4f;
        float hi = bounds[axis + 3] + 1e-4f;

        if (SDL_fabsf(d[axis]) < 1e-9f)
        {
            if (o[axis] < lo || o[axis] > hi)
            {
                return false;
            }

            continue;
        }

        float t1 = (lo - o[axis]) / d[axis];
        float t2 = (hi - o[axis]) / d[axis];
        t_min = SDL_max(t_min, SDL_min(t1, t2));
        t_max = SDL_min(t_max, SDL_max(t1, t2));
    }

    if (out_t)
    {
        *out_t = t_min;
    }

    return t_min <= t_max;
}

// A sprite's, 2D shape's or tilemap's local bounds : a quad in the XY plane, centered.
static void flat_bounds(const SceneObject* object, float out[6])
{
    const TiledMap* map = object->tilemap[0] ? asset_get_tilemap(object->tilemap) : NULL;
    float size[2] = { object->sprite_size[0], object->sprite_size[1] };

    if (map)
    {
        scene_tilemap_size(object, map, size);
    }

    out[0] = -size[0] * 0.5f;
    out[1] = -size[1] * 0.5f;
    out[2] = -0.01f;
    out[3] = size[0] * 0.5f;
    out[4] = size[1] * 0.5f;
    out[5] = 0.01f;
}

bool editor_object_hidden(const SceneObject* object)
{
    if (editor_is_playing())
    {
        return object->state != SCENE_OBJECT_ACTIVE;
    }

    return object->hidden != 0;
}

int editor_object_bounds(const SceneObject* object, float out[6])
{
    if (object->mesh)
    {
        const EditMesh* mesh = edit_mesh_store_get(object->mesh);

        if (mesh && mesh->vertex_count > 0)
        {
            edit_mesh_bounds(mesh, out);
            return 1;
        }
    }

    const LoadedModel* model = object->model[0] ? asset_get_model(object->model) : NULL;

    if (model)
    {
        SDL_memcpy(out, model->asset.bounds, sizeof(float) * 6);
        return 1;
    }

    const Terrain* terrain = object->terrain[0] ? asset_get_terrain(object->terrain) : NULL;

    if (terrain)
    {
        terrain_bounds(terrain, out);
        float ground[6] = { out[3], out[4], out[5], out[0], out[1], out[2] };

        // Where there's some ground, rather than the whole volume.
        for (int i = 0; i < terrain_chunk_count(terrain); i++)
        {
            float chunk[6];

            if (!terrain->data[i].distances)
            {
                continue;
            }

            terrain_chunk_bounds(terrain, i, chunk);

            for (int axis = 0; axis < 3; axis++)
            {
                ground[axis] = SDL_min(ground[axis], chunk[axis]);
                ground[axis + 3] = SDL_max(ground[axis + 3], chunk[axis + 3]);
            }
        }

        if (ground[0] < ground[3])
        {
            SDL_memcpy(out, ground, sizeof(ground));
        }

        return 1;
    }

    if (object->tilemap[0] || object->sprite[0] || object->is_2d)
    {
        flat_bounds(object, out);
        return 1;
    }

    if (object->probe_volume == SCENE_PROBE_VOLUME_LOCAL)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            out[axis] = object->probe_volume_size[axis] * -0.5f;
            out[axis + 3] = object->probe_volume_size[axis] * 0.5f;
        }

        return 1;
    }

    if (editor_placed_scene_bounds(object, out))
    {
        return 1;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = -0.25f;
        out[axis + 3] = 0.25f;
    }

    return 0;
}

// The ray is relative to the view's origin. It's moved into each object's local space (origin and direction both transformed, direction left
// unnormalized), where its parameter t stays the same as in world space : hits on different objects
// compare directly. What's in a placed scene counts as the object that places it.
int editor_raycast(Vec3 origin, Vec3 direction, int filter, float* out_t, int* out_face)
{
    int best = -1;
    int best_face = -1;
    float best_t = 1e30f;

    int own_count = editor_scene.count;
    int placed_count = filter == RAYCAST_ALL ? editor_placed_object_count() : 0;

    for (int k = 0; k < own_count + placed_count; k++)
    {
        int i = k; // what's hit
        const SceneObject* object = k < own_count ? &editor_scene.objects[k] : editor_placed_object(k - own_count, &i);

        if (i >= own_count || (k < own_count && editor_object_hidden(object)))
        {
            continue;
        }

        const EditMesh* mesh = object->mesh ? edit_mesh_store_get(object->mesh) : NULL;

        if (filter == RAYCAST_MESHES && !mesh)
        {
            continue;
        }

        Mat4 inverse_model = mat4_inverse(editor_object_matrix(object));

        float local_origin[4];
        float local_direction[4];
        mat4_transform(inverse_model, origin.x, origin.y, origin.z, 1.0f, local_origin);
        mat4_transform(inverse_model, direction.x, direction.y, direction.z, 0.0f, local_direction);

        Vec3 o = vec3(local_origin[0], local_origin[1], local_origin[2]);
        Vec3 d = vec3(local_direction[0], local_direction[1], local_direction[2]);

        if (mesh)
        {
            float bounds[6];
            edit_mesh_bounds(mesh, bounds);

            if (!intersects_box(o, d, bounds))
            {
                continue;
            }

            float t = best_t;
            int face = -1;

            if (edit_mesh_raycast(mesh, local_origin, local_direction, &t, &face))
            {
                best_t = t;
                best = i;
                best_face = k < own_count ? face : -1;
            }

            continue;
        }

        const Terrain* terrain = object->terrain[0] ? asset_get_terrain(object->terrain) : NULL;

        if (terrain)
        {
            float length = vec3_length(d);
            float distance = 0.0f;

            if (length > 1e-9f && terrain_raycast(terrain, o, vec3_scale(d, 1.0f / length), SDL_min(best_t, 1.0f) * length, &distance, NULL) &&
                distance / length < best_t)
            {
                best_t = distance / length;
                best = i;
                best_face = -1;
            }

            continue;
        }

        const LoadedModel* model = object->model[0] ? asset_get_model(object->model) : NULL;

        if (!model && (object->light_type != SCENE_LIGHT_NONE || object->reflection_probe || object->probe_volume))
        {
            if (filter == RAYCAST_ALL && k < own_count)
            {
                Vec3 p = world_sub(world_from_array(object->position), editor_view_origin());
                Vec3 to_light = vec3_sub(p, origin);
                float t = vec3_dot(to_light, direction) / SDL_max(vec3_dot(direction, direction), 1e-12f);
                Vec3 closest = vec3_add(origin, vec3_scale(direction, t));
                float radius = SDL_max(0.04f * vec3_length(to_light), 0.15f);

                if (t > 0.0f && t < best_t && vec3_length(vec3_sub(p, closest)) < radius)
                {
                    best_t = t;
                    best = i;
                    best_face = -1;
                }
            }

            continue;
        }

        if (!model)
        {
            if (object->tilemap[0] || object->sprite[0] || object->is_2d)
            {
                // The quad's plane is z = 0 in local space.
                float bounds[6];
                flat_bounds(object, bounds);

                if (SDL_fabsf(d.z) > 1e-9f)
                {
                    float t = -o.z / d.z;
                    float x = o.x + d.x * t;
                    float y = o.y + d.y * t;

                    if (t > 0.0f && t < best_t && x >= bounds[0] && x <= bounds[3] && y >= bounds[1] && y <= bounds[4])
                    {
                        best_t = t;
                        best = i;
                        best_face = -1;
                    }
                }
            }

            continue;
        }

        if (!intersects_box(o, d, model->asset.bounds))
        {
            continue;
        }

        const ModelData* data = &model->data;

        // Submesh by submesh, each behind its box : a large model (a whole street) is millions of
        // triangles, and the hover pick runs every frame.
        for (int s = 0; s < data->submesh_count; s++)
        {
            const ModelSubmesh* submesh = &data->submeshes[s];
            float entry = 0.0f;

            if (!intersects_box(o, d, submesh->bounds, &entry) || entry >= best_t)
            {
                continue;
            }

            int end = submesh->first_index + submesh->index_count;

            for (int t = submesh->first_index; t + 2 < end; t += 3)
            {
                const MeshVertex* a = &data->vertices[data->indices[t]];
                const MeshVertex* b = &data->vertices[data->indices[t + 1]];
                const MeshVertex* c = &data->vertices[data->indices[t + 2]];
                float hit = intersect_triangle(o, d, vec3(a->x, a->y, a->z), vec3(b->x, b->y, b->z), vec3(c->x, c->y, c->z));

                if (hit > 0.0f && hit < best_t)
                {
                    best_t = hit;
                    best = i;
                    best_face = -1;
                }
            }
        }
    }

    if (out_t)
    {
        *out_t = best_t;
    }

    if (out_face)
    {
        *out_face = best_face;
    }

    return best;
}
