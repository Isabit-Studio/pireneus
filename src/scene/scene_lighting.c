#include "scene/scene_lighting.h"

#include <SDL3/SDL.h>

#include "renderer/gpu.h"

// An object's lightmap, made when it's first asked for.
typedef struct
{
    GpuBuffer** uvs;             // per piece of its mesh (streaming/mesh_detail.h) ; NULL : not made yet
    GpuBuffer** rects;
    int piece_count;
    Render3DLightmap* lightmaps; // per part ; a NULL texture for parts without one
} ObjectLightmap;

static SceneLighting current;
static ObjectLightmap* lightmaps; // one per baked object, in the bake's order
static int lightmap_count;
static SceneCrowdLightmap* crowds; // one per baked crowd
static uint32_t revision = 1;
static int active;
static int sun_shadows;           // still valid
static int culling;
static int culling_cell;

static void release(void)
{
    revision++;

    if (!current.bake)
    {
        return;
    }

    wait_renderer_idle();
    render3d_set_probe_volume(NULL);

    for (int i = 0; i < lightmap_count; i++)
    {
        for (int p = 0; p < lightmaps[i].piece_count; p++)
        {
            gpu_destroy_buffer(lightmaps[i].uvs[p]);
            gpu_destroy_buffer(lightmaps[i].rects[p]);
        }

        SDL_free(lightmaps[i].uvs);
        SDL_free(lightmaps[i].rects);
        SDL_free(lightmaps[i].lightmaps);
    }

    for (int i = 0; i < bake_crowd_count(current.bake); i++)
    {
        // NULL after the last one.
        for (int p = 0; crowds[i].uvs && crowds[i].uvs[p]; p++)
        {
            gpu_destroy_buffer(crowds[i].uvs[p]);
            gpu_destroy_buffer(crowds[i].rects[p]);
        }

        SDL_free(crowds[i].uvs);
        SDL_free(crowds[i].rects);
    }

    for (int i = 0; current.pages && i < bake_page_count(current.bake); i++)
    {
        if (current.pages[i])
        {
            destroy_texture(current.pages[i]);
        }
    }

    for (int i = 0; current.reflections && i < bake_reflection_probe_count(current.bake); i++)
    {
        environment_destroy(&current.reflections[i]);
    }

    gpu_destroy_buffer(current.probes);
    bake_free(current.bake);
    SDL_free(current.pages);
    SDL_free(current.reflections);
    SDL_free(lightmaps);
    SDL_free(crowds);
    lightmaps = NULL;
    crowds = NULL;
    lightmap_count = 0;
    active = 0;
    SDL_zero(current);
}

void scene_lighting_set(const SceneLighting* lighting)
{
    release();

    if (lighting)
    {
        current = *lighting;
        lightmap_count = bake_object_count(current.bake);
        lightmaps = SDL_calloc((size_t)SDL_max(1, lightmap_count), sizeof(ObjectLightmap));
        crowds = SDL_calloc((size_t)SDL_max(1, bake_crowd_count(current.bake)), sizeof(SceneCrowdLightmap));
    }
}

const SceneLighting* scene_lighting(void)
{
    return current.bake ? &current : NULL;
}

int scene_lighting_active(void)
{
    return active;
}

void scene_lighting_update(const ProjectSettings* settings, const float sun_direction[3])
{
    active = current.bake && settings->use_baked_lighting;
    culling = active && settings->occlusion_culling;
    sun_shadows = 0;

    float baked[3];

    if (active && bake_sun_shadows(current.bake, baked))
    {
        float d = sun_direction[0] * baked[0] + sun_direction[1] * baked[1] + sun_direction[2] * baked[2];
        float length = SDL_sqrtf(sun_direction[0] * sun_direction[0] + sun_direction[1] * sun_direction[1] + sun_direction[2] * sun_direction[2]) *
            SDL_sqrtf(baked[0] * baked[0] + baked[1] * baked[1] + baked[2] * baked[2]);
        sun_shadows = length > 0.0f && d / length > 0.9999f;
    }
}

// What's baked is in the world ; the renderer wants it from the frame's origin.
static void from_origin(const float baked[3], WorldPos origin, float out[3])
{
    Vec3 relative = world_sub(world_pos(baked[0], baked[1], baked[2]), origin);
    out[0] = relative.x;
    out[1] = relative.y;
    out[2] = relative.z;
}

