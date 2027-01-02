#include "scene/scene_vegetation.h"

#include <SDL3/SDL.h>

#include "assets/assets.h"
#include "jobs/jobs.h"
#include "renderer/gpu.h"
#include "scene/scene_detail.h"
#include "scene/scene_impostor.h"
#include "scene/scene_lighting.h"
#include "terrain/terrain_plants.h"

#define RETIRE_DELAY 3      // frames : the GPU may still be drawing what was just replaced
#define FADE_LENGTH 0.1f    // of the distance : as the objects' (scene_impostor.c)
#define FOREVER 1e30f

// What the lighting in use has of a type's plants, for one of the objects that have the terrain.
typedef struct
{
    char object[64];
    uint32_t revision;      // scene_lighting_revision()
    int crowd;              // of the bake ; -1 : it has none of them
    GpuBuffer* lights;      // Render3DCrowdLight ; NULL : no lightmaps
    uint8_t* groups;        // Render3DCrowdLightmap::baked_groups
} TypeLight;

// A type's plants, on the GPU and for the culling : a group per chunk.
typedef struct
{
    float sphere[4];        // around its model, in its space, when they were placed
    float sink;             // the type's, then
    int count;
    Render3DCrowdMember* members;
    float* spheres;
    Render3DCrowdGroup* groups;
    Render3DCrowd crowd;    // members : NULL if there are none
    int* chunks;            // each group's
    uint32_t* hashes;       // the same : terrain_hash_plants()
    TypeLight* lights;      // one per object that it was drawn for
    int light_count;
} TypePlants;

typedef struct
{
    uint32_t id;            // Terrain::id
    uint32_t revision;      // Terrain::plants_revision ; 0 : never
    int chunk_count;
    uint32_t* revisions;    // the chunks'
    uint32_t* chunk_types;  // a bit for each type that they had, then
    TypePlants types[TERRAIN_MAX_PLANT_TYPES];
    int last_used;
} Entry;

typedef struct
{
    GpuBuffer* buffer;
    int frame;
} Retired;

static Entry** entries;     // each where it was created : the renderer points at their crowds
static int entry_count;
static int entry_capacity;
static Retired* retired;
static int retired_count;
static int retired_capacity;
static int frame_number;

static void retire(GpuBuffer* buffer)
{
    if (!buffer)
    {
        return;
    }

    if (retired_count == retired_capacity)
    {
        int capacity = SDL_max(64, retired_capacity * 2);
        Retired* grown = SDL_realloc(retired, sizeof(Retired) * (size_t)capacity);

        if (!grown)
        {
            wait_renderer_idle();
            gpu_destroy_buffer(buffer);
            return;
        }

        retired = grown;
        retired_capacity = capacity;
    }

    retired[retired_count].buffer = buffer;
    retired[retired_count++].frame = frame_number;
}

static void free_type(TypePlants* plants)
{
    for (int i = 0; i < plants->light_count; i++)
    {
        retire(plants->lights[i].lights);
        SDL_free(plants->lights[i].groups);
    }

    SDL_free(plants->lights);
    SDL_free(plants->chunks);
    SDL_free(plants->hashes);
    retire(plants->crowd.members);
    SDL_free(plants->members);
    SDL_free(plants->spheres);
    SDL_free(plants->groups);
    SDL_zerop(plants);
}

static void free_entry(Entry* entry)
{
    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        free_type(&entry->types[t]);
    }

    SDL_free(entry->revisions);
    SDL_free(entry->chunk_types);
    SDL_free(entry);
}

static Entry* find_entry(const Terrain* terrain)
{
    for (int i = 0; i < entry_count; i++)
    {
        if (entries[i]->id == terrain->id)
        {
            return entries[i];
        }
    }

    return NULL;
}

