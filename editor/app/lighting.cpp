// Baking the lighting (bake/bake.h) : the Lighting menu, a bake running in the background with its progress, and its
// result, saved next to the scene (<scene>.bake) and given to the engine, that draws with it (scene/scene_lighting.h).
//
// Reflection probes are captured after the rest, by the renderer itself : one cube face per frame, read
// back, then turned into a prefiltered panorama like the sky's.

#include "editor.h"

#include "bake/bake.h"
#include "meshedit/edit_mesh_gpu.h"
#include "render/environment_build.h"
#include "renderer/gpu.h"
#include "renderer/render3d/half_float.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene_lighting.h"
#include "scene/scene_render.h"
#include "terrain/terrain_bake.h"
#include "terrain/terrain_plants.h"

#define LEAVES_SEE_THROUGH 0.5f // of the light : the bake can't see the holes of alpha-tested vegetation, only know that there are

static BakeJob* job;
static TerrainBake* job_terrains;        // the terrains being baked
static char job_scene[ASSET_PATH_SIZE];  // the scene being baked

static char baked_scene[ASSET_PATH_SIZE]; // the scene the lighting in use belongs to ; "" : none is
static unsigned bake_number;              // one more each time it changes
static GpuBuffer* probe_points;           // where the probes and bricks are, made once asked for (render_debug.cpp)
static int probe_point_count;
static int brick_count;

// A capture in progress : the probes' objects, the current one and face.
static int capturing;
static int capture_objects[SCENE_MAX_OBJECTS];
static int capture_count;
static int capture_index;
static int capture_face;
static int capture_size;
static int face_rendered;                 // this frame rendered a face : read it back next update
static float* capture_faces[6];           // RGB
static BakeReflectionProbe captured[SCENE_MAX_OBJECTS]; // done so far, their pixels owned

static void start_capture(void);

static void stop_capture(void)
{
    capturing = 0;

    for (int i = 0; i < SCENE_MAX_OBJECTS; i++)
    {
        SDL_free((void*)captured[i].pixels);
        captured[i].pixels = NULL;
    }
}

static void bake_path(const char* scene_path, char* out, size_t size)
{
    char relative[ASSET_PATH_SIZE];
    SDL_snprintf(relative, sizeof(relative), "%s", scene_path);
    char* dot = SDL_strrchr(relative, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SDL_strlcat(relative, ".bake", sizeof(relative));
    asset_absolute_path(relative, out, size);
}

static void unload(void)
{
    bake_number++;
    baked_scene[0] = '\0';
    scene_lighting_set(NULL);

    if (probe_points)
    {
        wait_renderer_idle();
        gpu_destroy_buffer(probe_points);
        probe_points = NULL;
    }
}

// A reflection probe's panorama, prefiltered.
static void load_reflections(const BakeReflectionProbe* probe, Environment* out)
{
    size_t texels = (size_t)probe->width * (size_t)probe->height;
    float* rgb = (float*)SDL_malloc(sizeof(float) * 3 * SDL_max(1, texels));

    for (size_t t = 0; t < texels; t++)
    {
        for (int c = 0; c < 3; c++)
        {
            rgb[t * 3 + c] = half_to_float(probe->pixels[t * 4 + c]);
        }
    }

    environment_create_from_pixels(rgb, probe->width, probe->height, out);
    SDL_free(rgb);
}

// Gives a bake to the engine, with its textures.
static void use(BakeResult* result, const char* scene_path)
{
    unload();
    SDL_snprintf(baked_scene, sizeof(baked_scene), "%s", scene_path);

    SceneLighting lighting;
    int page_count = bake_page_count(result);
    int probe_count = bake_reflection_probe_count(result);
    lighting.bake = result;
    lighting.pages = (Texture**)SDL_calloc((size_t)SDL_max(1, page_count), sizeof(Texture*));
    lighting.reflections = (Environment*)SDL_calloc((size_t)SDL_max(1, probe_count), sizeof(Environment));
    lighting.probes = NULL;

    for (int i = 0; i < page_count; i++)
    {
        GpuTextureDesc desc;
        SDL_zero(desc);
        desc.width = desc.height = bake_page_size(result);
        desc.mip_count = 1;
        desc.format = GPU_FORMAT_RGBA16F;
        desc.usage = GPU_USAGE_SAMPLED;
        desc.mips[0] = bake_page_pixels(result, i);
        lighting.pages[i] = gpu_create_texture(&desc);
    }

    for (int i = 0; i < probe_count; i++)
    {
        load_reflections(bake_reflection_probe(result, i), &lighting.reflections[i]);
    }

    BakeProbeVolume volume;

    if (bake_probe_volume(result, &volume))
    {
        lighting.probes = gpu_create_buffer(volume.data, volume.size);
    }

    scene_lighting_set(&lighting);
}

void lighting_scene_loaded(void)
{
    stop_capture(); // it was of the previous scene

    if (SDL_strcmp(baked_scene, editor_scene_path) == 0)
    {
        return;
    }

    unload();

    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    bake_path(editor_scene_path, path, sizeof(path));
    BakeResult* result = bake_load(path);

    if (result)
    {
        use(result, editor_scene_path);
    }
}

// Lighting is baked in floats, around the world's origin : scenes that are baked aren't far from it.
static Mat4 world_matrix(const SceneObject* object)
{
    return scene_object_matrix(object, world_pos(0.0, 0.0, 0.0));
}

static void add_box(float bounds[6], Mat4 matrix, const float box[6])
{
    for (int c = 0; c < 8; c++)
    {
        float p[4];
        mat4_transform(matrix, box[(c & 1) ? 3 : 0], box[(c & 2) ? 4 : 1], box[(c & 4) ? 5 : 2], 1.0f, p);

        for (int axis = 0; axis < 3; axis++)
        {
            bounds[axis] = SDL_min(bounds[axis], p[axis]);
            bounds[axis + 3] = SDL_max(bounds[axis + 3], p[axis]);
        }
    }
}

static void empty_bounds(float bounds[6])
{
    for (int axis = 0; axis < 3; axis++)
    {
        bounds[axis] = 1e30f;
        bounds[axis + 3] = -1e30f;
    }
}

int lighting_probe_volume_bounds(int type, float out_bounds[6])
{
    empty_bounds(out_bounds);

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];
        bool automatic = object->probe_volume == SCENE_PROBE_VOLUME_SCENE || object->probe_volume == SCENE_PROBE_VOLUME_WORLD;
        float box[6];

        // Such a volume's own object is only an icon, wherever it is.
        if (object->hidden || object->is_2d || (type != SCENE_PROBE_VOLUME_WORLD && !scene_lighting_bakeable(object)))
        {
            continue;
        }

        if (editor_object_bounds(object, box) || !automatic)
        {
            add_box(out_bounds, world_matrix(object), box);
        }
    }

    return out_bounds[0] <= out_bounds[3];
}

