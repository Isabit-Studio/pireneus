// Crowds (render3d.h) : the same object tens of thousands of times, for both pipelines and for the shadows.
//
// The CPU tests each member against every view at once, a group of them at a time first, and writes the list of those that
// each one sees. A view's are then the instances of a single draw : its shaders read the member's number in that list, then
// where it is in the crowd's own buffer (place_member() in render3d_common.slang).
//
// Deferred+'s visibility buffer only has 20 bits for a triangle : what the camera sees is cut into several draws, each with
// as many members as fit. Their instances come after those of r3.draws.

#include "renderer/render3d/render3d_internal.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>

#define MAX_CROWDS 1024
#define CROWD_DRAW 0x80000000u // render3d_common.slang's
#define TRIANGLE_IDS (1 << 20)
#define DISTANCE_BUCKETS 256

// Of the members a view sees : those of a list in the frame's memory.
typedef struct
{
    uint32_t offset;
    int count;
} List;

typedef struct
{
    R3Instance instance;     // but for what depends on the list
    Mesh* mesh;
    int first_index;
    int index_count;
    const Render3DCrowd* crowd;
    Render3DCrowdRange range;
    float model[12];
    float longest;           // what a meter of its space is, at most
    R3DrawKind kind;         // its whole members' ; R3_MASKED for those that fade
    int casts_shadows;
    const uint8_t* baked_groups; // those whose sun shadows are baked ; NULL : none

    int any_draw;            // an instance of its own, for the shadows ; -1 : it has none
    List cascades[R3_MAX_CASCADES];
} Crowd;

// A draw from the camera.
typedef struct
{
    int crowd;
    int draw;
    int count;
    R3DrawKind kind;
} CrowdDraw;

typedef struct
{
    uint32_t* members;
    uint8_t* keys;           // the closest first
    int count;
    int capacity;
} Found;

static Crowd crowds[MAX_CROWDS];
static int crowd_count;
static CrowdDraw draws[R3_MAX_DRAWS];
static int draw_count;
static Found found_whole;
static Found found_fading;
static Found found_casters[R3_MAX_CASCADES];

void r3_crowds_begin(void)
{
    crowd_count = 0;
    draw_count = 0;
    r3.crowd_draw_count = 0;
}

static void free_found(Found* found)
{
    SDL_free(found->members);
    SDL_free(found->keys);
    SDL_zerop(found);
}

void r3_crowds_destroy(void)
{
    r3_crowds_begin();
    free_found(&found_whole);
    free_found(&found_fading);

    for (int c = 0; c < R3_MAX_CASCADES; c++)
    {
        free_found(&found_casters[c]);
    }
}

static Crowd* add_crowd(Mesh* mesh, int first_index, int index_count, const float model[16], const Render3DCrowd* members,
    const Render3DCrowdRange* range, const Render3DDrawOptions* options)
{
    if (crowd_count == MAX_CROWDS || !mesh || index_count <= 0 || !members->members || members->group_count == 0)
    {
        return NULL;
    }

    Crowd* crowd = &crowds[crowd_count++];
    SDL_zerop(crowd);
    crowd->mesh = mesh;
    crowd->first_index = first_index;
    crowd->index_count = index_count;
    crowd->crowd = members;
    crowd->range = *range;
    crowd->casts_shadows = !(options && options->no_shadows);
    crowd->baked_groups = options && options->static_shadows && options->crowd_lightmap ? options->crowd_lightmap->baked_groups : NULL;
    crowd->any_draw = -1;
    SDL_memcpy(crowd->model, model, sizeof(crowd->model));

    for (int axis = 0; axis < 3; axis++)
    {
        crowd->longest = SDL_max(crowd->longest, vec3_length(vec3(model[axis], model[4 + axis], model[8 + axis])));
    }

    return crowd;
}

