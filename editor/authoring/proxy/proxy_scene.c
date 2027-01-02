#include "proxy/proxy_scene.h"

#include <SDL3/SDL.h>

#include "assets/asset_database.h"
#include "assets/builtin_materials.h"
#include "bake/bake.h"
#include "hlod/hlod_data.h"
#include "jobs/jobs.h"
#include "meshedit/edit_mesh.h"
#include "meshedit/edit_mesh_geometry.h"
#include "model/model.h"
#include "model/model_material.h"
#include "proxy/proxy_terrain.h"
#include "scene/scene_lighting.h"
#include "terrain/terrain_mesh.h"

#define PATH_SIZE (PROJECT_PATH_SIZE + ASSET_PATH_SIZE)

typedef struct
{
    char path[PATH_SIZE];    // absolute, or a built-in material's
    const void* data;        // embedded in a model : its image file's contents
    size_t data_size;
    int srgb;
    int needed;
    int loaded;              // tried, at least
    PbrTextureInfo info;
    ProxyTexture* texture;
} SceneTexture;

typedef struct
{
    char path[PATH_SIZE];
    int loaded;
    ModelData data;
    int* textures;           // per texture of its file : among the scene's, -1 : unused
    uint64_t content;
} SceneModel;

// A material, before its textures are loaded : what they turn out to be changes it.
typedef struct
{
    PbrMaterial base;        // without its textures
    const ModelMaterial* imported; // a model's own ; NULL : `base`
    int model;
    int textures[PROXY_TEXTURE_COUNT]; // among the scene's, -1 : none
    ProxyMaterial material;
} SceneMaterial;

// A copy, as it was when the objects were added : it may be sculpted since.
typedef struct
{
    uint32_t id;             // the original's
    Terrain* terrain;
    SceneMaterial layers[TERRAIN_LAYERS];
    ProxyTerrainLook look;
    TerrainMesh* meshes;     // per chunk, its finest level
} SceneTerrain;

typedef struct
{
    int number;              // its adder's
    uint64_t key;
    char name[64];           // what the baked light knows it by
    int is_lit;              // by lightmaps
    SceneObject* looks;      // if it overrides its material : thousands of bytes, that most objects don't need
    int model;               // -1 : a level mesh, or a terrain
    int terrain;             // -1 : none
    EditMeshGeometry geometry;
    char (*part_materials)[EDIT_MESH_MATERIAL_SIZE]; // the level mesh's
    float basis[9];          // what its matrix does to directions
    double position[3];
} ProxyObject;

typedef struct
{
    ProxyScenePart info;
    int object;              // among ours
    const MeshVertex* vertices;
    const uint32_t* indices;
    int index_count;
    SceneMaterial material;  // not a terrain's
    ProxyLightmap lightmap;
} Part;

typedef struct
{
    char path[SCENE_PATH_SIZE];
    MaterialAsset material;
    int found;
} AssetCopy;

struct ProxyScene
{
    ProxyObject* objects;
    int object_count;
    int object_capacity;
    SceneModel* models;
    int model_count;
    SceneTerrain* terrains;
    int terrain_count;
    AssetCopy* materials;    // the material assets that the objects refer to
    int material_count;
    SceneTexture* textures;
    int texture_count;
    int texture_capacity;
    Part* parts;
    int part_count;
    int part_capacity;
    char bake_path[PATH_SIZE];
    BakeResult* bake;
    uint64_t bake_content;
};

// --- Hashes -----------------------------------------------------------------------------------------------------

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = data;
    size_t i = 0;

    // Eight bytes at a time : models have hundreds of megabytes of them.
    for (; i + 8 <= size; i += 8)
    {
        uint64_t word;
        SDL_memcpy(&word, bytes + i, 8);
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }

    for (; i < size; i++)
    {
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    }

    return hash;
}

static uint64_t hash_text(uint64_t hash, const char* text)
{
    return hash_bytes(hash, text, SDL_strlen(text) + 1);
}

// A file's size, and some of its contents : not its date, which changes from a machine to another.
static uint64_t hash_file(uint64_t hash, const char* path)
{
    SDL_IOStream* file = SDL_IOFromFile(path, "rb");

    if (!file)
    {
        return hash * 31u + 7u;
    }

    enum { SAMPLE_SIZE = 16384, SAMPLE_COUNT = 4 };
    uint8_t* sample = SDL_malloc(SAMPLE_SIZE);
    Sint64 size = SDL_GetIOSize(file);
    hash = hash_bytes(hash, &size, sizeof(size));

    for (int i = 0; i < SAMPLE_COUNT; i++)
    {
        SDL_SeekIO(file, size > SAMPLE_SIZE ? (size - SAMPLE_SIZE) * i / (SAMPLE_COUNT - 1) : 0, SDL_IO_SEEK_SET);
        hash = hash_bytes(hash, sample, SDL_ReadIO(file, sample, SAMPLE_SIZE));

        if (size <= SAMPLE_SIZE)
        {
            break;
        }
    }

    SDL_free(sample);
    SDL_CloseIO(file);
    return hash;
}