static Entry* add_entry(const Terrain* terrain)
{
    if (entry_count == entry_capacity)
    {
        int capacity = SDL_max(8, entry_capacity * 2);
        Entry** grown = SDL_realloc(entries, sizeof(Entry*) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        entries = grown;
        entry_capacity = capacity;
    }

    Entry* entry = SDL_calloc(1, sizeof(Entry));

    if (!entry)
    {
        return NULL;
    }

    entry->id = terrain->id;
    entry->chunk_count = terrain_chunk_count(terrain);
    entry->revisions = SDL_calloc((size_t)entry->chunk_count, sizeof(uint32_t));
    entry->chunk_types = SDL_calloc((size_t)entry->chunk_count, sizeof(uint32_t));

    if (!entry->revisions || !entry->chunk_types)
    {
        free_entry(entry);
        return NULL;
    }

    entries[entry_count++] = entry;
    return entry;
}

// --- Where they are -----------------------------------------------------------------------------------

static int model_sphere(const ModelAsset* model, float out[4])
{
    float lo[3] = { 1e30f, 1e30f, 1e30f };
    float hi[3] = { -1e30f, -1e30f, -1e30f };

    for (int s = 0; s < model->submesh_count; s++)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            lo[axis] = SDL_min(lo[axis], model->submeshes[s].bounds[axis]);
            hi[axis] = SDL_max(hi[axis], model->submeshes[s].bounds[axis + 3]);
        }
    }

    if (model->submesh_count == 0)
    {
        return 0;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = (lo[axis] + hi[axis]) * 0.5f;
    }

    out[3] = vec3_length(vec3(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2])) * 0.5f;
    return 1;
}

typedef struct
{
    const Terrain* terrain;
    TypePlants* plants;
    int type;
} Placing;

static void place_groups(void* context, int begin, int end)
{
    const Placing* placing = context;
    const TypePlants* plants = placing->plants;

    for (int g = begin; g < end; g++)
    {
        const TerrainChunk* chunk = &placing->terrain->data[plants->chunks[g]];
        Render3DCrowdGroup* group = &plants->groups[g];
        float lo[3] = { 1e30f, 1e30f, 1e30f };
        float hi[3] = { -1e30f, -1e30f, -1e30f };
        int count = 0;
        plants->hashes[g] = terrain_hash_plants(placing->terrain, plants->chunks[g], placing->type);
        group->scale[0] = 1e30f;
        group->scale[1] = 0.0f;

        for (int i = 0; i < chunk->plant_count; i++)
        {
            const TerrainPlant* plant = &chunk->plants[i];

            if (plant->type != placing->type)
            {
                continue;
            }

            Render3DCrowdMember* member = &plants->members[group->first + count];
            float* sphere = &plants->spheres[(group->first + count++) * 4];
            Mat4 m = terrain_plant_matrix(placing->terrain, plant);
            float center[4];
            float q[4];

            mat4_transform(m, plants->sphere[0], plants->sphere[1], plants->sphere[2], 1.0f, center);
            terrain_plant_rotation(plant, q);
            member->scale = plant->scale;
            sphere[3] = plants->sphere[3] * plant->scale;

            for (int c = 0; c < 4; c++)
            {
                member->rotation[c] = (int16_t)SDL_lroundf(SDL_clamp(q[c], -1.0f, 1.0f) * 32767.0f);
            }

            for (int axis = 0; axis < 3; axis++)
            {
                member->position[axis] = m.m[axis * 4 + 3];
                sphere[axis] = center[axis];
                lo[axis] = SDL_min(lo[axis], center[axis] - sphere[3]);
                hi[axis] = SDL_max(hi[axis], center[axis] + sphere[3]);
            }

            group->scale[0] = SDL_min(group->scale[0], plant->scale);
            group->scale[1] = SDL_max(group->scale[1], plant->scale);
        }

        for (int axis = 0; axis < 3; axis++)
        {
            group->sphere[axis] = (lo[axis] + hi[axis]) * 0.5f;
        }

        // The group's sphere has to hold each of theirs.
        for (int i = 0; i < count; i++)
        {
            const float* s = &plants->spheres[(group->first + i) * 4];
            Vec3 away = vec3(s[0] - group->sphere[0], s[1] - group->sphere[1], s[2] - group->sphere[2]);
            group->sphere[3] = SDL_max(group->sphere[3], vec3_length(away) + s[3]);
        }
    }
}