// What its shaders find in the instance : place_member().
static void fill_crowd(Crowd* crowd, const float model[16], int triangles, const Render3DDrawOptions* options)
{
    R3Instance* instance = &crowd->instance;
    r3_fill_matrices(instance, model);
    instance->geometry[0] = gpu_mesh_vertices_index(crowd->mesh);
    instance->geometry[1] = gpu_mesh_indices_index(crowd->mesh);
    instance->geometry[2] = (uint32_t)crowd->first_index;
    instance->geometry[3] |= R3_FLAG_CROWD;
    instance->textures2[1] = (uint32_t)triangles;
    instance->lightmap[0] = gpu_buffer_index(crowd->crowd->members);

    const Render3DCrowdLightmap* lightmap = options ? options->crowd_lightmap : NULL;
    int is_impostor = (instance->geometry[3] & R3_FLAG_IMPOSTOR) != 0;

    if (lightmap && lightmap->lights && (is_impostor || (lightmap->uvs && lightmap->rects)))
    {
        instance->lightmap[2] = gpu_buffer_index(lightmap->lights) + 1u;
        instance->lightmap[3] = (uint32_t)lightmap->page_size | (r3.quality.lightmap_bicubic ? 1u << 16 : 0u) | (lightmap->shadowed ? 1u << 17 : 0u);

        if (!is_impostor)
        {
            instance->textures2[2] = gpu_buffer_index(lightmap->uvs);
            instance->textures2[3] = gpu_buffer_index(lightmap->rects);
        }
    }

    instance->lightmap_transform[0] = crowd->range.appear[0];
    instance->lightmap_transform[1] = crowd->range.appear[1];
    instance->lightmap_transform[2] = crowd->range.leave[0];
    instance->lightmap_transform[3] = crowd->range.leave[1];
    crowd->kind = r3_instance_kind(instance);
}

void render3d_add_crowd(Mesh* mesh, int first_index, int index_count, const float model[16], const PbrMaterial* material, const Render3DCrowd* members,
    const Render3DCrowdRange* range, const Render3DDrawOptions* options)
{
    Crowd* crowd = add_crowd(mesh, first_index, index_count, model, members, range, options);

    if (crowd)
    {
        r3_fill_material(&crowd->instance, material);
        fill_crowd(crowd, model, index_count / 3, options);
    }
}

void render3d_add_impostor_crowd(const Render3DImpostor* impostor, const float model[16], const Render3DCrowd* members, const Render3DCrowdRange* range,
    const Render3DDrawOptions* options)
{
    Crowd* crowd = add_crowd(impostor->box, 0, 36, model, members, range, options);

    if (crowd)
    {
        r3_fill_impostor(&crowd->instance, impostor);
        fill_crowd(crowd, model, 1, options);
    }
}

// Into the sun's shadow maps.
static int group_casts(const Crowd* crowd, int group)
{
    return crowd->casts_shadows && !(crowd->baked_groups && crowd->baked_groups[group] && r3_sun_shadows_baked());
}

// --- Culling ------------------------------------------------------------------------------------------

static Vec3 to_world(const Crowd* crowd, const float p[3])
{
    const float* m = crowd->model;
    return vec3(m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3], m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
        m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]);
}

// -1 : out of it ; 1 : all of it inside ; 0 : some of it.
static int sphere_side(const float (*planes)[4], int plane_count, Vec3 center, float radius)
{
    int side = 1;

    for (int i = 0; i < plane_count; i++)
    {
        float distance = planes[i][0] * center.x + planes[i][1] * center.y + planes[i][2] * center.z + planes[i][3];

        if (distance < -radius)
        {
            return -1;
        }

        side = distance < radius ? 0 : side;
    }

    return side;
}

// How far members are, for their range : as place_member() has it.
static float away_from_eye(const Crowd* crowd, const Render3DCrowdMember* member)
{
    Vec3 eye = r3.camera.eye;
    return vec3_length(vec3_sub(to_world(crowd, member->position), eye)) / member->scale;
}

static int casts_at(const Crowd* crowd, float away)
{
    // While one fades into the other, only the first one has a shadow.
    return away >= crowd->range.appear[1] && away < crowd->range.leave[1];
}

static int group_in_range(const Crowd* crowd, const Render3DCrowdGroup* group, Vec3 center, float radius)
{
    float distance = vec3_length(vec3_sub(center, r3.camera.eye));
    float nearest = SDL_max(distance - radius, 0.0f) / group->scale[1];
    float farthest = (distance + radius) / group->scale[0];
    return nearest < crowd->range.leave[1] && farthest > crowd->range.appear[0];
}