// --- What's copied from the editor ------------------------------------------------------------------------------

static void copy_material(ProxyScene* proxies, const char* path)
{
    if (!path[0] || !material_is_asset(path))
    {
        return;
    }

    for (int i = 0; i < proxies->material_count; i++)
    {
        if (SDL_strcmp(proxies->materials[i].path, path) == 0)
        {
            return;
        }
    }

    const MaterialAsset* material = asset_get_material(path);
    proxies->materials = SDL_realloc(proxies->materials, sizeof(AssetCopy) * (size_t)(proxies->material_count + 1));
    AssetCopy* copy = &proxies->materials[proxies->material_count++];
    SDL_zerop(copy);
    SDL_snprintf(copy->path, sizeof(copy->path), "%s", path);

    if (material)
    {
        copy->material = *material;
        copy->found = 1;
    }
}

static const MaterialAsset* find_material(const ProxyScene* proxies, const char* path)
{
    for (int i = 0; i < proxies->material_count; i++)
    {
        if (SDL_strcmp(proxies->materials[i].path, path) == 0)
        {
            return proxies->materials[i].found ? &proxies->materials[i].material : NULL;
        }
    }

    return NULL;
}

static int add_model_path(ProxyScene* proxies, const char* path)
{
    char absolute[PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    for (int i = 0; i < proxies->model_count; i++)
    {
        if (SDL_strcmp(proxies->models[i].path, absolute) == 0)
        {
            return i;
        }
    }

    proxies->models = SDL_realloc(proxies->models, sizeof(SceneModel) * (size_t)(proxies->model_count + 1));
    SDL_zero(proxies->models[proxies->model_count]);
    SDL_strlcpy(proxies->models[proxies->model_count].path, absolute, sizeof(absolute));
    return proxies->model_count++;
}

static void copy_level_mesh(ProxyScene* proxies, ProxyObject* object, const EditMesh* mesh)
{
    edit_mesh_geometry_create(mesh, &object->geometry);
    object->part_materials = SDL_calloc((size_t)SDL_max(1, object->geometry.part_count), EDIT_MESH_MATERIAL_SIZE);

    for (int p = 0; p < object->geometry.part_count; p++)
    {
        SDL_snprintf(object->part_materials[p], EDIT_MESH_MATERIAL_SIZE, "%s", object->geometry.parts[p].material);
        object->geometry.parts[p].material = NULL; // it was the mesh's
        copy_material(proxies, object->part_materials[p]);
    }
}

static int copy_terrain(ProxyScene* proxies, const Terrain* terrain)
{
    for (int i = 0; i < proxies->terrain_count; i++)
    {
        if (proxies->terrains[i].id == terrain->id)
        {
            return i;
        }
    }

    size_t size = 0;
    void* stored = terrain_serialize(terrain, &size);
    Terrain* copy = stored ? terrain_deserialize(stored, size) : NULL;
    SDL_free(stored);

    if (!copy)
    {
        return -1;
    }

    proxies->terrains = SDL_realloc(proxies->terrains, sizeof(SceneTerrain) * (size_t)(proxies->terrain_count + 1));
    SDL_zero(proxies->terrains[proxies->terrain_count]);
    proxies->terrains[proxies->terrain_count].id = terrain->id;
    proxies->terrains[proxies->terrain_count].terrain = copy;

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        copy_material(proxies, copy->layers[l].material);
    }

    return proxies->terrain_count++;
}

ProxyScene* proxy_scene_create(const char* bake_path)
{
    ProxyScene* proxies = SDL_calloc(1, sizeof(ProxyScene));
    SDL_snprintf(proxies->bake_path, sizeof(proxies->bake_path), "%s", bake_path ? bake_path : "");
    return proxies;
}

void proxy_scene_add(ProxyScene* proxies, const SceneObject* source, int number)
{
    const EditMesh* mesh = source->mesh ? edit_mesh_store_get(source->mesh) : NULL;

    const Terrain* terrain = !mesh && !source->model[0] && source->terrain[0] ? asset_get_terrain(source->terrain) : NULL;
    int terrain_index = terrain ? copy_terrain(proxies, terrain) : -1;

    if (source->is_2d || source->state != SCENE_OBJECT_ACTIVE || (!mesh && !source->model[0] && terrain_index < 0))
    {
        return;
    }

    if (proxies->object_count == proxies->object_capacity)
    {
        proxies->object_capacity = SDL_max(256, proxies->object_capacity * 2);
        proxies->objects = SDL_realloc(proxies->objects, sizeof(ProxyObject) * (size_t)proxies->object_capacity);
    }

    ProxyObject* object = &proxies->objects[proxies->object_count++];
    Mat4 matrix = scene_object_matrix(source, world_from_array(source->position)); // its basis only
    SDL_zerop(object);
    object->number = number;
    SDL_snprintf(object->name, sizeof(object->name), "%s", source->name);
    object->is_lit = scene_lighting_bakeable(source);
    object->terrain = terrain_index;
    object->model = mesh || terrain ? -1 : add_model_path(proxies, source->model);

    for (int row = 0; row < 3; row++)
    {
        object->position[row] = source->position[row];
        SDL_memcpy(&object->basis[row * 3], &matrix.m[row * 4], sizeof(float) * 3);
    }

    if (source->override_material && !terrain)
    {
        object->looks = SDL_malloc(sizeof(SceneObject));
        *object->looks = *source;
        copy_material(proxies, source->material);
    }

    if (mesh)
    {
        copy_level_mesh(proxies, object, mesh);
    }

    object->key = hlod_object_key(source, object->geometry.vertex_count, object->geometry.bounds);
}