static void place_type(Entry* entry, const Terrain* terrain, int type, const float sphere[4])
{
    TypePlants* plants = &entry->types[type];
    int* chunks = SDL_malloc(sizeof(int) * (size_t)entry->chunk_count);
    int* counts = SDL_malloc(sizeof(int) * (size_t)entry->chunk_count);
    int group_count = 0;
    int count = 0;
    free_type(plants);
    SDL_memcpy(plants->sphere, sphere, sizeof(plants->sphere));
    plants->sink = terrain->plant_types[type].sink;

    for (int c = 0; chunks && counts && c < entry->chunk_count; c++)
    {
        int there = 0;

        for (int i = 0; (entry->chunk_types[c] >> type & 1u) && i < terrain->data[c].plant_count; i++)
        {
            there += terrain->data[c].plants[i].type == type;
        }

        if (there > 0)
        {
            chunks[group_count] = c;
            counts[group_count++] = there;
            count += there;
        }
    }

    if (count > 0)
    {
        plants->members = SDL_malloc(sizeof(Render3DCrowdMember) * (size_t)count);
        plants->spheres = SDL_malloc(sizeof(float) * 4 * (size_t)count);
        plants->groups = SDL_calloc((size_t)group_count, sizeof(Render3DCrowdGroup));
        plants->hashes = SDL_malloc(sizeof(uint32_t) * (size_t)group_count);
    }

    if (plants->members && plants->spheres && plants->groups && plants->hashes)
    {
        plants->chunks = chunks;
        chunks = NULL;
        int first = 0;

        for (int g = 0; g < group_count; g++)
        {
            Render3DCrowdGroup* group = &plants->groups[g];
            group->members = &plants->members[first];
            group->spheres = &plants->spheres[first * 4];
            group->first = first;
            group->count = counts[g];
            first += counts[g];
        }

        Placing placing = { terrain, plants, type };
        jobs_parallel_for(group_count, 8, place_groups, &placing);
        plants->count = count;
        plants->crowd.members = gpu_create_buffer(plants->members, sizeof(Render3DCrowdMember) * (size_t)count);
        plants->crowd.groups = plants->groups;
        plants->crowd.group_count = group_count;
    }

    SDL_free(chunks);
    SDL_free(counts);
}

void scene_vegetation_update(const Terrain* terrain)
{
    Entry* entry = find_entry(terrain);
    entry = entry ? entry : add_entry(terrain);

    if (!entry)
    {
        return;
    }

    uint32_t changed = 0;
    entry->last_used = frame_number;

    for (int c = 0; entry->revision != terrain->plants_revision && c < entry->chunk_count; c++)
    {
        const TerrainChunk* chunk = &terrain->data[c];

        if (entry->revisions[c] != chunk->plants_revision)
        {
            uint32_t types = 0;

            for (int i = 0; i < chunk->plant_count; i++)
            {
                types |= 1u << chunk->plants[i].type;
            }

            changed |= types | entry->chunk_types[c];
            entry->chunk_types[c] = types;
            entry->revisions[c] = chunk->plants_revision;
        }
    }

    entry->revision = terrain->plants_revision;

    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        const TerrainPlantType* type = &terrain->plant_types[t];
        TypePlants* plants = &entry->types[t];
        const ModelAsset* model = type->model[0] ? assets_model(type->model) : NULL;
        float sphere[4];

        if (!model || !model_sphere(model, sphere))
        {
            free_type(plants);
        }
        else if ((changed >> t & 1u) || plants->sink != type->sink || SDL_memcmp(plants->sphere, sphere, sizeof(sphere)) != 0)
        {
            place_type(entry, terrain, t, sphere);
        }
    }
}

void scene_vegetation_end_update(void)
{
    int kept = 0;
    frame_number++;

    for (int i = 0; i < entry_count; i++)
    {
        if (frame_number - entries[i]->last_used > RETIRE_DELAY)
        {
            free_entry(entries[i]);
        }
        else
        {
            entries[kept++] = entries[i];
        }
    }

    entry_count = kept;
    kept = 0;

    for (int i = 0; i < retired_count; i++)
    {
        if (frame_number - retired[i].frame > RETIRE_DELAY)
        {
            gpu_destroy_buffer(retired[i].buffer);
        }
        else
        {
            retired[kept++] = retired[i];
        }
    }

    retired_count = kept;
}