static int make_room(Found* found, int count)
{
    if (found->count + count <= found->capacity)
    {
        return 1;
    }

    int capacity = SDL_max(4096, SDL_max(found->capacity * 2, found->count + count));
    uint32_t* members = SDL_realloc(found->members, sizeof(uint32_t) * (size_t)capacity);
    found->members = members ? members : found->members;
    uint8_t* keys = members ? SDL_realloc(found->keys, (size_t)capacity) : NULL;
    found->keys = keys ? keys : found->keys;
    found->capacity = keys ? capacity : found->capacity;
    return keys != NULL;
}

static void add_found(Found* found, int member, float away)
{
    // Buckets that are finer up close, where it matters the most.
    int exponent;
    float mantissa = frexpf(away + 1.0f, &exponent);
    found->members[found->count] = (uint32_t)member;
    found->keys[found->count++] = (uint8_t)SDL_clamp((exponent - 1) * 16 + (int)((mantissa - 0.5f) * 32.0f), 0, DISTANCE_BUCKETS - 1);
}

// `sorted` : the closest first, which hides the others before they're drawn.
static List upload(const Found* found, int sorted)
{
    List list = { 0, 0 };
    GpuFrameAllocation memory = { NULL, 0, 0 };

    if (found->count > 0)
    {
        memory = gpu_frame_alloc(sizeof(uint32_t) * (size_t)found->count);
    }

    if (!memory.mapped)
    {
        return list;
    }

    if (sorted)
    {
        int starts[DISTANCE_BUCKETS + 1] = { 0 };
        uint32_t* out = memory.mapped;

        for (int i = 0; i < found->count; i++)
        {
            starts[found->keys[i] + 1]++;
        }

        for (int b = 0; b < DISTANCE_BUCKETS; b++)
        {
            starts[b + 1] += starts[b];
        }

        for (int i = 0; i < found->count; i++)
        {
            out[starts[found->keys[i]]++] = found->members[i];
        }
    }
    else
    {
        SDL_memcpy(memory.mapped, found->members, sizeof(uint32_t) * (size_t)found->count);
    }

    list.offset = memory.offset;
    list.count = found->count;
    return list;
}

static int add_instance(const Crowd* crowd, uint32_t list)
{
    static int told;
    int index = r3.draw_count + r3.crowd_draw_count;

    if (index >= R3_MAX_DRAWS)
    {
        if (!told)
        {
            printf("Too much to draw at once : some of the crowds are missing.\n");
            told = 1;
        }

        return -1;
    }

    r3.instances[index] = crowd->instance;
    r3.instances[index].lightmap[1] = list;
    r3.crowd_draw_count++;
    return index;
}

static void add_draws(int index, List list, R3DrawKind kind, Render3DStats* stats)
{
    Crowd* crowd = &crowds[index];
    int triangles = kind == R3_IMPOSTOR ? 1 : crowd->index_count / 3;
    int most = SDL_clamp(TRIANGLE_IDS / triangles, 1, GPU_MAX_INSTANCE_INDEX);

    for (int first = 0; first < list.count; first += most)
    {
        int draw = add_instance(crowd, list.offset + (uint32_t)(sizeof(uint32_t) * (size_t)first));

        if (draw < 0)
        {
            return;
        }

        CrowdDraw* added = &draws[draw_count++];
        added->crowd = index;
        added->draw = draw;
        added->count = SDL_min(most, list.count - first);
        added->kind = kind;
        crowd->any_draw = draw;
        stats->crowd_members += added->count;
        stats->crowd_impostors += kind == R3_IMPOSTOR ? added->count : 0;
        stats->triangles += added->count * (crowd->index_count / 3);
    }
}