void proxy_scene_free(ProxyScene* proxies)
{
    if (!proxies)
    {
        return;
    }

    for (int i = 0; i < proxies->object_count; i++)
    {
        if (proxies->objects[i].model < 0 && proxies->objects[i].terrain < 0)
        {
            edit_mesh_geometry_free(&proxies->objects[i].geometry);
            SDL_free(proxies->objects[i].part_materials);
        }

        SDL_free(proxies->objects[i].looks);
    }

    for (int i = 0; i < proxies->texture_count; i++)
    {
        proxy_texture_free(proxies->textures[i].texture);
    }

    for (int i = 0; i < proxies->model_count; i++)
    {
        if (proxies->models[i].loaded)
        {
            model_free(&proxies->models[i].data);
        }

        SDL_free(proxies->models[i].textures);
    }

    for (int i = 0; i < proxies->terrain_count; i++)
    {
        SceneTerrain* terrain = &proxies->terrains[i];

        for (int c = 0; terrain->meshes && c < terrain_chunk_count(terrain->terrain); c++)
        {
            terrain_mesh_free(&terrain->meshes[c]);
        }

        SDL_free(terrain->meshes);
        terrain_destroy(terrain->terrain);
    }

    bake_free(proxies->bake);
    SDL_free(proxies->terrains);
    SDL_free(proxies->objects);
    SDL_free(proxies->models);
    SDL_free(proxies->materials);
    SDL_free(proxies->textures);
    SDL_free(proxies->parts);
    SDL_free(proxies);
}

// --- Models and materials ---------------------------------------------------------------------------------------

typedef struct
{
    ProxyScene* proxies;
    SDL_AtomicInt* cancelled;
    int max_texture_size;
    int* textures;           // to load
} LoadJob;

static int is_cancelled(SDL_AtomicInt* cancelled)
{
    return cancelled && SDL_GetAtomicInt(cancelled);
}

static void load_models(void* context, int begin, int end)
{
    const LoadJob* job = context;

    for (int i = begin; i < end && !is_cancelled(job->cancelled); i++)
    {
        SceneModel* model = &job->proxies->models[i];
        model->loaded = model_load(model->path, &model->data);

        if (model->loaded)
        {
            const ModelData* data = &model->data;
            model->content = hash_bytes(data->vertex_count, data->vertices, sizeof(MeshVertex) * (size_t)data->vertex_count);
            model->content = hash_bytes(model->content, data->indices, sizeof(uint32_t) * (size_t)data->index_count);
        }
    }
}

static int add_texture(ProxyScene* proxies, const char* path, const void* data, size_t data_size, int srgb)
{
    for (int i = 0; i < proxies->texture_count; i++)
    {
        const SceneTexture* texture = &proxies->textures[i];

        if (texture->srgb == srgb && texture->data == data && SDL_strcmp(texture->path, path) == 0)
        {
            return i;
        }
    }

    if (proxies->texture_count == proxies->texture_capacity)
    {
        proxies->texture_capacity = SDL_max(64, proxies->texture_capacity * 2);
        proxies->textures = SDL_realloc(proxies->textures, sizeof(SceneTexture) * (size_t)proxies->texture_capacity);
    }

    SceneTexture* texture = &proxies->textures[proxies->texture_count];
    SDL_zerop(texture);
    SDL_snprintf(texture->path, sizeof(texture->path), "%s", path);
    texture->data = data;
    texture->data_size = data_size;
    texture->srgb = srgb;
    return proxies->texture_count++;
}

// By asset path ; -1 : none.
static int add_asset_texture(ProxyScene* proxies, const char* path, int srgb)
{
    char absolute[PATH_SIZE];

    if (!path[0])
    {
        return -1;
    }

    asset_absolute_path(path, absolute, sizeof(absolute));
    return add_texture(proxies, asset_find_builtin_material(path) ? path : absolute, NULL, 0, srgb);
}

static void add_model_textures(ProxyScene* proxies, SceneModel* model)
{
    const ModelData* data = &model->data;
    model->textures = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, data->texture_count));
    model_texture_slots(data, model->textures);

    for (int t = 0; t < data->texture_count; t++)
    {
        const ModelTexture* texture = &data->textures[t];

        if (model->textures[t] != MODEL_TEXTURE_UNUSED)
        {
            model->textures[t] = add_texture(proxies, texture->data ? "" : texture->path, texture->data, texture->size, model_slot_is_srgb(model->textures[t]));
        }
    }
}