void lighting_fit_probe_volume(SceneObject* object, bool to_selection)
{
    float bounds[6];
    empty_bounds(bounds);

    if (!to_selection)
    {
        lighting_probe_volume_bounds(SCENE_PROBE_VOLUME_SCENE, bounds);
    }

    for (int i = 0; i < editor_scene.count && to_selection; i++)
    {
        const SceneObject* other = &editor_scene.objects[i];
        float box[6];

        if (other != object && other->selected)
        {
            editor_object_bounds(other, box);
            add_box(bounds, world_matrix(other), box);
        }
    }

    if (bounds[0] > bounds[3])
    {
        return;
    }

    // A min spacing around them : surfaces are lit by the probes on both sides.
    float margin = editor_project.bake.probe_spacing;

    for (int axis = 0; axis < 3; axis++)
    {
        object->position[axis] = (bounds[axis] + bounds[axis + 3]) * 0.5f;
        object->rotation[axis] = 0.0f;
        object->scale[axis] = 1.0f;
        object->probe_volume_size[axis] = SDL_max(0.1f, bounds[axis + 3] - bounds[axis] + margin * 2.0f);
    }
}

// The scene's probe volumes, into `out` (one per object at most). None : the baker covers the whole scene.
static int gather_volumes(BakeVolume* out)
{
    int count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (object->probe_volume == SCENE_PROBE_VOLUME_NONE || object->hidden)
        {
            continue;
        }

        BakeVolume* volume = &out[count++];
        SDL_zerop(volume);
        volume->min_level = object->probe_volume_override ? object->probe_volume_levels[0] : 0;
        volume->max_level = object->probe_volume_override ? object->probe_volume_levels[1] : BAKE_MAX_PROBE_LEVELS - 1; // the baker's to clamp

        if (object->probe_volume == SCENE_PROBE_VOLUME_LOCAL)
        {
            Mat4 matrix = world_matrix(object);
            volume->type = BAKE_VOLUME_LOCAL;

            for (int axis = 0; axis < 3; axis++)
            {
                volume->center[axis] = matrix.m[axis * 4 + 3];

                for (int c = 0; c < 3; c++)
                {
                    volume->half_axes[axis][c] = matrix.m[c * 4 + axis] * object->probe_volume_size[axis] * 0.5f;
                }
            }

            continue;
        }

        float bounds[6];
        volume->type = object->probe_volume == SCENE_PROBE_VOLUME_WORLD ? BAKE_VOLUME_WORLD : BAKE_VOLUME_SCENE;

        if (!lighting_probe_volume_bounds(object->probe_volume, bounds))
        {
            count--;
            continue;
        }

        for (int axis = 0; axis < 3; axis++)
        {
            volume->center[axis] = (bounds[axis] + bounds[axis + 3]) * 0.5f;
            volume->half_axes[axis][axis] = (bounds[axis + 3] - bounds[axis]) * 0.5f;
        }
    }

    return count;
}