void scene_vegetation_clear(void)
{
    for (int i = 0; i < entry_count; i++)
    {
        free_entry(entries[i]);
    }

    for (int i = 0; i < retired_count; i++)
    {
        gpu_destroy_buffer(retired[i].buffer);
    }

    SDL_free(entries);
    SDL_free(retired);
    entries = NULL;
    retired = NULL;
    entry_count = entry_capacity = 0;
    retired_count = retired_capacity = 0;
}

// --- How they're drawn --------------------------------------------------------------------------------

void scene_vegetation_object(const TerrainPlantType* type, SceneObject* out)
{
    SDL_zerop(out);
    SDL_strlcpy(out->model, type->model, sizeof(out->model));
    SDL_strlcpy(out->material, type->material, sizeof(out->material));
    SDL_strlcpy(out->impostor, type->impostor, sizeof(out->impostor));
    out->override_material = type->material[0] != 0;
    out->impostor_distance = type->impostor_distance;
}

// From where to where each of the two shows, in meters for a scale of 1.
typedef struct
{
    const Impostor* impostor; // NULL : the model alone, until the end
    Render3DCrowdRange model;
    Render3DCrowdRange far;
} Ranges;

static Ranges find_ranges(const TerrainPlantType* type, const Mat4* matrix, const SceneView* view)
{
    Ranges ranges = { NULL, RENDER3D_ALWAYS, RENDER3D_ALWAYS };
    const Impostor* impostor = type->impostor[0] ? assets_impostor(type->impostor) : NULL;
    SceneObject object;
    scene_vegetation_object(type, &object);

    // Baked from something else : it would change under the camera's eyes.
    if (impostor && impostor->header.look == scene_impostor_look(&object))
    {
        ranges.impostor = impostor;
    }

    if (view->orthographic)
    {
        // The same size everywhere : one or the other.
        ranges.impostor = ranges.impostor && scene_impostor_fade(&object, &impostor->header, matrix, view) >= 1.0f ? impostor : NULL;
        ranges.model.leave[0] = ranges.impostor ? -2.0f : ranges.model.leave[0];
        ranges.model.leave[1] = ranges.impostor ? -1.0f : ranges.model.leave[1];
        return ranges;
    }

    float end = type->draw_distance > 0.0f ? type->draw_distance : FOREVER;
    float start = ranges.impostor ? scene_impostor_distance(&object, &impostor->header, matrix, view) : FOREVER;

    if (start * (1.0f + FADE_LENGTH) < end * (1.0f - FADE_LENGTH))
    {
        ranges.model.leave[0] = ranges.far.appear[0] = start;
        ranges.model.leave[1] = ranges.far.appear[1] = start * (1.0f + FADE_LENGTH);
        ranges.far.leave[0] = end * (1.0f - FADE_LENGTH);
        ranges.far.leave[1] = end;
    }
    else
    {
        ranges.impostor = NULL;
        ranges.model.leave[0] = end * (1.0f - FADE_LENGTH);
        ranges.model.leave[1] = end;
    }

    return ranges;
}

static void plant_material(const TerrainPlantType* type, const PbrMaterial* source, PbrMaterial* out)
{
    *out = *source;

    // Missing : the model's own.
    if (type->material[0] && assets_material(type->material))
    {
        assets_surface(type->material, out);
    }
}

int scene_vegetation_add_model(const TerrainPlantType* type)
{
    const ModelAsset* model = type->model[0] ? assets_model(type->model) : NULL;
    Mat4 identity = mat4_identity();

    for (int s = 0; model && s < model->submesh_count; s++)
    {
        const ModelSubmesh* submesh = &model->submeshes[s];
        PbrMaterial material;
        plant_material(type, &model->materials[submesh->material], &material);
        render3d_add(model->mesh, submesh->first_index, submesh->index_count, identity.m, submesh->bounds, &material, NULL);
    }

    return model && model->submesh_count > 0;
}