static void no_textures(SceneMaterial* out)
{
    for (int slot = 0; slot < PROXY_TEXTURE_COUNT; slot++)
    {
        out->textures[slot] = -1;
    }
}

// What the renderer gets from assets_surface() (assets/assets.h).
static void surface_material(ProxyScene* proxies, const char* path, SceneMaterial* out)
{
    SDL_zerop(out);
    no_textures(out);
    render3d_default_material(&out->base);
    out->base.ignore_vertex_color = 1;

    if (!material_is_asset(path))
    {
        out->base.roughness = 0.85f;
        out->textures[PROXY_BASE_COLOR] = add_asset_texture(proxies, path, 1);
        return;
    }

    const MaterialAsset* material = find_material(proxies, path);

    if (!material)
    {
        return;
    }

    PbrMaterial* base = &out->base;
    SDL_memcpy(base->base_color, material->base_color, sizeof(base->base_color));
    SDL_memcpy(base->emissive, material->emissive, sizeof(base->emissive));
    SDL_memcpy(base->uv_scale, material->uv_scale, sizeof(base->uv_scale));
    SDL_memcpy(base->uv_offset, material->uv_offset, sizeof(base->uv_offset));
    base->metallic = material->metallic;
    base->roughness = material->roughness;
    base->normal_scale = material->normal_scale;
    base->occlusion_strength = material->occlusion_strength;
    base->alpha_cutoff = material->alpha_cutoff;
    base->normal_y_down = material->normal_y_down;
    out->textures[PROXY_BASE_COLOR] = add_asset_texture(proxies, material->albedo_texture, 1);
    out->textures[PROXY_NORMAL] = add_asset_texture(proxies, material->normal_texture, 0);
    out->textures[PROXY_METALLIC_ROUGHNESS] = add_asset_texture(proxies, material->metallic_roughness_texture, 0);
    out->textures[PROXY_EMISSIVE] = add_asset_texture(proxies, material->emissive_texture, 1);
    out->textures[PROXY_OCCLUSION] = add_asset_texture(proxies, material->occlusion_texture, 0);
}

// An object's own values, in place of its material's.
static void override_values(ProxyScene* proxies, const SceneObject* object, SceneMaterial* out)
{
    SDL_memcpy(out->base.base_color, object->base_color, sizeof(out->base.base_color));
    SDL_memcpy(out->base.emissive, object->emissive, sizeof(out->base.emissive));
    out->base.metallic = object->metallic;
    out->base.roughness = object->roughness;
    out->textures[PROXY_NORMAL] = add_asset_texture(proxies, object->normal_texture, 0);
    out->textures[PROXY_METALLIC_ROUGHNESS] = add_asset_texture(proxies, object->metallic_roughness_texture, 0);
}

// The same choices as what draws the scene (scene/scene_render.c).
static void model_part_material(ProxyScene* proxies, const ProxyObject* object, int index, SceneMaterial* out)
{
    const SceneModel* model = &proxies->models[object->model];
    const SceneObject* source = object->looks;
    SDL_zerop(out);
    no_textures(out);
    out->imported = &model->data.materials[index];
    out->model = object->model;

    if (!source)
    {
        return;
    }

    if (source->material[0])
    {
        if (find_material(proxies, source->material))
        {
            surface_material(proxies, source->material, out);
        }

        return;
    }

    // Over the model's : what isn't overridden stays (its emission, its occlusion), once it's known.
    PbrTextureInfo* infos = SDL_calloc((size_t)SDL_max(1, model->data.texture_count), sizeof(PbrTextureInfo));
    int slots[MODEL_SLOT_COUNT];
    model_material_convert(out->imported, infos, &out->base, slots);
    SDL_free(infos);
    out->textures[PROXY_EMISSIVE] = slots[MODEL_SLOT_EMISSIVE] != MODEL_NO_TEXTURE ? model->textures[slots[MODEL_SLOT_EMISSIVE]] : -1;
    out->textures[PROXY_OCCLUSION] = slots[MODEL_SLOT_OCCLUSION] != MODEL_NO_TEXTURE ? model->textures[slots[MODEL_SLOT_OCCLUSION]] : -1;
    out->imported = NULL;
    override_values(proxies, source, out);
    out->base.uv_scale[0] = source->uv_scale[0];
    out->base.uv_scale[1] = source->uv_scale[1];
    out->base.ignore_vertex_color = 1;
    out->textures[PROXY_BASE_COLOR] = add_asset_texture(proxies, source->albedo_texture, 1);
}

static void level_part_material(ProxyScene* proxies, const ProxyObject* object, const char* path, SceneMaterial* out)
{
    const SceneObject* source = object->looks;
    surface_material(proxies, path, out);

    if (!source)
    {
        return;
    }

    if (source->material[0])
    {
        if (find_material(proxies, source->material))
        {
            surface_material(proxies, source->material, out);
        }

        return;
    }

    override_values(proxies, source, out);

    if (source->albedo_texture[0])
    {
        out->textures[PROXY_BASE_COLOR] = add_asset_texture(proxies, source->albedo_texture, 1);
    }
}