// What's drawn of an object that would have several : see scene_render.
static bool is_terrain(const SceneObject* object)
{
    return object->terrain[0] && !object->mesh && !object->model[0];
}

// How many meshes an object is for the baker, at most.
static int count_bake_meshes(const SceneObject* object)
{
    const Terrain* terrain = is_terrain(object) && scene_lighting_bakeable(object) ? asset_get_terrain(object->terrain) : NULL;
    return terrain ? terrain_chunk_count(terrain) : 1;
}

static int add_terrain(const SceneObject* object, const Mat4* matrix, BakeMesh* out_meshes)
{
    const Terrain* terrain = asset_get_terrain(object->terrain);
    float colors[TERRAIN_LAYERS][3];

    if (!terrain)
    {
        return 0;
    }

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        float average[3] = { 1.0f, 1.0f, 1.0f };

        if (terrain->layers[l].material[0])
        {
            asset_material_color(terrain->layers[l].material, average);
        }

        for (int c = 0; c < 3; c++)
        {
            colors[l][c] = terrain->layers[l].color[c] * average[c];
        }
    }

    return terrain_bake_add(job_terrains, terrain, object->name, matrix, colors, out_meshes);
}

// What every object with a model is baked from : its material, if it has one of its own.
static const MaterialAsset* use_material(const char* path, BakeMesh* mesh)
{
    const MaterialAsset* material = path[0] ? asset_get_material(path) : NULL;
    mesh->occludes = 1;
    mesh->albedo[0] = mesh->albedo[1] = mesh->albedo[2] = 1.0f;

    if (material)
    {
        asset_material_color(path, mesh->albedo);
        SDL_memcpy(mesh->emissive, material->emissive, sizeof(mesh->emissive));
        mesh->occludes = material->alpha_cutoff <= 0.0f;
    }

    return material;
}

// A model, with a part per submesh : a lightmap page each. Alpha-tested ones (foliage) don't block light : the bake can't see
// their holes, so their shadows stay live. Returns the parts, to SDL_free().
static BakePart* use_model(const LoadedModel* model, const MaterialAsset* material, BakeMesh* mesh)
{
    mesh->vertices = model->data.vertices;
    mesh->vertex_count = model->data.vertex_count;
    mesh->indices = model->data.indices;
    mesh->index_count = model->data.index_count;
    mesh->vertex_charts = model->data.vertex_charts;

    BakePart* parts = (BakePart*)SDL_calloc((size_t)SDL_max(1, model->data.submesh_count), sizeof(BakePart));

    for (int s = 0; s < model->data.submesh_count; s++)
    {
        const ModelSubmesh* submesh = &model->data.submeshes[s];
        parts[s].first_index = submesh->first_index;
        parts[s].index_count = submesh->index_count;
        parts[s].lightmapped = 1;
        parts[s].occludes = (material ? material->alpha_cutoff : model->materials[submesh->material].alpha_cutoff) <= 0.0f;
    }

    mesh->parts = parts;
    mesh->part_count = model->data.submesh_count;
    return parts;
}