static void find_light(const TypePlants* plants, const SceneObject* object, int type, int vertex_count, TypeLight* light)
{
    const SceneLighting* lighting = scene_lighting();
    int group_count = plants->crowd.group_count;
    SDL_strlcpy(light->object, object->name, sizeof(light->object));
    light->revision = scene_lighting_revision();
    light->crowd = -1;

    if (!lighting || bake_crowd_count(lighting->bake) == 0)
    {
        return;
    }

    Render3DCrowdLight* lights = NULL;
    light->groups = light->groups ? light->groups : SDL_malloc((size_t)group_count);

    for (int g = 0; light->groups && g < group_count; g++)
    {
        const Render3DCrowdGroup* group = &plants->groups[g];
        const BakeCrowdGroup* baked = bake_find_crowd_group(lighting->bake, terrain_plants_bake_key(object->name, plants->chunks[g], type, plants->hashes[g]));
        light->groups[g] = 0;

        if (!baked || baked->count != group->count || (light->crowd >= 0 && light->crowd != baked->crowd))
        {
            continue;
        }

        const BakeCrowdLightmaps* crowd = bake_crowd(lighting->bake, baked->crowd);

        // Another model, under the same name.
        if (crowd->vertex_count != vertex_count)
        {
            continue;
        }

        light->crowd = baked->crowd;
        light->groups[g] = 1;
        lights = lights || !crowd->lights ? lights : SDL_calloc((size_t)plants->count, sizeof(Render3DCrowdLight));

        for (int i = 0; lights && i < group->count; i++)
        {
            const BakeCrowdLight* from = &crowd->lights[baked->first + i];
            Render3DCrowdLight* to = &lights[group->first + i];
            Texture* page = from->page != BAKE_NO_PAGE && lighting->pages ? lighting->pages[from->page] : NULL;
            to->page = page ? gpu_texture_index(page) + 1u : 0u;
            to->corner[0] = from->x;
            to->corner[1] = from->y;
            SDL_memcpy(to->up, from->up, sizeof(to->up));
            SDL_memcpy(to->down, from->down, sizeof(to->down));
        }
    }

    light->lights = lights ? gpu_create_buffer(lights, sizeof(Render3DCrowdLight) * (size_t)plants->count) : NULL;
    SDL_free(lights);
}

// NULL : none of them is in the lighting in use.
static const TypeLight* type_light(TypePlants* plants, const SceneObject* object, int type, int vertex_count)
{
    TypeLight* light = NULL;

    if (!scene_lighting_active() || !scene_lighting_bakeable(object))
    {
        return NULL;
    }

    for (int i = 0; i < plants->light_count && !light; i++)
    {
        light = SDL_strcmp(plants->lights[i].object, object->name) == 0 ? &plants->lights[i] : NULL;
    }

    if (!light)
    {
        TypeLight* grown = SDL_realloc(plants->lights, sizeof(TypeLight) * (size_t)(plants->light_count + 1));

        if (!grown)
        {
            return NULL;
        }

        plants->lights = grown;
        light = &plants->lights[plants->light_count++];
        SDL_zerop(light);
    }

    if (light->revision != scene_lighting_revision())
    {
        retire(light->lights);
        light->lights = NULL;
        find_light(plants, object, type, vertex_count, light);
    }

    return light->crowd >= 0 ? light : NULL;
}