// --- Parts ------------------------------------------------------------------------------------------------------

static uint64_t hash_texture(const ProxyScene* proxies, uint64_t hash, int index)
{
    if (index < 0)
    {
        return hash * 31u + 1u;
    }

    const SceneTexture* texture = &proxies->textures[index];
    return texture->data ? hash_bytes(hash, texture->data, SDL_min(texture->data_size, (size_t)65536)) : hash_file(hash, texture->path);
}

static uint64_t hash_material(const ProxyScene* proxies, uint64_t hash, const SceneMaterial* material, const uint64_t* texture_hashes)
{
    const float* base = material->base.base_color;

    if (material->imported)
    {
        const ModelMaterial* m = material->imported;
        const SceneModel* model = &proxies->models[material->model];
        const int textures[5] = { m->base_color_texture, m->normal_texture, m->metallic_roughness_texture, m->emissive_texture, m->occlusion_texture };
        const float values[] = { m->base_color[0], m->base_color[1], m->base_color[2], m->base_color[3], m->emissive[0], m->emissive[1], m->emissive[2],
            m->metallic, m->roughness, m->normal_scale, m->occlusion_strength, m->alpha_cutoff };
        hash = hash_bytes(hash, values, sizeof(values));

        for (int i = 0; i < 5; i++)
        {
            int index = textures[i] != MODEL_NO_TEXTURE ? model->textures[textures[i]] : -1;
            hash = hash * 31u + (index >= 0 ? texture_hashes[index] : 0u);
        }

        return hash;
    }

    const PbrMaterial* m = &material->base;
    const float values[] = { base[0], base[1], base[2], base[3], m->emissive[0], m->emissive[1], m->emissive[2], m->metallic, m->roughness, m->normal_scale,
        m->occlusion_strength, m->alpha_cutoff, (float)m->ignore_vertex_color, (float)m->normal_y_down, m->uv_scale[0], m->uv_scale[1], m->uv_offset[0], m->uv_offset[1] };
    hash = hash_bytes(hash, values, sizeof(values));

    for (int slot = 0; slot < PROXY_TEXTURE_COUNT; slot++)
    {
        hash = hash * 31u + (material->textures[slot] >= 0 ? texture_hashes[material->textures[slot]] : 0u);
    }

    return hash;
}

static void world_bounds(const ProxyObject* object, const float box[6], double out[6])
{
    for (int row = 0; row < 3; row++)
    {
        double center = object->position[row];
        double half = 0.0;

        for (int axis = 0; axis < 3; axis++)
        {
            double m = object->basis[row * 3 + axis];
            center += m * ((double)box[axis] + box[axis + 3]) * 0.5;
            half += SDL_fabs(m) * ((double)box[axis + 3] - box[axis]) * 0.5;
        }

        out[row] = center - half;
        out[row + 3] = center + half;
    }
}

static void find_lightmap(const ProxyScene* proxies, const ProxyObject* object, uint32_t key, int vertex_count, int part, ProxyLightmap* out)
{
    const float* uvs = NULL;
    const int* pages = NULL;
    int part_count = 0;
    int found = proxies->bake && object->is_lit ? bake_find_object(proxies->bake, key) : -1;

    if (found < 0 || !bake_object_lightmap(proxies->bake, found, vertex_count, &uvs, &pages, &part_count) || part >= part_count || pages[part] < 0)
    {
        return;
    }

    out->uvs = uvs;
    out->pixels = bake_page_pixels(proxies->bake, pages[part]);
    out->width = out->height = bake_page_size(proxies->bake);
}

static Part* add_part(ProxyScene* proxies, int object_index, int part_index, const MeshVertex* vertices, const uint32_t* indices, int index_count)
{
    if (proxies->part_count == proxies->part_capacity)
    {
        proxies->part_capacity = SDL_max(256, proxies->part_capacity * 2);
        proxies->parts = SDL_realloc(proxies->parts, sizeof(Part) * (size_t)proxies->part_capacity);
    }

    Part* part = &proxies->parts[proxies->part_count++];
    SDL_zerop(part);
    part->object = object_index;
    part->info.object = proxies->objects[object_index].number;
    part->info.key = proxies->objects[object_index].key;
    part->info.part = part_index;
    part->info.triangle_count = index_count / 3;
    part->vertices = vertices;
    part->indices = indices;
    part->index_count = index_count;
    return part;
}