// A terrain's plants of a type, chunk after chunk : in the order scene_vegetation.c has them. Returns whether there are any ;
// the crowd's parts, places and groups are to SDL_free().
static bool gather_plants(const SceneObject* object, const Terrain* terrain, int type, const Mat4* matrix, BakeCrowd* out)
{
    const TerrainPlantType* kind = &terrain->plant_types[type];
    int count = kind->model[0] ? terrain_count_plants(terrain, type) : 0;
    const LoadedModel* model = count > 0 ? asset_get_model(kind->model) : NULL;

    if (!model)
    {
        return false;
    }

    SDL_zerop(out);
    out->mesh.key = bake_key(kind->model);
    BakePart* parts = use_model(model, use_material(kind->material, &out->mesh), &out->mesh);

    for (int p = 0; p < out->mesh.part_count; p++)
    {
        parts[p].see_through = parts[p].occludes ? 0.0f : LEAVES_SEE_THROUGH;
        parts[p].occludes = parts[p].occludes && kind->casts_shadows;
    }

    float (*places)[12] = (float (*)[12])SDL_malloc(sizeof(float) * 12 * (size_t)count);
    BakeCrowdGroup* groups = (BakeCrowdGroup*)SDL_calloc((size_t)terrain_chunk_count(terrain), sizeof(BakeCrowdGroup));

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        const TerrainChunk* chunk = &terrain->data[c];
        BakeCrowdGroup* group = &groups[out->group_count];
        group->first = out->count;

        for (int i = 0; i < chunk->plant_count; i++)
        {
            if (chunk->plants[i].type == type)
            {
                Mat4 m = mat4_multiply(*matrix, terrain_plant_matrix(terrain, &chunk->plants[i]));
                SDL_memcpy(places[out->count++], m.m, sizeof(places[0]));
            }
        }

        group->count = out->count - group->first;

        if (group->count > 0)
        {
            group->key = terrain_plants_bake_key(object->name, c, type, terrain_hash_plants(terrain, c, type));
            out->group_count++;
        }
    }

    out->places = places;
    out->groups = groups;
    out->lightmapped = !kind->no_lightmaps;
    return true;
}

// The vegetation of all the terrains. free_crowds() them.
static BakeCrowd* gather_crowds(int* out_count)
{
    BakeCrowd* crowds = NULL;
    *out_count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];
        const Terrain* terrain = is_terrain(object) && scene_lighting_bakeable(object) ? asset_get_terrain(object->terrain) : NULL;
        Mat4 matrix = world_matrix(object);

        for (int t = 0; terrain && t < TERRAIN_MAX_PLANT_TYPES; t++)
        {
            BakeCrowd crowd;

            if (gather_plants(object, terrain, t, &matrix, &crowd))
            {
                crowds = (BakeCrowd*)SDL_realloc(crowds, sizeof(BakeCrowd) * (size_t)(*out_count + 1));
                crowds[(*out_count)++] = crowd;
            }
        }
    }

    return crowds;
}

static void free_crowds(BakeCrowd* crowds, int count)
{
    for (int i = 0; i < count; i++)
    {
        SDL_free((void*)crowds[i].mesh.parts);
        SDL_free((void*)crowds[i].places);
        SDL_free((void*)crowds[i].groups);
    }

    SDL_free(crowds);
}