void scene_lighting_begin(WorldPos origin, Vec3 eye, int with_reflections)
{
    WorldPos position = world_add(origin, eye);
    const float point[3] = { (float)position.x, (float)position.y, (float)position.z };
    culling_cell = culling ? bake_culling_cell(current.bake, point) : -1;

    BakeProbeVolume volume;

    if (!active || !current.probes || !bake_probe_volume(current.bake, &volume))
    {
        render3d_set_probe_volume(NULL);
    }
    else
    {
        Render3DProbeVolume probes;
        SDL_zero(probes);
        probes.buffer = current.probes;
        from_origin(volume.origin, origin, probes.origin);
        probes.spacing = volume.spacing;
        probes.levels = volume.levels;
        SDL_memcpy(probes.cells, volume.cells, sizeof(probes.cells));
        probes.blocks_offset = volume.blocks_offset;
        probes.probes_offset = volume.probes_offset;
        SDL_memcpy(probes.sky_sh, volume.sky_sh, sizeof(probes.sky_sh));
        probes.sun_shadows = sun_shadows;
        render3d_set_probe_volume(&probes);
    }

    for (int i = 0; active && with_reflections && current.reflections && i < bake_reflection_probe_count(current.bake); i++)
    {
        const BakeReflectionProbe* baked = bake_reflection_probe(current.bake, i);

        Render3DReflectionProbe probe;
        probe.environment = &current.reflections[i];
        from_origin(baked->position, origin, probe.position);
        from_origin(baked->box_min, origin, probe.box_min);
        from_origin(baked->box_max, origin, probe.box_max);
        probe.blend = baked->blend;
        render3d_add_reflection_probe(&probe);
    }
}

int scene_lighting_bakeable(const SceneObject* object)
{
    return !object->instance && !object->hidden && object->state == SCENE_OBJECT_ACTIVE && scene_object_is_static_for(object, SCENE_STATIC_FOR_LIGHTING) && (object->mesh || object->model[0] || object->terrain[0]) && !object->is_2d;
}

// A UV per vertex : the baked ones, then those found from them. SDL_free() it, unless it's `uvs` itself.
static const float* extend_uvs(const float* uvs, int vertex_count, const TerrainLightmapSource* sources, int source_count)
{
    float* all = source_count > 0 ? SDL_malloc(sizeof(float) * 2 * (size_t)(vertex_count + source_count)) : NULL;

    if (!all)
    {
        return uvs;
    }

    SDL_memcpy(all, uvs, sizeof(float) * 2 * (size_t)vertex_count);

    for (int i = 0; i < source_count; i++)
    {
        float* out = &all[(vertex_count + i) * 2];
        out[0] = out[1] = 0.0f;

        for (int c = 0; c < 3; c++)
        {
            const float* from = &uvs[sources[i].vertices[c] * 2];
            out[0] += from[0] * sources[i].weights[c];
            out[1] += from[1] * sources[i].weights[c];
        }
    }

    return all;
}

// The same for their rectangles : a vertex is in the same chart as those it's between.
static uint16_t* extend_rects(const uint16_t* rects, int vertex_count, const TerrainLightmapSource* sources, int source_count)
{
    uint16_t* all = SDL_malloc(sizeof(uint16_t) * 4 * (size_t)(vertex_count + source_count));

    if (!all)
    {
        return NULL;
    }

    SDL_memcpy(all, rects, sizeof(uint16_t) * 4 * (size_t)vertex_count);

    for (int i = 0; i < source_count; i++)
    {
        SDL_memcpy(&all[(vertex_count + i) * 4], &rects[sources[i].vertices[0] * 4], sizeof(uint16_t) * 4);
    }

    return all;
}