static void add_level_parts(ProxyScene* proxies, int index)
{
    const ProxyObject* object = &proxies->objects[index];
    const EditMeshGeometry* geometry = &object->geometry;
    int shown = 0;

    for (int p = 0; p < geometry->part_count; p++)
    {
        const LevelMeshPart* from = &geometry->parts[p];

        if (from->tool)
        {
            continue;
        }

        Part* part = add_part(proxies, index, shown++, geometry->vertices, &geometry->indices[from->first_index], from->index_count);
        float box[6] = { 1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f };
        uint64_t content = 0;

        for (int i = 0; i < part->index_count; i++)
        {
            const MeshVertex* vertex = &geometry->vertices[part->indices[i]];
            content = hash_bytes(content, vertex, sizeof(float) * 8);

            for (int axis = 0; axis < 3; axis++)
            {
                box[axis] = SDL_min(box[axis], (&vertex->x)[axis]);
                box[axis + 3] = SDL_max(box[axis + 3], (&vertex->x)[axis]);
            }
        }

        part->info.content = content;
        world_bounds(object, box, part->info.bounds);
        level_part_material(proxies, object, object->part_materials[p], &part->material);
        find_lightmap(proxies, object, bake_key(object->name), geometry->vertex_count, 0, &part->lightmap);
    }
}

static void add_model_parts(ProxyScene* proxies, int index)
{
    const ProxyObject* object = &proxies->objects[index];
    const SceneModel* model = &proxies->models[object->model];
    const ModelData* data = &model->data;

    for (int s = 0; model->loaded && s < data->submesh_count; s++)
    {
        const ModelSubmesh* submesh = &data->submeshes[s];
        Part* part = add_part(proxies, index, s, data->vertices, &data->indices[submesh->first_index], submesh->index_count);
        part->info.content = model->content;
        world_bounds(object, submesh->bounds, part->info.bounds);
        model_part_material(proxies, object, submesh->material, &part->material);
        find_lightmap(proxies, object, bake_key(object->name), data->vertex_count, s, &part->lightmap);
    }
}

typedef struct
{
    SceneTerrain* terrain;
    SDL_AtomicInt* cancelled;
} ChunkJob;

static void build_chunks(void* context, int begin, int end)
{
    const ChunkJob* job = context;

    for (int i = begin; i < end && !is_cancelled(job->cancelled); i++)
    {
        if (terrain_chunk_has_surface(job->terrain->terrain, i))
        {
            terrain_mesh_build(job->terrain->terrain, i, TERRAIN_MESH_BAKE, &job->terrain->meshes[i]);
        }
    }
}

static void load_terrain(ProxyScene* proxies, SceneTerrain* terrain, SDL_AtomicInt* cancelled)
{
    int count = terrain_chunk_count(terrain->terrain);
    ChunkJob job = { terrain, cancelled };
    terrain->meshes = SDL_calloc((size_t)count, sizeof(TerrainMesh));
    jobs_parallel_for(count, 1, build_chunks, &job);

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const TerrainLayer* layer = &terrain->terrain->layers[l];
        SceneMaterial* material = &terrain->layers[l];
        no_textures(material);

        if (layer->material[0])
        {
            surface_material(proxies, layer->material, material);
        }
        else
        {
            render3d_default_material(&material->base);
            material->base.roughness = layer->roughness;
            material->base.metallic = 0.0f;
        }

        for (int c = 0; c < 3; c++)
        {
            material->base.base_color[c] *= layer->color[c];
        }

        material->base.uv_scale[0] = 1.0f / SDL_max(layer->size, 0.01f);
        terrain->look.variation[l] = SDL_clamp(layer->variation, 0.0f, 1.0f);
    }
}

// Its chunks, which the renderer draws one by one. What's stored in the HLODs is theirs : each comes and goes, and is
// sculpted, on its own.
static void add_terrain_parts(ProxyScene* proxies, int index)
{
    const ProxyObject* object = &proxies->objects[index];
    const SceneTerrain* terrain = &proxies->terrains[object->terrain];

    for (int c = 0; c < terrain_chunk_count(terrain->terrain); c++)
    {
        const TerrainMesh* mesh = &terrain->meshes[c];

        if (mesh->index_count == 0)
        {
            continue;
        }

        Part* part = add_part(proxies, index, c, mesh->vertices, mesh->indices, mesh->index_count);
        part->info.key = hlod_chunk_key(object->key, mesh->hash);
        part->info.content = hash_bytes(0, mesh->vertices, sizeof(MeshVertex) * (size_t)mesh->vertex_count);
        world_bounds(object, mesh->bounds, part->info.bounds);
        find_lightmap(proxies, object, terrain_chunk_bake_key(object->name, c, mesh->hash), mesh->vertex_count, 0, &part->lightmap);
    }
}

typedef struct
{
    const ProxyScene* proxies;
    uint64_t* hashes;
} HashJob;

static void hash_textures(void* context, int begin, int end)
{
    const HashJob* job = context;

    for (int i = begin; i < end; i++)
    {
        job->hashes[i] = hash_texture(job->proxies, 0, i);
    }
}