static void start_bake(void)
{
    if (job || editor_scene.count == 0)
    {
        return;
    }

    // Editable meshes hold their materials' colors since they were built : again, in case those changed.
    wait_renderer_idle();
    edit_mesh_gpu_clear();

    const ProjectSettings* settings = &editor_project.settings;
    int capacity = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        capacity += count_bake_meshes(&editor_scene.objects[i]);
    }

    BakeMesh* meshes = (BakeMesh*)SDL_calloc((size_t)capacity, sizeof(BakeMesh));
    job_terrains = terrain_bake_create();
    uint32_t** filtered = (uint32_t**)SDL_calloc((size_t)capacity, sizeof(uint32_t*));
    BakeLight* lights = (BakeLight*)SDL_calloc((size_t)editor_scene.count + 1, sizeof(BakeLight));
    BakePart** parts = (BakePart**)SDL_calloc((size_t)capacity, sizeof(BakePart*));
    int mesh_count = 0;
    int light_count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];
        Mat4 matrix = world_matrix(object);

        if (object->light_type != SCENE_LIGHT_NONE && !object->hidden && object->light_mode != SCENE_LIGHT_REALTIME)
        {
            BakeLight* light = &lights[light_count++];
            light->type = object->light_type == SCENE_LIGHT_SPOT ? BAKE_LIGHT_SPOT : BAKE_LIGHT_POINT;
            light->position[0] = matrix.m[3];
            light->position[1] = matrix.m[7];
            light->position[2] = matrix.m[11];
            Vec3 down = vec3_normalize(vec3(-matrix.m[1], -matrix.m[5], -matrix.m[9]));
            light->direction[0] = down.x;
            light->direction[1] = down.y;
            light->direction[2] = down.z;

            for (int c = 0; c < 3; c++)
            {
                light->color[c] = object->light_color[c] * object->light_intensity;
            }

            light->range = object->light_range;
            light->spot_angle = object->light_spot_angle;
            light->spot_softness = object->light_spot_softness;
            light->baked = object->light_mode == SCENE_LIGHT_BAKED;
        }

        if (!scene_lighting_bakeable(object))
        {
            continue;
        }

        if (is_terrain(object))
        {
            mesh_count += add_terrain(object, &matrix, &meshes[mesh_count]);
            continue;
        }

        BakeMesh* mesh = &meshes[mesh_count];
        SDL_memcpy(mesh->model, matrix.m, sizeof(mesh->model));
        mesh->key = bake_key(object->name);
        const MaterialAsset* material = use_material(object->override_material ? object->material : "", mesh);

        if (object->override_material && !object->material[0])
        {
            SDL_memcpy(mesh->albedo, object->base_color, sizeof(mesh->albedo));
            SDL_memcpy(mesh->emissive, object->emissive, sizeof(mesh->emissive));
        }

        if (object->mesh)
        {
            const EditMeshGpu* gpu = edit_mesh_gpu_get(object->mesh);

            if (!gpu || !gpu->geometry.vertices)
            {
                continue;
            }

            // Tool materials (nodraw, clip) are invisible in the game : they neither block nor bounce light.
            const EditMeshGeometry* geometry = &gpu->geometry;
            uint32_t* indices = (uint32_t*)SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, geometry->index_count));
            int index_count = 0;

            for (int p = 0; p < geometry->part_count; p++)
            {
                const LevelMeshPart* part = &geometry->parts[p];

                if (!part->tool)
                {
                    SDL_memcpy(indices + index_count, geometry->indices + part->first_index, sizeof(uint32_t) * (size_t)part->index_count);
                    index_count += part->index_count;
                }
            }

            filtered[mesh_count] = indices;
            mesh->vertices = geometry->vertices;
            mesh->vertex_count = geometry->vertex_count;
            mesh->indices = indices;
            mesh->index_count = index_count;
            mesh->vertex_charts = geometry->vertex_faces;
        }
        else
        {
            const LoadedModel* model = asset_get_model(object->model);

            if (!model)
            {
                continue;
            }

            parts[mesh_count] = use_model(model, material, mesh);
        }

        mesh_count++;
    }

    // The sun : mixed, its direct light stays realtime, its bounces are baked.
    float sun_direction[3];
    float sun_color[3];
    scene_render_sun(sun_direction, sun_color);

    BakeLight* sun = &lights[light_count++];
    sun->type = BAKE_LIGHT_DIRECTIONAL;

    for (int c = 0; c < 3; c++)
    {
        sun->direction[c] = -sun_direction[c];
        sun->color[c] = sun_color[c];
    }

    sun->static_shadows = editor_project.bake.sun_shadows;
    sun->angular_radius = SDL_atanf(0.00465f * SDL_max(settings->look.sun_softness, 0.0f)); // render3d's sun, as softened

    BakeSettings bake = editor_project.bake;
    const Environment* environment = scene_render_environment();

    if (environment)
    {
        SDL_memcpy(bake.sky_sh, environment->sh, sizeof(bake.sky_sh));
    }

    bake.sky_intensity = settings->look.sky_intensity;

    BakeVolume* volumes = (BakeVolume*)SDL_malloc(sizeof(BakeVolume) * (size_t)editor_scene.count);
    int volume_count = gather_volumes(volumes);
    int crowd_count;
    BakeCrowd* crowds = gather_crowds(&crowd_count);
    job = bake_start(meshes, mesh_count, crowds, crowd_count, lights, light_count, volumes, volume_count, &bake);
    free_crowds(crowds, crowd_count);
    SDL_free(volumes);
    SDL_snprintf(job_scene, sizeof(job_scene), "%s", editor_scene_path);

    for (int i = 0; i < mesh_count; i++)
    {
        SDL_free(filtered[i]);
        SDL_free(parts[i]);
    }

    SDL_free(parts);
    terrain_bake_started(job_terrains);
    SDL_free(filtered);
    SDL_free(meshes);
    SDL_free(lights);

    editor_set_status("Baking '%s'...", editor_scene_path);
}