static const Render3DLightmap* find_lightmap(int id, int vertex_count, int part, const MeshDetail* detail, const TerrainLightmapSource* sources,
    int source_count)
{
    ObjectLightmap* lightmap = &lightmaps[id];
    const float* uvs = NULL;
    const int* part_pages = NULL;
    int part_count = 0;

    // None, or it changed since it was baked : its lightmap no longer fits it.
    if (!bake_object_lightmap(current.bake, id, vertex_count, &uvs, &part_pages, &part_count) || part < 0 || part >= part_count)
    {
        return NULL;
    }

    if (!lightmap->uvs)
    {
        const float* all = extend_uvs(uvs, vertex_count, sources, source_count);
        const uint16_t* rects = bake_object_lightmap_rects(current.bake, id);
        uint16_t* all_rects = rects && all != uvs ? extend_rects(rects, vertex_count, sources, source_count) : NULL;
        int count = all == uvs ? vertex_count : vertex_count + source_count;
        rects = all == uvs ? rects : all_rects;
        lightmap->piece_count = detail ? detail->piece_count : 1;
        lightmap->uvs = SDL_calloc((size_t)lightmap->piece_count, sizeof(GpuBuffer*));
        lightmap->rects = SDL_calloc((size_t)lightmap->piece_count, sizeof(GpuBuffer*));

        for (int p = 0; p < lightmap->piece_count; p++)
        {
            size_t first = detail ? (size_t)detail->pieces[p].first_vertex : 0;
            size_t piece_vertices = (size_t)(detail ? detail->pieces[p].vertex_count : count);
            lightmap->uvs[p] = gpu_create_buffer(all + first * 2, sizeof(float) * 2 * piece_vertices);
            lightmap->rects[p] = rects ? gpu_create_buffer(rects + first * 4, sizeof(uint16_t) * 4 * piece_vertices) : NULL;
        }

        SDL_free(all_rects);

        if (all != uvs)
        {
            SDL_free((void*)all);
        }

        lightmap->lightmaps = SDL_calloc((size_t)part_count, sizeof(Render3DLightmap));

        for (int p = 0; p < part_count; p++)
        {
            if (part_pages[p] >= 0 && part_pages[p] < bake_page_count(current.bake) && current.pages && current.pages[part_pages[p]])
            {
                lightmap->lightmaps[p].texture = current.pages[part_pages[p]];
                int piece = detail && p < detail->part_count ? detail->parts[p].piece : 0;
                lightmap->lightmaps[p].uvs = lightmap->uvs[piece];
                lightmap->lightmaps[p].rects = lightmap->rects[piece];
                lightmap->lightmaps[p].scale_offset[0] = 1.0f;
                lightmap->lightmaps[p].scale_offset[1] = 1.0f;
            }
        }
    }

    return lightmap->lightmaps[part].texture && lightmap->lightmaps[part].uvs ? &lightmap->lightmaps[part] : NULL;
}

int scene_lighting_options(const SceneObject* object, int vertex_count, int part, const MeshDetail* detail, int alpha_tested,
    Render3DDrawOptions* out_options)
{
    SDL_zerop(out_options);

    if (!active || !scene_lighting_bakeable(object))
    {
        return -1;
    }

    int id = bake_find_object(current.bake, bake_key(object->name));

    out_options->lightmap = id >= 0 ? find_lightmap(id, vertex_count, part, detail, NULL, 0) : NULL;
    out_options->static_shadows = !alpha_tested && bake_probes_cover_scene(current.bake); // what moves outside the volumes needs its shadow

    return id;
}

int scene_lighting_has_mesh(const SceneObject* object, uint32_t key)
{
    return active && scene_lighting_bakeable(object) && bake_find_object(current.bake, key) >= 0;
}

int scene_lighting_mesh_options(const SceneObject* object, uint32_t key, int vertex_count, const TerrainLightmapSource* sources,
    int source_count, Render3DDrawOptions* out_options)
{
    SDL_zerop(out_options);

    if (!active || !scene_lighting_bakeable(object))
    {
        return -1;
    }

    int id = bake_find_object(current.bake, key);

    // Not baked as it is now : its shadows aren't in the others' either.
    if (id >= 0)
    {
        out_options->lightmap = find_lightmap(id, vertex_count, 0, NULL, sources, source_count);
        out_options->static_shadows = bake_probes_cover_scene(current.bake);
    }

    return id;
}

const SceneCrowdLightmap* scene_lighting_crowd(int crowd, int vertex_count, const MeshDetail* detail)
{
    const BakeCrowdLightmaps* baked = bake_crowd(current.bake, crowd);
    SceneCrowdLightmap* lightmap = &crowds[crowd];

    if (baked->vertex_count != vertex_count)
    {
        return NULL;
    }

    lightmap->baked = baked;

    if (baked->uvs && !lightmap->uvs)
    {
        int piece_count = detail ? detail->piece_count : 1;
        lightmap->uvs = SDL_calloc((size_t)piece_count + 1, sizeof(GpuBuffer*));
        lightmap->rects = SDL_calloc((size_t)piece_count + 1, sizeof(GpuBuffer*));

        for (int p = 0; p < piece_count; p++)
        {
            size_t first = detail ? (size_t)detail->pieces[p].first_vertex : 0;
            size_t count = (size_t)(detail ? detail->pieces[p].vertex_count : vertex_count);
            lightmap->uvs[p] = gpu_create_buffer(baked->uvs + first * 2, sizeof(float) * 2 * count);
            lightmap->rects[p] = gpu_create_buffer(baked->rects + first * 4, sizeof(uint16_t) * 4 * count);
        }
    }

    return lightmap;
}

uint32_t scene_lighting_revision(void)
{
    return revision;
}

int scene_lighting_visible(int id)
{
    return !active || bake_visible_from(current.bake, culling_cell, id);
}

int scene_lighting_shadows_baked(void)
{
    return active && bake_probes_cover_scene(current.bake);
}

int scene_lighting_light_baked_out(const SceneObject* object)
{
    return active && !object->instance && object->light_mode == SCENE_LIGHT_BAKED;
}