static void cull_crowd(const Crowd* crowd, const float camera_planes[5][4], const float cascade_planes[][6][4], int cascades)
{
    const Render3DCrowdRange* range = &crowd->range;

    for (int g = 0; g < crowd->crowd->group_count; g++)
    {
        const Render3DCrowdGroup* group = &crowd->crowd->groups[g];
        Vec3 center = to_world(crowd, group->sphere);
        float radius = group->sphere[3] * crowd->longest;

        if (!group_in_range(crowd, group, center, radius))
        {
            continue;
        }

        int camera = sphere_side(camera_planes, 5, center, radius);
        int sides[R3_MAX_CASCADES];
        int seen = camera >= 0;

        for (int c = 0; c < cascades; c++)
        {
            sides[c] = group_casts(crowd, g) ? sphere_side(cascade_planes[c], 6, center, radius) : -1;
            sides[c] = sides[c] >= 0 && !make_room(&found_casters[c], group->count) ? -1 : sides[c];
            seen |= sides[c] >= 0;
        }

        if (!seen || !make_room(&found_whole, group->count) || !make_room(&found_fading, group->count))
        {
            continue;
        }

        for (int i = 0; i < group->count; i++)
        {
            float away = away_from_eye(crowd, &group->members[i]);

            if (away < range->appear[0] || away >= range->leave[1])
            {
                continue;
            }

            Vec3 middle = to_world(crowd, &group->spheres[i * 4]);
            float reach = group->spheres[i * 4 + 3] * crowd->longest;

            if (camera > 0 || (camera == 0 && sphere_side(camera_planes, 5, middle, reach) >= 0))
            {
                int fades = crowd->kind == R3_OPAQUE && (away < range->appear[1] || away > range->leave[0]);
                add_found(fades ? &found_fading : &found_whole, group->first + i, away);
            }

            for (int c = 0; c < cascades; c++)
            {
                if (sides[c] >= 0 && casts_at(crowd, away) && (sides[c] > 0 || sphere_side(cascade_planes[c], 6, middle, reach) >= 0))
                {
                    add_found(&found_casters[c], group->first + i, away);
                }
            }
        }
    }
}

void r3_crowds_prepare(const Mat4* view_projection, const float cascade_planes[][6][4], int cascades, Render3DStats* stats)
{
    Uint64 start = SDL_GetTicksNS();
    float camera_planes[5][4];
    r3_frustum_planes(view_projection, camera_planes);
    draw_count = 0;
    r3.crowd_draw_count = 0;

    for (int i = 0; i < crowd_count; i++)
    {
        Crowd* crowd = &crowds[i];
        found_whole.count = found_fading.count = 0;

        for (int c = 0; c < R3_MAX_CASCADES; c++)
        {
            found_casters[c].count = 0;
        }

        crowd->any_draw = -1;
        cull_crowd(crowd, camera_planes, cascade_planes, cascades);
        add_draws(i, upload(&found_whole, 1), crowd->kind, stats);
        add_draws(i, upload(&found_fading, 1), R3_MASKED, stats);

        for (int c = 0; c < cascades; c++)
        {
            crowd->cascades[c] = upload(&found_casters[c], 0);
        }

        // Out of the camera's view, and still casting shadows into it.
        if (crowd->any_draw < 0 && crowd->casts_shadows)
        {
            crowd->any_draw = add_instance(crowd, 0);
        }
    }

    stats->crowds_cpu_ms = crowd_count > 0 ? (float)(SDL_GetTicksNS() - start) / 1e6f : 0.0f;
}

// --- Drawing ------------------------------------------------------------------------------------------

void r3_crowds_draw(R3PassConstants* constants, R3DrawKind kind)
{
    constants->params2[0] = 0.0f; // the instances' own lists

    for (int i = 0; i < draw_count; i++)
    {
        const CrowdDraw* draw = &draws[i];
        const Crowd* crowd = &crowds[draw->crowd];

        if (draw->kind == kind)
        {
            constants->ids[3] = (uint32_t)draw->draw | CROWD_DRAW;
            gpu_push_constants(constants, sizeof(*constants));
            gpu_draw_indexed_instanced(crowd->mesh, crowd->first_index, crowd->index_count, draw->count);
        }
    }

    constants->ids[3] = 0;
}

// Casters, from a list of their own.
static void draw_casters(R3PassConstants* constants, const Crowd* crowd, List list)
{
    for (int first = 0; first < list.count; first += GPU_MAX_INSTANCE_INDEX)
    {
        uint32_t offset = list.offset + (uint32_t)(sizeof(uint32_t) * (size_t)first);
        SDL_memcpy(&constants->params2[0], &offset, sizeof(offset)); // read back with asuint()
        constants->ids[3] = (uint32_t)crowd->any_draw | CROWD_DRAW;
        gpu_push_constants(constants, sizeof(*constants));
        gpu_draw_indexed_instanced(crowd->mesh, crowd->first_index, crowd->index_count, SDL_min(list.count - first, GPU_MAX_INSTANCE_INDEX));
    }

    constants->params2[0] = 0.0f;
    constants->ids[3] = 0;
}