static void finish_bake(void)
{
    BakeResult* result = bake_finish(job);
    terrain_bake_finish(job_terrains, result);
    job_terrains = NULL;
    job = NULL;

    if (!result)
    {
        editor_set_status("Baking cancelled.");
        return;
    }

    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    bake_path(job_scene, path, sizeof(path));
    bake_save(result, path);

    if (SDL_strcmp(job_scene, editor_scene_path) == 0)
    {
        use(result, job_scene);
        editor_set_status("Baked '%s' : %d lightmap page%s.", job_scene, bake_page_count(result), bake_page_count(result) == 1 ? "" : "s");
        start_capture(); // the reflection probes, now that the rest of the lighting is there to be seen
        hlod_scene_changed();
        impostors_lighting_baked();
    }
    else
    {
        bake_free(result); // the scene changed meanwhile : saved for when it's opened again
        editor_set_status("Baked '%s'.", job_scene);
    }
}

// --- Reflection probe captures -------------------------------------------------------------------

static const float face_directions[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
static const float face_ups[6][3] = { { 0, 1, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 0, 0, 1 }, { 0, 1, 0 }, { 0, 1, 0 } };

static Vec3 probe_position(const SceneObject* object)
{
    Mat4 matrix = world_matrix(object);
    return vec3(matrix.m[3], matrix.m[7], matrix.m[11]);
}

static Mat4 face_view_projection(Vec3 eye, int face, Mat4* out_view, Mat4* out_projection)
{
    Vec3 direction = vec3(face_directions[face][0], face_directions[face][1], face_directions[face][2]);
    Vec3 up = vec3(face_ups[face][0], face_ups[face][1], face_ups[face][2]);
    *out_view = mat4_look_at(eye, vec3_add(eye, direction), up);
    *out_projection = mat4_perspective(SDL_PI_F * 0.5f, 1.0f, 0.05f, 2000.0f);
    return mat4_multiply(*out_projection, *out_view);
}

static void start_capture(void)
{
    capture_count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        if (editor_scene.objects[i].reflection_probe && !editor_scene.objects[i].hidden)
        {
            capture_objects[capture_count++] = i;
        }
    }

    if (capture_count == 0)
    {
        return;
    }

    capturing = 1;
    capture_index = 0;
    capture_face = 0;
    face_rendered = 0;
    capture_size = SDL_clamp(editor_scene.objects[capture_objects[0]].probe_resolution, 32, 1024);
    editor_set_status("Capturing %d reflection probe%s...", capture_count, capture_count == 1 ? "" : "s");
}

int lighting_capture_render(void)
{
    if (!capturing)
    {
        return 0;
    }

    const SceneObject* object = &editor_scene.objects[capture_objects[capture_index]];
    Render3DCamera camera;
    SDL_zero(camera);
    camera.eye = probe_position(object);
    face_view_projection(camera.eye, capture_face, &camera.view, &camera.projection);
    camera.near_plane = 0.05f;
    camera.far_plane = 2000.0f;

    render_debug_apply(true);
    face_rendered = scene_render_capture(&camera, capture_size);

    if (!face_rendered)
    {
        stop_capture(); // nothing to render with
    }

    return 1;
}