// One of its parts, each of its levels of detail over its own distances.
static void add_part(const TerrainPlantType* type, const ModelAsset* model, int part, const Render3DCrowd* crowd, const Mat4* matrix, const Ranges* ranges,
    Render3DDrawOptions* options)
{
    const ModelSubmesh* submesh = &model->submeshes[part];
    const MeshDetail* detail = model->detail;
    PbrMaterial material;
    plant_material(type, &model->materials[submesh->material], &material);
    options->static_shadows = scene_lighting_shadows_baked() && material.alpha_cutoff <= 0.0f; // the bake can't see holes

    if (!detail)
    {
        render3d_add_crowd(model->mesh, submesh->first_index, submesh->index_count, matrix->m, &material, crowd, &ranges->model, options);
        return;
    }

    const DetailPiece* piece = &detail->pieces[detail->parts[part].piece];
    const DetailLevel* levels = detail->parts[part].levels;
    int level = scene_detail_finest(detail, part);
    Vec3 corner = vec3(SDL_max(-submesh->bounds[0], submesh->bounds[3]), SDL_max(-submesh->bounds[1], submesh->bounds[4]),
        SDL_max(-submesh->bounds[2], submesh->bounds[5]));
    float from[2] = { ranges->model.appear[0], ranges->model.appear[1] };

    while (from[1] < ranges->model.leave[1])
    {
        Render3DCrowdRange range = ranges->model;
        int next = level + 1;
        float until = FOREVER;

        // Those that are the same as the one before only make more draws.
        while (next < piece->level_count && levels[next].index_count == levels[level].index_count)
        {
            next++;
        }

        if (next < piece->level_count)
        {
            until = scene_detail_distance(levels[next].error, vec3_length(corner), matrix->m);
        }

        range.appear[0] = from[0];
        range.appear[1] = from[1];

        if (until < range.leave[1])
        {
            // At once : there's nothing to see.
            range.leave[0] = until * 0.999f;
            range.leave[1] = until;
        }

        if (range.leave[1] > SDL_max(range.appear[1], 0.0f))
        {
            render3d_add_crowd(piece->mesh, levels[level].first_index, levels[level].index_count, matrix->m, &material, crowd, &range, options);
            from[0] = range.leave[0];
            from[1] = range.leave[1];
        }

        if (next >= piece->level_count)
        {
            break;
        }

        level = next;
    }
}

void scene_vegetation_add(const SceneObject* object, const Terrain* terrain, const Mat4* matrix, const SceneView* view)
{
    Entry* entry = find_entry(terrain);

    for (int t = 0; entry && t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        const TerrainPlantType* type = &terrain->plant_types[t];
        TypePlants* plants = &entry->types[t];
        const ModelAsset* model = plants->crowd.members ? assets_model(type->model) : NULL;

        if (!model)
        {
            continue;
        }

        Ranges ranges = find_ranges(type, matrix, view);
        Render3DDrawOptions options;
        SDL_zero(options);
        options.no_shadows = !type->casts_shadows;

        int vertex_count = model->vertex_count;
        const TypeLight* light = type_light(plants, object, t, vertex_count);
        const SceneCrowdLightmap* baked = light ? scene_lighting_crowd(light->crowd, vertex_count, model->detail) : NULL;
        Render3DCrowdLightmap lightmap;
        SDL_zero(lightmap);
        int opaque = 1;

        if (baked)
        {
            lightmap.lights = light->lights;
            lightmap.baked_groups = light->groups;
            lightmap.shadowed = scene_lighting_shadows_baked();
            lightmap.page_size = bake_page_size(scene_lighting()->bake);
            options.crowd_lightmap = &lightmap;
        }

        for (int s = 0; s < model->submesh_count; s++)
        {
            int piece = model->detail ? model->detail->parts[s].piece : 0;
            lightmap.uvs = baked && baked->uvs ? baked->uvs[piece] : NULL;
            lightmap.rects = baked && baked->uvs ? baked->rects[piece] : NULL;
            add_part(type, model, s, &plants->crowd, matrix, &ranges, &options);
            opaque &= options.static_shadows;
        }

        if (ranges.impostor)
        {
            Render3DImpostor draw = ranges.impostor->draw;
            draw.light = NULL;
            options.static_shadows = opaque;
            render3d_add_impostor_crowd(&draw, matrix->m, &plants->crowd, &ranges.far, &options);
        }
    }
}

// --- Streaming ----------------------------------------------------------------------------------------

static int is_in_view(const float (*planes)[4], const float center[3], float radius)
{
    for (int p = 0; p < 6; p++)
    {
        if (planes[p][0] * center[0] + planes[p][1] * center[1] + planes[p][2] * center[2] + planes[p][3] < -radius)
        {
            return 0;
        }
    }

    return 1;
}