int proxy_scene_load(ProxyScene* proxies, SDL_AtomicInt* cancelled)
{
    LoadJob job = { proxies, cancelled, 0, NULL };
    jobs_parallel_for(proxies->model_count, 1, load_models, &job);

    if (is_cancelled(cancelled))
    {
        return 0;
    }

    for (int i = 0; i < proxies->model_count; i++)
    {
        if (proxies->models[i].loaded)
        {
            add_model_textures(proxies, &proxies->models[i]);
        }
    }

    for (int i = 0; i < proxies->terrain_count && !is_cancelled(cancelled); i++)
    {
        load_terrain(proxies, &proxies->terrains[i], cancelled);
    }

    if (is_cancelled(cancelled))
    {
        return 0;
    }

    if (proxies->bake_path[0] && SDL_GetPathInfo(proxies->bake_path, NULL))
    {
        proxies->bake = bake_load(proxies->bake_path);
        proxies->bake_content = hash_file(1, proxies->bake_path);
    }

    for (int i = 0; i < proxies->object_count; i++)
    {
        if (proxies->objects[i].terrain >= 0)
        {
            add_terrain_parts(proxies, i);
        }
        else if (proxies->objects[i].model < 0)
        {
            add_level_parts(proxies, i);
        }
        else
        {
            add_model_parts(proxies, i);
        }
    }

    HashJob hash_job;
    hash_job.proxies = proxies;
    hash_job.hashes = SDL_malloc(sizeof(uint64_t) * (size_t)SDL_max(1, proxies->texture_count));
    jobs_parallel_for(proxies->texture_count, 8, hash_textures, &hash_job);

    for (int i = 0; i < proxies->part_count; i++)
    {
        Part* part = &proxies->parts[i];
        const ProxyObject* object = &proxies->objects[part->object];
        uint64_t content = part->info.content;
        content = hash_bytes(content, object->basis, sizeof(object->basis));
        content = hash_bytes(content, object->position, sizeof(object->position));
        content = hash_bytes(content, &part->info.part, sizeof(part->info.part));
        content = hash_bytes(content, &object->key, sizeof(object->key));

        if (object->terrain >= 0)
        {
            const SceneTerrain* terrain = &proxies->terrains[object->terrain];
            content = hash_bytes(content, terrain->look.variation, sizeof(terrain->look.variation));

            for (int l = 0; l < TERRAIN_LAYERS; l++)
            {
                content = hash_material(proxies, content, &terrain->layers[l], hash_job.hashes);
            }
        }
        else
        {
            content = hash_material(proxies, content, &part->material, hash_job.hashes);
        }

        part->info.content = part->lightmap.pixels ? content * 31u + proxies->bake_content : content;
    }

    SDL_free(hash_job.hashes);
    return !is_cancelled(cancelled);
}

int proxy_scene_part_count(const ProxyScene* proxies)
{
    return proxies->part_count;
}

const ProxyScenePart* proxy_scene_part(const ProxyScene* proxies, int index)
{
    return &proxies->parts[index].info;
}

// --- Sources ----------------------------------------------------------------------------------------------------

static void load_textures(void* context, int begin, int end)
{
    const LoadJob* job = context;

    for (int i = begin; i < end && !is_cancelled(job->cancelled); i++)
    {
        SceneTexture* texture = &job->proxies->textures[job->textures[i]];
        uint8_t* builtin = texture->data ? NULL : asset_builtin_pixels(texture->path, ASSET_BUILTIN_TEXTURE_SIZE);
        PbrImage image;

        if (builtin)
        {
            pbr_image_from_pixels(builtin, ASSET_BUILTIN_TEXTURE_SIZE, ASSET_BUILTIN_TEXTURE_SIZE, texture->srgb, &image);
            SDL_free(builtin);
        }
        else if (!(texture->data ? pbr_image_load_memory(texture->data, texture->data_size, texture->srgb, &image) :
            pbr_image_load(texture->path, texture->srgb, &image)))
        {
            texture->loaded = 1;
            continue;
        }

        texture->info = image.info;
        texture->texture = proxy_texture_create(&image, job->max_texture_size);
        texture->loaded = 1;
        pbr_image_free(&image);
    }
}

static void need_textures(ProxyScene* proxies, const SceneMaterial* material)
{
    if (material->imported)
    {
        const ModelMaterial* m = material->imported;
        const int textures[5] = { m->base_color_texture, m->normal_texture, m->metallic_roughness_texture, m->emissive_texture, m->occlusion_texture };

        for (int i = 0; i < 5; i++)
        {
            if (textures[i] != MODEL_NO_TEXTURE)
            {
                proxies->textures[proxies->models[material->model].textures[textures[i]]].needed = 1;
            }
        }

        return;
    }

    for (int slot = 0; slot < PROXY_TEXTURE_COUNT; slot++)
    {
        if (material->textures[slot] >= 0)
        {
            proxies->textures[material->textures[slot]].needed = 1;
        }
    }
}