// The six faces into an equirectangular panorama (as panorama_uv() reads it).
static void store_capture(const SceneObject* object, BakeReflectionProbe* out_probe)
{
    int width = SDL_min(capture_size * 4, 1024);
    int height = width / 2;
    Vec3 eye = probe_position(object);
    Mat4 face_matrices[6];

    for (int face = 0; face < 6; face++)
    {
        Mat4 view, projection;
        face_matrices[face] = face_view_projection(eye, face, &view, &projection);
    }

    uint16_t* pixels = (uint16_t*)SDL_malloc(sizeof(uint16_t) * 4 * (size_t)width * (size_t)height);

    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            float theta = ((float)y + 0.5f) / (float)height * SDL_PI_F;
            float phi = (((float)x + 0.5f) / (float)width - 0.5f) * 2.0f * SDL_PI_F;
            Vec3 d = vec3(SDL_sinf(theta) * SDL_sinf(phi), SDL_cosf(theta), -SDL_sinf(theta) * SDL_cosf(phi));
            float color[3] = { 0.0f, 0.0f, 0.0f };

            // The face whose frustum it's in : projected, then sampled bilinearly.
            for (int face = 0; face < 6; face++)
            {
                float clip[4];
                mat4_transform(face_matrices[face], eye.x + d.x, eye.y + d.y, eye.z + d.z, 1.0f, clip);

                if (clip[3] <= 0.0f || SDL_fabsf(clip[0]) > clip[3] || SDL_fabsf(clip[1]) > clip[3])
                {
                    continue;
                }

                float fx = (clip[0] / clip[3] * 0.5f + 0.5f) * (float)capture_size - 0.5f;
                float fy = (0.5f - clip[1] / clip[3] * 0.5f) * (float)capture_size - 0.5f;
                int x0 = SDL_clamp((int)SDL_floorf(fx), 0, capture_size - 1);
                int y0 = SDL_clamp((int)SDL_floorf(fy), 0, capture_size - 1);
                int x1 = SDL_min(x0 + 1, capture_size - 1);
                int y1 = SDL_min(y0 + 1, capture_size - 1);
                float tx = SDL_clamp(fx - (float)x0, 0.0f, 1.0f);
                float ty = SDL_clamp(fy - (float)y0, 0.0f, 1.0f);
                const float* image = capture_faces[face];

                for (int c = 0; c < 3; c++)
                {
                    float a = image[(y0 * capture_size + x0) * 3 + c] * (1.0f - tx) + image[(y0 * capture_size + x1) * 3 + c] * tx;
                    float b = image[(y1 * capture_size + x0) * 3 + c] * (1.0f - tx) + image[(y1 * capture_size + x1) * 3 + c] * tx;
                    color[c] = a * (1.0f - ty) + b * ty;
                }

                break;
            }

            uint16_t* out = &pixels[((size_t)y * (size_t)width + (size_t)x) * 4];
            out[0] = float_to_half(color[0]);
            out[1] = float_to_half(color[1]);
            out[2] = float_to_half(color[2]);
            out[3] = float_to_half(1.0f);
        }
    }

    BakeReflectionProbe probe;
    SDL_zero(probe);
    probe.key = bake_key(object->name);

    for (int c = 0; c < 3; c++)
    {
        probe.position[c] = (&eye.x)[c];
        probe.box_min[c] = (&eye.x)[c] - object->probe_box[c] * 0.5f;
        probe.box_max[c] = (&eye.x)[c] + object->probe_box[c] * 0.5f;
    }

    probe.blend = object->probe_blend;
    probe.width = width;
    probe.height = height;
    probe.pixels = pixels;
    *out_probe = probe;
}

// After a frame that rendered a face : read back, and on to the next.
static void continue_capture(void)
{
    if (!face_rendered)
    {
        return;
    }

    face_rendered = 0;

    Texture* image = render3d_hdr_image();
    int w = 0, h = 0;

    if (image)
    {
        texture_get_size(image, &w, &h);
    }

    size_t texels = (size_t)capture_size * (size_t)capture_size;
    uint16_t* halves = (uint16_t*)SDL_malloc(sizeof(uint16_t) * 4 * texels);

    if (!image || w != capture_size || h != capture_size || !gpu_read_texture(image, halves, sizeof(uint16_t) * 4 * texels))
    {
        SDL_free(halves);
        stop_capture();
        editor_set_status("Could not read a reflection probe's capture back.");
        return;
    }

    capture_faces[capture_face] = (float*)SDL_realloc(capture_faces[capture_face], sizeof(float) * 3 * texels);

    for (size_t t = 0; t < texels; t++)
    {
        for (int c = 0; c < 3; c++)
        {
            capture_faces[capture_face][t * 3 + c] = half_to_float(halves[t * 4 + c]);
        }
    }

    SDL_free(halves);

    if (++capture_face < 6)
    {
        return;
    }

    store_capture(&editor_scene.objects[capture_objects[capture_index]], &captured[capture_index]);
    capture_face = 0;

    if (++capture_index < capture_count)
    {
        capture_size = SDL_clamp(editor_scene.objects[capture_objects[capture_index]].probe_resolution, 32, 1024);
        return;
    }

    // Every probe captured : saved with the rest of the scene's bake, and in use.
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    bake_path(editor_scene_path, path, sizeof(path));
    BakeResult* result = SDL_GetPathInfo(path, NULL) ? bake_load(path) : NULL;
    result = result ? result : bake_empty();

    for (int i = 0; i < capture_count; i++)
    {
        bake_set_reflection_probe(result, &captured[i]);
    }

    stop_capture();
    bake_save(result, path);
    use(result, editor_scene_path);
    editor_set_status("Captured %d reflection probe%s.", capture_count, capture_count == 1 ? "" : "s");
}

void lighting_advance_bake(void)
{
    if (job)
    {
        bake_update(job);
    }
}