int r3_crowds_draw_cascade(R3PassConstants* constants, int cascade, R3DrawKind kind)
{
    int casters = 0;

    for (int i = 0; i < crowd_count; i++)
    {
        const Crowd* crowd = &crowds[i];

        if (crowd->kind == kind && crowd->any_draw >= 0 && crowd->cascades[cascade].count > 0)
        {
            draw_casters(constants, crowd, crowd->cascades[cascade]);
            casters += crowd->cascades[cascade].count;
        }
    }

    return casters;
}

float r3_crowds_top(Vec3 direction)
{
    float top = -1e30f;

    for (int i = 0; i < crowd_count; i++)
    {
        for (int g = 0; g < crowds[i].crowd->group_count; g++)
        {
            if (!group_casts(&crowds[i], g))
            {
                continue;
            }

            const float* sphere = crowds[i].crowd->groups[g].sphere;
            top = SDL_max(top, vec3_dot(to_world(&crowds[i], sphere), direction) + sphere[3] * crowds[i].longest);
        }
    }

    return top;
}

int r3_crowds_cast_shadows(void)
{
    for (int i = 0; i < crowd_count; i++)
    {
        for (int g = 0; g < crowds[i].crowd->group_count; g++)
        {
            if (group_casts(&crowds[i], g))
            {
                return 1;
            }
        }
    }

    return 0;
}

static int in_reach(Vec3 center, float radius, const float reach[4])
{
    Vec3 away = vec3_sub(center, vec3(reach[0], reach[1], reach[2]));
    return vec3_dot(away, away) < (reach[3] + radius) * (reach[3] + radius);
}

// The members that a light's tile sees, after those already in `found_whole`.
static void find_tile_casters(const Crowd* crowd, const float reach[4], const float planes[5][4])
{
    for (int g = 0; crowd->casts_shadows && g < crowd->crowd->group_count; g++)
    {
        const Render3DCrowdGroup* group = &crowd->crowd->groups[g];
        Vec3 center = to_world(crowd, group->sphere);
        float radius = group->sphere[3] * crowd->longest;

        if (!in_reach(center, radius, reach) || !group_in_range(crowd, group, center, radius) || sphere_side(planes, 5, center, radius) < 0 ||
            !make_room(&found_whole, group->count))
        {
            continue;
        }

        for (int i = 0; i < group->count; i++)
        {
            Vec3 middle = to_world(crowd, &group->spheres[i * 4]);
            float size = group->spheres[i * 4 + 3] * crowd->longest;
            float away = away_from_eye(crowd, &group->members[i]);

            if (casts_at(crowd, away) && in_reach(middle, size, reach) && sphere_side(planes, 5, middle, size) >= 0)
            {
                add_found(&found_whole, group->first + i, away);
            }
        }
    }
}

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = data;

    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    }

    return hash;
}

uint64_t r3_crowds_hash_tile(uint64_t hash, const float reach[4], const float planes[5][4], int* out_has_casters)
{
    for (int i = 0; i < crowd_count; i++)
    {
        const Crowd* crowd = &crowds[i];
        found_whole.count = 0;
        find_tile_casters(crowd, reach, planes);

        if (found_whole.count == 0)
        {
            continue;
        }

        // Their buffer is made again whenever one of them changes.
        hash = hash_bytes(hash, &crowd->mesh, sizeof(crowd->mesh));
        hash = hash_bytes(hash, &crowd->first_index, sizeof(int) * 2);
        hash = hash_bytes(hash, &crowd->crowd->members, sizeof(crowd->crowd->members));
        hash = hash_bytes(hash, crowd->model, sizeof(crowd->model));
        hash = hash_bytes(hash, found_whole.members, sizeof(uint32_t) * (size_t)found_whole.count);
        *out_has_casters = 1;
    }

    return hash;
}

void r3_crowds_draw_tile(R3PassConstants* constants, const float reach[4], const float planes[5][4], R3DrawKind kind)
{
    for (int i = 0; i < crowd_count; i++)
    {
        const Crowd* crowd = &crowds[i];

        if (crowd->kind == kind && crowd->any_draw >= 0)
        {
            found_whole.count = 0;
            find_tile_casters(crowd, reach, planes);
            draw_casters(constants, crowd, upload(&found_whole, 0));
        }
    }
}