// The material itself, now that its textures are there.
static void finish_material(ProxyScene* proxies, SceneMaterial* material)
{
    PbrMaterial base = material->base;
    int textures[PROXY_TEXTURE_COUNT];
    SDL_memcpy(textures, material->textures, sizeof(textures));

    if (material->imported)
    {
        static const int proxy_slots[MODEL_SLOT_COUNT] = { PROXY_BASE_COLOR, PROXY_EMISSIVE, PROXY_NORMAL, PROXY_METALLIC_ROUGHNESS, PROXY_OCCLUSION };
        const SceneModel* model = &proxies->models[material->model];
        PbrTextureInfo* infos = SDL_calloc((size_t)SDL_max(1, model->data.texture_count), sizeof(PbrTextureInfo));
        int slots[MODEL_SLOT_COUNT];

        for (int t = 0; t < model->data.texture_count; t++)
        {
            infos[t] = model->textures[t] >= 0 ? proxies->textures[model->textures[t]].info : infos[t];
        }

        model_material_convert(material->imported, infos, &base, slots);
        SDL_free(infos);

        for (int slot = 0; slot < MODEL_SLOT_COUNT; slot++)
        {
            textures[proxy_slots[slot]] = slots[slot] != MODEL_NO_TEXTURE ? model->textures[slots[slot]] : -1;
        }
    }

    ProxyMaterial* out = &material->material;
    proxy_default_material(out);
    SDL_memcpy(out->base_color, base.base_color, sizeof(out->base_color));
    SDL_memcpy(out->emissive, base.emissive, sizeof(out->emissive));
    SDL_memcpy(out->uv_scale, base.uv_scale, sizeof(out->uv_scale));
    SDL_memcpy(out->uv_offset, base.uv_offset, sizeof(out->uv_offset));
    out->metallic = base.metallic;
    out->roughness = base.roughness;
    out->normal_scale = base.normal_scale;
    out->occlusion_strength = base.occlusion_strength;
    out->alpha_cutoff = base.alpha_cutoff;
    out->ignore_vertex_color = base.ignore_vertex_color;
    out->normal_y_down = base.normal_y_down;

    // The same for all that look the same, whatever object or model they're from ; a tile is before the scale and offset.
    uint64_t id = hash_bytes(1, out->base_color, sizeof(out->base_color));
    id = hash_bytes(id, out->emissive, sizeof(out->emissive));
    id = hash_bytes(id, &out->alpha_cutoff, sizeof(out->alpha_cutoff));

    for (int slot = 0; slot < PROXY_TEXTURE_COUNT; slot++)
    {
        const SceneTexture* texture = textures[slot] >= 0 ? &proxies->textures[textures[slot]] : NULL;
        out->textures[slot] = texture ? texture->texture : NULL;
        id = texture ? hash_text(id, texture->path) : id * 31u;
        id = texture && texture->data ? hash_bytes(id, texture->data, SDL_min(texture->data_size, (size_t)4096)) : id;
    }

    out->id = id | 1u;
}

int proxy_scene_prepare(ProxyScene* proxies, const int* parts, int count, int max_texture_size, SDL_AtomicInt* cancelled)
{
    LoadJob job = { proxies, cancelled, max_texture_size, NULL };
    int texture_count = 0;

    for (int i = 0; i < count; i++)
    {
        const Part* part = &proxies->parts[parts[i]];
        int terrain = proxies->objects[part->object].terrain;

        if (terrain < 0)
        {
            need_textures(proxies, &part->material);
        }

        for (int l = 0; terrain >= 0 && l < TERRAIN_LAYERS; l++)
        {
            need_textures(proxies, &proxies->terrains[terrain].layers[l]);
        }
    }

    job.textures = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, proxies->texture_count));

    for (int t = 0; t < proxies->texture_count; t++)
    {
        if (proxies->textures[t].needed && !proxies->textures[t].loaded)
        {
            job.textures[texture_count++] = t;
        }
    }

    jobs_parallel_for(texture_count, 1, load_textures, &job);
    SDL_free(job.textures);

    for (int i = 0; i < count; i++)
    {
        if (proxies->objects[proxies->parts[parts[i]].object].terrain < 0)
        {
            finish_material(proxies, &proxies->parts[parts[i]].material);
        }
    }

    for (int t = 0; t < proxies->terrain_count; t++)
    {
        for (int l = 0; l < TERRAIN_LAYERS; l++)
        {
            finish_material(proxies, &proxies->terrains[t].layers[l]);
            proxies->terrains[t].look.layers[l] = proxies->terrains[t].layers[l].material;
        }
    }

    return !is_cancelled(cancelled);
}

void proxy_scene_source(const ProxyScene* proxies, int index, const double origin[3], ProxySource* out)
{
    const Part* part = &proxies->parts[index];
    const ProxyObject* object = &proxies->objects[part->object];
    SDL_zerop(out);
    out->vertices = part->vertices;
    out->indices = part->indices;
    out->index_count = part->index_count;
    out->material = object->terrain < 0 ? &part->material.material : NULL;
    out->surface = object->terrain < 0 ? NULL : proxy_terrain_surface;
    out->surface_context = object->terrain < 0 ? NULL : &proxies->terrains[object->terrain].look;
    out->lightmap = part->lightmap.pixels ? &part->lightmap : NULL;
    out->transform[15] = 1.0f;

    for (int row = 0; row < 3; row++)
    {
        SDL_memcpy(&out->transform[row * 4], &object->basis[row * 3], sizeof(float) * 3);
        out->transform[row * 4 + 3] = (float)(object->position[row] - origin[row]);
    }
}