void lighting_update(void)
{
    if (capturing)
    {
        continue_capture();
        return;
    }

    if (!job)
    {
        return;
    }

    if (bake_done(job))
    {
        finish_bake();
        return;
    }

    const char* stage = "";
    float progress = bake_progress(job, &stage);

    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 80.0f), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f));

    if (ImGui::Begin("Baking", NULL, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking))
    {
        static const char* const devices[] = { "", "GPU, ray tracing", "GPU, emulated ray tracing", "CPU" };
        ImGui::Text("%s : %s", job_scene, stage);
        ImGui::TextDisabled("%s", devices[bake_device(job)]);
        char label[32];
        SDL_snprintf(label, sizeof(label), "%d %%", (int)(progress * 100.0f));
        ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f), label);

        if (ImGui::Button("Cancel", ImVec2(-1.0f, 0.0f)))
        {
            bake_cancel(job);
        }
    }

    ImGui::End();
}

void lighting_draw_menu(void)
{
    const SceneLighting* lighting = scene_lighting();
    const BakeResult* baked = lighting ? lighting->bake : NULL;
    ProjectSettings* settings = &editor_project.settings;

    if (ImGui::MenuItem("Bake lighting", NULL, false, !job && !capturing && !editor_is_playing()))
    {
        start_bake();
    }

    ImGui::SetItemTooltip("Lightmaps for the editable meshes, the probe volume, occlusion culling, then the reflection probes");

    // What the next bake gives the lightmaps, next to what starts it : the menu stays open.
    ImGui::BeginDisabled(!editor_project.bake.lightmaps);

    if (editor_draw_bake_effects(&editor_project.bake))
    {
        editor_save_project();
    }

    ImGui::EndDisabled();
    ImGui::Separator();

    if (ImGui::MenuItem("Capture reflection probes", NULL, false, !job && !capturing && !editor_is_playing()))
    {
        start_capture();
    }

    if (ImGui::MenuItem("Clear baked lighting", NULL, false, !job && baked != NULL))
    {
        char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        bake_path(editor_scene_path, path, sizeof(path));
        unload();
        SDL_RemovePath(path);
        editor_set_status("Baked lighting cleared.");
    }

    ImGui::Separator();

    bool use_baked = settings->use_baked_lighting != 0;

    if (ImGui::MenuItem("Use baked lighting", NULL, &use_baked))
    {
        settings->use_baked_lighting = use_baked;
        editor_save_project();
    }

    bool culling = settings->occlusion_culling != 0;

    if (ImGui::MenuItem("Occlusion culling", NULL, &culling))
    {
        settings->occlusion_culling = culling;
        editor_save_project();
    }

    if (ImGui::MenuItem("Show probes", NULL, render_debug_probes_shown(), baked != NULL))
    {
        render_debug_show_probes(!render_debug_probes_shown());
    }

    ImGui::SetItemTooltip("The baked probes, in the color of their light ; in red, those buried in geometry.\nMore in Window > Rendering Debug");

    ImGui::Separator();
    ImGui::TextDisabled(baked ? "Baked : %d lightmap page(s)" : "Not baked", baked ? bake_page_count(baked) : 0);
}

const BakeResult* lighting_baked(void)
{
    return scene_lighting_active() ? scene_lighting()->bake : NULL;
}

unsigned lighting_bake_number(void)
{
    return bake_number;
}

GpuBuffer* lighting_probe_points(int* out_probe_count, int* out_brick_count)
{
    *out_probe_count = 0;
    *out_brick_count = 0;

    if (!scene_lighting_active() || !scene_lighting()->probes)
    {
        return NULL;
    }

    const BakeResult* baked = scene_lighting()->bake;

    if (!probe_points && bake_probe_layout(baked, NULL, &probe_point_count, NULL, &brick_count) && probe_point_count > 0)
    {
        size_t probes_size = sizeof(BakeProbePoint) * (size_t)probe_point_count;
        size_t size = probes_size + sizeof(BakeProbeBrick) * (size_t)brick_count;
        uint8_t* points = (uint8_t*)SDL_malloc(size);
        bake_probe_layout(baked, (BakeProbePoint*)points, &probe_point_count, (BakeProbeBrick*)(points + probes_size), &brick_count);
        probe_points = gpu_create_buffer(points, size);
        SDL_free(points);
    }

    *out_probe_count = probe_points ? probe_point_count : 0;
    *out_brick_count = probe_points ? brick_count : 0;
    return probe_points;
}

int lighting_is_baking(void)
{
    return job != NULL || capturing;
}

void lighting_shutdown(void)
{
    if (job)
    {
        bake_cancel(job);
        bake_free(bake_finish(job));
        terrain_bake_finish(job_terrains, NULL);
        job_terrains = NULL;
        job = NULL;
    }

    stop_capture();
    unload();

    for (int face = 0; face < 6; face++)
    {
        SDL_free(capture_faces[face]);
        capture_faces[face] = NULL;
    }
}