// The one that's seen the closest, for its size : its member ; -1 : none that close. `planes` : NULL, or among those in view.
static int find_closest(const TypePlants* plants, const Mat4* matrix, float longest, Vec3 eye, const float (*planes)[4], float limit)
{
    int closest = -1;

    for (int g = 0; g < plants->crowd.group_count; g++)
    {
        const Render3DCrowdGroup* group = &plants->groups[g];
        float center[4];
        mat4_transform(*matrix, group->sphere[0], group->sphere[1], group->sphere[2], 1.0f, center);
        float away = vec3_length(vec3_sub(vec3(center[0], center[1], center[2]), eye)) - group->sphere[3] * longest;

        if (away / group->scale[1] >= limit || (planes && !is_in_view(planes, center, group->sphere[3] * longest)))
        {
            continue;
        }

        for (int i = 0; i < group->count; i++)
        {
            const float* p = group->members[i].position;
            float at[4];
            mat4_transform(*matrix, p[0], p[1], p[2], 1.0f, at);
            away = vec3_length(vec3_sub(vec3(at[0], at[1], at[2]), eye)) / group->members[i].scale;

            if (away < limit)
            {
                const float* s = &group->spheres[i * 4];
                mat4_transform(*matrix, s[0], s[1], s[2], 1.0f, center);

                if (!planes || is_in_view(planes, center, s[3] * longest))
                {
                    limit = away;
                    closest = group->first + i;
                }
            }
        }
    }

    return closest;
}

static Mat4 member_matrix(const Render3DCrowdMember* member, const Mat4* matrix)
{
    Mat4 m = mat4_identity();
    const float q[4] = { (float)member->rotation[0] / 32767.0f, (float)member->rotation[1] / 32767.0f, (float)member->rotation[2] / 32767.0f,
        (float)member->rotation[3] / 32767.0f };
    float s = member->scale;
    m.m[0] = (1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2])) * s;
    m.m[1] = 2.0f * (q[0] * q[1] - q[2] * q[3]) * s;
    m.m[2] = 2.0f * (q[0] * q[2] + q[1] * q[3]) * s;
    m.m[4] = 2.0f * (q[0] * q[1] + q[2] * q[3]) * s;
    m.m[5] = (1.0f - 2.0f * (q[0] * q[0] + q[2] * q[2])) * s;
    m.m[6] = 2.0f * (q[1] * q[2] - q[0] * q[3]) * s;
    m.m[8] = 2.0f * (q[0] * q[2] - q[1] * q[3]) * s;
    m.m[9] = 2.0f * (q[1] * q[2] + q[0] * q[3]) * s;
    m.m[10] = (1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1])) * s;
    m.m[3] = member->position[0];
    m.m[7] = member->position[1];
    m.m[11] = member->position[2];
    return mat4_multiply(*matrix, m);
}

void scene_vegetation_want(const Terrain* terrain, const Mat4* matrix, const SceneView* view)
{
    const Entry* entry = find_entry(terrain);
    const float* m = matrix->m;
    float longest = SDL_max(vec3_length(vec3(m[0], m[4], m[8])), SDL_max(vec3_length(vec3(m[1], m[5], m[9])), vec3_length(vec3(m[2], m[6], m[10]))));
    float planes[6][4];
    render3d_frustum_planes(view->view_projection, planes);

    for (int t = 0; entry && t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        const TerrainPlantType* type = &terrain->plant_types[t];
        const TypePlants* plants = &entry->types[t];
        const ModelAsset* model = plants->crowd.members ? assets_model(type->model) : NULL;

        if (!model)
        {
            continue;
        }

        Ranges ranges = find_ranges(type, matrix, view);

        for (int visible = 0; visible <= 1; visible++)
        {
            int closest = find_closest(plants, matrix, longest, view->eye, visible ? planes : NULL, ranges.model.leave[1]);

            if (closest < 0)
            {
                break;
            }

            Mat4 placed = member_matrix(&plants->members[closest], matrix);

            for (int s = 0; s < model->submesh_count; s++)
            {
                PbrMaterial material;
                int textures[SCENE_DETAIL_TEXTURES];
                plant_material(type, &model->materials[model->submeshes[s].material], &material);
                scene_detail_find_textures(&material, textures);
                SceneDetailUse use = { model->detail, s, !visible, placed.m, model->submeshes[s].bounds, material.uv_scale, textures };
                scene_detail_want(&use);
            }
        }
    }
}
