// The project's asset database : a scan of the Assets folder into typed entries, imports (copies),
// and lazy caches of what's loaded from those files (models, textures, thumbnails, environments,
// sounds, materials). Also the engine's built-in assets : the primitives and the level editor's dev materials.

#include "assets/asset_database.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "assets/asset_thumbnails.h"
#include "assets/builtin_materials.h"
#include "assets/image_file.h"
#include "assets/material_file.h"
#include "meshedit/edit_mesh_gpu.h"
#include "model/model_material.h"
#include "physics/collision_cook.h"
#include "platforms/platforms_paths.h"
#include "render/environment_build.h"
#include "render/pbr_texture.h"
#include "scene/scene.h"
#include "terrain/terrain_file.h"
#include "tiled/tiled_map_file.h"
#include "debug.h"

#define MAX_ENTRIES 8192
#define CACHE_BUCKETS 1024 // a power of two
#define BUILTIN_DIRECTORY "resources/3D-test/Primitives/"

typedef enum
{
    CACHE_MODEL,
    CACHE_MATERIAL_TEXTURE,
    CACHE_MATERIAL_TEXTURE_SRGB,
    CACHE_SPRITE,
    CACHE_THUMBNAIL,
    CACHE_ENVIRONMENT,
    CACHE_AUDIO,
    CACHE_TILEMAP,
    CACHE_TERRAIN,
    CACHE_IMPOSTOR,
    CACHE_MATERIAL_ASSET,
    CACHE_PHYSICS_MATERIAL
} CacheKind;

typedef struct
{
    char path[ASSET_PATH_SIZE];
    CacheKind kind;
    int next;       // the next entry of the same bucket ; -1 = none
    void* data;     // NULL : loading failed, don't retry
    int width;
    int height;
} CacheEntry;

static const AssetSource source; // what the engine loads its assets from

static char project_root[PROJECT_PATH_SIZE];
static AssetEntry* entries;
static int entry_count;
static CacheEntry* cache;
static int cache_count;
static int cache_capacity;
static int buckets[CACHE_BUCKETS]; // the first entry of each, + 1
static Environment sky;            // the procedural one
static float sky_sun[3];
static int has_sky;

const char* asset_type_name(AssetType type)
{
    static const char* const names[ASSET_TYPE_COUNT] = { "Folder", "Texture", "Sprite", "3D Model", "Audio", "Skybox", "Scene", "Tilemap", "Terrain", "Impostor", "Material", "Physics Material", "File" };
    return names[type];
}

static const char* extension_of(const char* path)
{
    const char* dot = SDL_strrchr(path, '.');
    return dot ? dot + 1 : "";
}

AssetType asset_type_for_file(const char* path)
{
    const char* e = extension_of(path);

    static const char* const textures[] = { "png", "jpg", "jpeg", "tga", "bmp" };
    static const char* const models[] = { "fbx", "obj", "gltf", "glb" };
    static const char* const audio[] = { "wav", "ogg", "mp3", "flac", "aiff", "aif" };
    static const char* const skyboxes[] = { "exr", "hdr" };

    for (size_t i = 0; i < sizeof(textures) / sizeof(textures[0]); i++)
    {
        if (SDL_strcasecmp(e, textures[i]) == 0)
        {
            return ASSET_TEXTURE;
        }
    }

    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); i++)
    {
        if (SDL_strcasecmp(e, models[i]) == 0)
        {
            return ASSET_MODEL;
        }
    }

    for (size_t i = 0; i < sizeof(audio) / sizeof(audio[0]); i++)
    {
        if (SDL_strcasecmp(e, audio[i]) == 0)
        {
            return ASSET_AUDIO;
        }
    }

    for (size_t i = 0; i < sizeof(skyboxes) / sizeof(skyboxes[0]); i++)
    {
        if (SDL_strcasecmp(e, skyboxes[i]) == 0)
        {
            return ASSET_SKYBOX;
        }
    }

    if (SDL_strcasecmp(e, "scene") == 0)
    {
        return ASSET_SCENE;
    }

    if (SDL_strcasecmp(e, &MATERIAL_EXTENSION[1]) == 0)
    {
        return ASSET_MATERIAL;
    }

    if (SDL_strcasecmp(e, &PHYSICS_MATERIAL_EXTENSION[1]) == 0)
    {
        return ASSET_PHYSICS_MATERIAL;
    }

    if (SDL_strcasecmp(e, &TERRAIN_EXTENSION[1]) == 0)
    {
        return ASSET_TERRAIN;
    }

    if (SDL_strcasecmp(e, &IMPOSTOR_EXTENSION[1]) == 0)
    {
        return ASSET_IMPOSTOR;
    }

    if (SDL_strcasecmp(e, "json") == 0 || SDL_strcasecmp(e, "tmj") == 0)
    {
        return ASSET_TILEMAP;
    }

    return ASSET_OTHER;
}

const char* asset_default_folder(AssetType type)
{
    switch (type)
    {
    case ASSET_TEXTURE: return "Assets/Textures";
    case ASSET_SPRITE: return "Assets/Sprites";
    case ASSET_MODEL: return "Assets/Models";
    case ASSET_AUDIO: return "Assets/Audio";
    case ASSET_SKYBOX: return "Assets/Skyboxes";
    case ASSET_SCENE: return "Assets/Scenes";
    case ASSET_TILEMAP: return "Assets/Tilemaps";
    case ASSET_TERRAIN: return "Assets/Terrains";
    case ASSET_IMPOSTOR: return "Assets/Impostors";
    case ASSET_MATERIAL: return "Assets/Materials";
    case ASSET_PHYSICS_MATERIAL: return "Assets/Materials";
    default: return "Assets";
    }
}

AssetType asset_type_for_path(const char* relative_path)
{
    AssetType type = asset_type_for_file(relative_path);

    if (type == ASSET_TEXTURE)
    {
        if (SDL_strstr(relative_path, "/Sprites/"))
        {
            return ASSET_SPRITE;
        }

        if (SDL_strstr(relative_path, "/Skyboxes/"))
        {
            return ASSET_SKYBOX;
        }
    }

    return type;
}

static SDL_EnumerationResult SDLCALL scan_entry(void* userdata, const char* dirname, const char* fname)
{
    const char* relative_directory = userdata;

    if (fname[0] == '.' || entry_count >= MAX_ENTRIES)
    {
        return SDL_ENUM_CONTINUE;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(absolute, sizeof(absolute), "%s%s", dirname, fname);

    SDL_PathInfo info;

    if (!SDL_GetPathInfo(absolute, &info))
    {
        return SDL_ENUM_CONTINUE;
    }

    AssetEntry* entry = &entries[entry_count++];
    SDL_snprintf(entry->path, sizeof(entry->path), "%s/%s", relative_directory, fname);
    SDL_snprintf(entry->name, sizeof(entry->name), "%s", fname);
    entry->size = info.size;
    entry->type = info.type == SDL_PATHTYPE_DIRECTORY ? ASSET_FOLDER : asset_type_for_path(entry->path);

    if (info.type == SDL_PATHTYPE_DIRECTORY)
    {
        char relative[ASSET_PATH_SIZE];
        SDL_snprintf(relative, sizeof(relative), "%s", entry->path);

        char child[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        SDL_snprintf(child, sizeof(child), "%s/", absolute);
        SDL_EnumerateDirectory(child, scan_entry, relative);
    }

    return SDL_ENUM_CONTINUE;
}

static int compare_entries(const void* a, const void* b)
{
    const AssetEntry* x = a;
    const AssetEntry* y = b;

    if ((x->type == ASSET_FOLDER) != (y->type == ASSET_FOLDER))
    {
        return x->type == ASSET_FOLDER ? -1 : 1;
    }

    return SDL_strcasecmp(x->path, y->path);
}

void asset_database_refresh(void)
{
    entry_count = 0;

    if (!project_root[0])
    {
        return;
    }

    char assets[PROJECT_PATH_SIZE + 16];
    SDL_snprintf(assets, sizeof(assets), "%sAssets/", project_root);

    char relative[] = "Assets";
    SDL_EnumerateDirectory(assets, scan_entry, relative);

    SDL_qsort(entries, (size_t)entry_count, sizeof(AssetEntry), compare_entries);
}

void asset_database_open(const Project* project)
{
    asset_database_close();

    SDL_snprintf(project_root, sizeof(project_root), "%s", project->root);
    entries = SDL_malloc(sizeof(AssetEntry) * MAX_ENTRIES);
    asset_database_refresh();
    assets_set_source(&source);

    DEBUG_LOG("[assets] %d entries in \"%s\"\n", entry_count, project_root);
}

static void release(CacheEntry* entry)
{
    if (!entry->data)
    {
        return;
    }

    switch (entry->kind)
    {
    case CACHE_MODEL:
    {
        LoadedModel* model = entry->data;

        for (int i = 0; i < model->data.texture_count; i++)
        {
            if (model->textures[i])
            {
                destroy_texture(model->textures[i]);
            }
        }

        SDL_free(model->textures);
        SDL_free(model->materials);
        destroy_mesh(model->asset.mesh);
        gpu_destroy_buffer(model->asset.skins_buffer);
        model_free(&model->data);
        SDL_free(model);
        break;
    }

    case CACHE_MATERIAL_TEXTURE:
    case CACHE_MATERIAL_TEXTURE_SRGB:
    case CACHE_SPRITE:
    case CACHE_THUMBNAIL:
        destroy_texture(entry->data);
        break;

    case CACHE_ENVIRONMENT:
        environment_destroy(entry->data);
        SDL_free(entry->data);
        break;

    case CACHE_AUDIO:
        audio_destroy_clip(entry->data);
        break;

    case CACHE_TILEMAP:
        tiled_map_destroy(entry->data);
        break;

    case CACHE_TERRAIN:
        terrain_destroy(entry->data);
        break;

    case CACHE_IMPOSTOR:
        impostor_destroy(entry->data);
        break;

    case CACHE_MATERIAL_ASSET:
    case CACHE_PHYSICS_MATERIAL:
        SDL_free(entry->data);
        break;
    }

    entry->data = NULL;
}

void asset_database_close(void)
{
    for (int i = 0; i < cache_count; i++)
    {
        release(&cache[i]);
    }

    SDL_free(cache);
    cache = NULL;
    cache_count = 0;
    cache_capacity = 0;
    SDL_zero(buckets);

    if (has_sky)
    {
        environment_destroy(&sky);
        has_sky = 0;
    }

    assets_set_source(NULL);

    SDL_free(entries);
    entries = NULL;
    entry_count = 0;
    project_root[0] = '\0';
}

int asset_database_count(void)
{
    return entry_count;
}

const AssetEntry* asset_database_get(int index)
{
    return &entries[index];
}

void asset_absolute_path(const char* path, char* out, int out_size)
{
    if (SDL_strncmp(path, SCENE_BUILTIN_PREFIX, SDL_strlen(SCENE_BUILTIN_PREFIX)) == 0)
    {
        const char* base_path = SDL_GetBasePath();
        const char* name = path + SDL_strlen(SCENE_BUILTIN_PREFIX);
        size_t length = SDL_strlen(name);
        size_t suffix = SDL_strlen(SCENE_BUILTIN_SMOOTH);
        int smooth = length > suffix && SDL_strcmp(name + length - suffix, SCENE_BUILTIN_SMOOTH) == 0;

        SDL_snprintf(out, (size_t)out_size, smooth ? "%s" BUILTIN_DIRECTORY "Smooth/%s.fbx" : "%s" BUILTIN_DIRECTORY "Flat/%s_flat.fbx",
            base_path ? base_path : "", name);
        return;
    }

    SDL_snprintf(out, (size_t)out_size, "%s%s", project_root, path);
}

static const char* file_name_of(const char* path)
{
    const char* name = path;

    for (const char* c = path; *c; c++)
    {
        if (*c == '/' || *c == '\\')
        {
            name = c + 1;
        }
    }

    return name;
}

// The first free one of "folder/crate.png", "folder/crate 2.png", "folder/crate 3.png"... 0 if they don't fit.
static int free_path(const char* folder, const char* stem, int stem_length, const char* extension, char* out, int out_size)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(absolute, sizeof(absolute), "%s%s", project_root, folder);
    SDL_CreateDirectory(absolute);

    for (int number = 1; ; number++)
    {
        int length = number == 1 ? SDL_snprintf(out, (size_t)out_size, "%s/%.*s%s", folder, stem_length, stem, extension) :
            SDL_snprintf(out, (size_t)out_size, "%s/%.*s %d%s", folder, stem_length, stem, number, extension);

        if (length >= out_size)
        {
            return 0;
        }

        SDL_snprintf(absolute, sizeof(absolute), "%s%s", project_root, out);

        if (!SDL_GetPathInfo(absolute, NULL))
        {
            return 1;
        }
    }
}

int asset_new_path(const char* folder, const char* name, const char* extension, char* out_path, int out_size)
{
    char clean[96];
    int length = 0;

    for (const char* c = name; *c && length + 1 < (int)sizeof(clean); c++)
    {
        // Neither a leading dot (hidden : the scan skips it) nor a leading space.
        if ((unsigned char)*c >= 0x20 && !SDL_strchr("/\\:*?\"<>|", *c) && (length > 0 || (*c != '.' && *c != ' ')))
        {
            clean[length++] = *c;
        }
    }

    while (length > 0 && clean[length - 1] == ' ')
    {
        length--;
    }

    return length > 0 && free_path(folder, clean, length, extension, out_path, out_size);
}

int asset_import(const char* source_path, const char* folder, AssetType as_type, char* out_path, int out_size)
{
    AssetType type = as_type != ASSET_OTHER ? as_type : asset_type_for_file(source_path);
    const char* destination_folder = folder ? folder : asset_default_folder(type);
    const char* name = file_name_of(source_path);

    char relative[ASSET_PATH_SIZE];
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    const char* dot = SDL_strrchr(name, '.');
    int stem_length = dot ? (int)(dot - name) : (int)SDL_strlen(name);

    if (!free_path(destination_folder, name, stem_length, dot ? dot : "", relative, sizeof(relative)))
    {
        printf("Could not import '%s': its name is too long.\n", source_path);
        return 0;
    }

    SDL_snprintf(absolute, sizeof(absolute), "%s%s", project_root, relative);

    if (!SDL_CopyFile(source_path, absolute))
    {
        printf("Could not import '%s': %s\n", source_path, SDL_GetError());
        return 0;
    }

    if (out_path)
    {
        SDL_snprintf(out_path, (size_t)out_size, "%s", relative);
    }

    asset_database_refresh();

    DEBUG_LOG("[assets] imported \"%s\" as \"%s\"\n", source_path, relative);

    return 1;
}

int asset_create_folder(const char* parent, const char* name)
{
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(path, sizeof(path), "%s%s/%s", project_root, parent, name);

    int created = SDL_CreateDirectory(path);
    asset_database_refresh();

    return created;
}

int asset_rename(const char* path, const char* new_name)
{
    char source[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    char destination[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(source, sizeof(source), "%s%s", project_root, path);
    SDL_snprintf(destination, sizeof(destination), "%s%.*s%s", project_root, (int)(file_name_of(path) - path), path, new_name);

    if (SDL_GetPathInfo(destination, NULL))
    {
        return 0;
    }

    int renamed = SDL_RenamePath(source, destination);
    asset_database_refresh();

    return renamed;
}

int asset_trash(const char* path)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(absolute, sizeof(absolute), "%s%s", project_root, path);

    int trashed = platform_move_to_trash(absolute);
    asset_database_refresh();

    return trashed;
}

static int bucket_of(const char* path, CacheKind kind)
{
    return (int)((assets_hash(path) + (uint64_t)kind * 31) & (CACHE_BUCKETS - 1));
}

static void link_entry(int index)
{
    int bucket = bucket_of(cache[index].path, cache[index].kind);
    cache[index].next = buckets[bucket] - 1;
    buckets[bucket] = index + 1;
}

void asset_forget(const char* path)
{
    int kept = 0;

    for (int i = 0; i < cache_count; i++)
    {
        if (SDL_strcmp(cache[i].path, path) == 0)
        {
            release(&cache[i]);
        }
        else
        {
            cache[kept++] = cache[i];
        }
    }

    cache_count = kept;
    SDL_zero(buckets);

    for (int i = 0; i < cache_count; i++)
    {
        link_entry(i);
    }
}

static CacheEntry* find_cached(const char* path, CacheKind kind)
{
    for (int i = buckets[bucket_of(path, kind)] - 1; i >= 0; i = cache[i].next)
    {
        if (cache[i].kind == kind && SDL_strcmp(cache[i].path, path) == 0)
        {
            return &cache[i];
        }
    }

    return NULL;
}

static CacheEntry* add_cached(const char* path, CacheKind kind)
{
    if (cache_count == cache_capacity)
    {
        cache_capacity = SDL_max(64, cache_capacity * 2);
        cache = SDL_realloc(cache, sizeof(CacheEntry) * (size_t)cache_capacity);
    }

    CacheEntry* entry = &cache[cache_count++];
    SDL_zerop(entry);
    SDL_snprintf(entry->path, sizeof(entry->path), "%s", path);
    entry->kind = kind;
    link_entry(cache_count - 1);

    return entry;
}

const LoadedModel* asset_get_model(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_MODEL);

    if (cached)
    {
        return cached->data;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    LoadedModel* model = SDL_calloc(1, sizeof(LoadedModel));
    cached = add_cached(path, CACHE_MODEL);
    Uint64 start = SDL_GetTicks();

    if (!model_load(absolute, &model->data))
    {
        SDL_free(model);
        return NULL;
    }

    ModelData* data = &model->data;
    ModelAsset* asset = &model->asset;
    asset->mesh = create_mesh(data->vertices, data->vertex_count, data->indices, data->index_count);

    if (!asset->mesh)
    {
        model_free(data);
        SDL_free(model);
        return NULL;
    }

    if (data->skins)
    {
        asset->skins_buffer = gpu_create_buffer(data->skins, sizeof(VertexSkin) * (size_t)data->vertex_count);
    }

    for (int axis = 0; axis < 3; axis++)
    {
        asset->bounds[axis] = data->bounds_min[axis];
        asset->bounds[axis + 3] = data->bounds_max[axis];
    }

    asset->vertex_count = data->vertex_count;
    asset->submeshes = data->submeshes;
    asset->submesh_count = data->submesh_count;
    asset->material_count = data->material_count;
    asset->rig = data->rig;
    asset->vertices = data->rig ? data->vertices : NULL;
    asset->skins = data->skins;

    int* slots = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, data->texture_count));
    PbrTextureInfo* infos = SDL_calloc((size_t)SDL_max(1, data->texture_count), sizeof(PbrTextureInfo));
    model->textures = SDL_calloc((size_t)SDL_max(1, data->texture_count), sizeof(Texture*));
    model->materials = SDL_malloc(sizeof(PbrMaterial) * (size_t)SDL_max(1, data->material_count));
    model_texture_slots(data, slots);

    for (int t = 0; t < data->texture_count; t++)
    {
        const ModelTexture* source = &data->textures[t];
        int srgb = model_slot_is_srgb(slots[t]);

        if (slots[t] != MODEL_TEXTURE_UNUSED)
        {
            model->textures[t] = source->data ? pbr_texture_load_memory(source->data, source->size, srgb) :
                pbr_texture_load_info(source->path, srgb, &infos[t]);
        }
    }

    for (int i = 0; i < data->material_count; i++)
    {
        PbrMaterial* material = &model->materials[i];
        int textures[MODEL_SLOT_COUNT];
        Texture* found[MODEL_SLOT_COUNT];
        model_material_convert(&data->materials[i], infos, material, textures);

        for (int slot = 0; slot < MODEL_SLOT_COUNT; slot++)
        {
            found[slot] = textures[slot] != MODEL_NO_TEXTURE ? model->textures[textures[slot]] : NULL;
        }

        material->base_color_texture = found[MODEL_SLOT_BASE_COLOR];
        material->emissive_texture = found[MODEL_SLOT_EMISSIVE];
        material->normal_texture = found[MODEL_SLOT_NORMAL];
        material->metallic_roughness_texture = found[MODEL_SLOT_METALLIC_ROUGHNESS];
        material->occlusion_texture = found[MODEL_SLOT_OCCLUSION];
    }

    asset->materials = model->materials;
    SDL_free(slots);
    SDL_free(infos);

    cached->data = model;

    DEBUG_LOG("[assets] model \"%s\" ready in %llu ms (%d submeshes, %d textures)\n", path, (unsigned long long)(SDL_GetTicks() - start),
        model->data.submesh_count, model->data.texture_count);

    return model;
}

// --- Materials --------------------------------------------------------------------------------------

const MaterialAsset* asset_get_material(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_MATERIAL_ASSET);

    if (cached)
    {
        return cached->data;
    }

    // Anything else (a texture, a built-in material) isn't one : not worth a cache entry.
    if (asset_type_for_file(path) != ASSET_MATERIAL)
    {
        return NULL;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    MaterialAsset material;
    cached = add_cached(path, CACHE_MATERIAL_ASSET);

    if (material_load(&material, absolute))
    {
        cached->data = SDL_malloc(sizeof(material));
        SDL_memcpy(cached->data, &material, sizeof(material));
    }

    return cached->data;
}

const PhysicsMaterial* asset_get_physics_material(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_PHYSICS_MATERIAL);

    if (cached)
    {
        return cached->data;
    }

    if (asset_type_for_file(path) != ASSET_PHYSICS_MATERIAL)
    {
        return NULL;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    PhysicsMaterial material;
    cached = add_cached(path, CACHE_PHYSICS_MATERIAL);

    if (physics_material_load(&material, absolute))
    {
        cached->data = SDL_malloc(sizeof(material));
        SDL_memcpy(cached->data, &material, sizeof(material));
    }

    return cached->data;
}

// Replaces what's cached, or what failed to load.
static void set_cached(const char* path, CacheKind kind, const void* data, size_t size)
{
    CacheEntry* cached = find_cached(path, kind);

    if (!cached)
    {
        cached = add_cached(path, kind);
    }

    if (!cached->data)
    {
        cached->data = SDL_malloc(size);
    }

    SDL_memcpy(cached->data, data, size);
}

void asset_set_material(const char* path, const MaterialAsset* material)
{
    set_cached(path, CACHE_MATERIAL_ASSET, material, sizeof(*material));
}

void asset_set_physics_material(const char* path, const PhysicsMaterial* material)
{
    set_cached(path, CACHE_PHYSICS_MATERIAL, material, sizeof(*material));
}

int asset_save_material(const char* path, const MaterialAsset* material)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));
    asset_set_material(path, material);

    return material_save(material, absolute);
}

int asset_save_physics_material(const char* path, const PhysicsMaterial* material)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));
    asset_set_physics_material(path, material);

    return physics_material_save(material, absolute);
}

void asset_material_color(const char* path, float out[3])
{
    const BuiltinMaterial* builtin = asset_find_builtin_material(path);
    const MaterialAsset* material = builtin ? NULL : asset_get_material(path);

    for (int c = 0; c < 3; c++)
    {
        out[c] = builtin ? builtin->color[c] : 0.8f;

        if (material)
        {
            out[c] = material->base_color[c] * (material->albedo_texture[0] ? 0.8f : 1.0f);
        }
    }
}

// --- Textures ---------------------------------------------------------------------------------------

Texture* asset_get_material_texture(const char* path, int srgb)
{
    CacheKind kind = srgb ? CACHE_MATERIAL_TEXTURE_SRGB : CACHE_MATERIAL_TEXTURE;
    CacheEntry* cached = find_cached(path, kind);

    if (cached)
    {
        return cached->data;
    }

    uint8_t* builtin = asset_builtin_pixels(path, ASSET_BUILTIN_TEXTURE_SIZE);

    if (builtin)
    {
        cached = add_cached(path, kind);
        cached->data = pbr_texture_from_pixels(builtin, ASSET_BUILTIN_TEXTURE_SIZE, ASSET_BUILTIN_TEXTURE_SIZE, 1);
        SDL_free(builtin);
        return cached->data;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    cached = add_cached(path, kind);
    cached->data = pbr_texture_load(absolute, srgb);

    return cached->data;
}

Texture* asset_get_sprite(const char* path, int* out_width, int* out_height)
{
    CacheEntry* cached = find_cached(path, CACHE_SPRITE);

    if (!cached)
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));

        cached = add_cached(path, CACHE_SPRITE);

        uint8_t* pixels = image_load(absolute, &cached->width, &cached->height);
        cached->data = pixels ? create_texture_from_pixels(pixels, cached->width, cached->height) : NULL;
        SDL_free(pixels);
    }

    if (out_width)
    {
        *out_width = cached->width;
    }

    if (out_height)
    {
        *out_height = cached->height;
    }

    return cached->data;
}

Texture* asset_get_thumbnail(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_THUMBNAIL);

    if (cached)
    {
        return cached->data;
    }

    // Made first : what it's made from may be loaded, and move the cache's entries.
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));
    Texture* thumbnail = asset_create_thumbnail(path, absolute);
    cached = add_cached(path, CACHE_THUMBNAIL);
    cached->data = thumbnail;

    return thumbnail;
}

const Environment* asset_get_environment(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_ENVIRONMENT);

    if (cached)
    {
        return cached->data;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    cached = add_cached(path, CACHE_ENVIRONMENT);

    Environment* environment = SDL_malloc(sizeof(Environment));

    if (!environment_load(absolute, environment))
    {
        SDL_free(environment);
        return NULL;
    }

    cached->data = environment;

    return environment;
}

AudioClip* asset_get_audio(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_AUDIO);

    if (cached)
    {
        return cached->data;
    }

    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    cached = add_cached(path, CACHE_AUDIO);
    cached->data = audio_load(absolute, 0);

    return cached->data;
}

const Environment* asset_get_sky(const float sun_direction[3])
{
    // It follows the sun : computed again only when it moved.
    if (!has_sky || SDL_memcmp(sky_sun, sun_direction, sizeof(sky_sun)) != 0)
    {
        wait_renderer_idle();

        if (has_sky)
        {
            environment_destroy(&sky);
        }

        has_sky = environment_create_procedural(sun_direction, &sky);
        SDL_memcpy(sky_sun, sun_direction, sizeof(sky_sun));
    }

    return has_sky ? &sky : NULL;
}

TiledMap* asset_get_tilemap(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_TILEMAP);

    if (!cached)
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));
        cached = add_cached(path, CACHE_TILEMAP);
        cached->data = tiled_map_load(absolute);
    }

    return cached->data;
}

void asset_set_tilemap(const char* path, TiledMap* map)
{
    CacheEntry* cached = find_cached(path, CACHE_TILEMAP);

    if (!cached)
    {
        cached = add_cached(path, CACHE_TILEMAP);
    }

    release(cached);
    cached->data = map;
}

Terrain* asset_get_terrain(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_TERRAIN);

    if (!cached)
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));
        cached = add_cached(path, CACHE_TERRAIN);
        cached->data = terrain_load(absolute);
    }

    return cached->data;
}

const Impostor* asset_get_impostor(const char* path)
{
    CacheEntry* cached = find_cached(path, CACHE_IMPOSTOR);

    if (!cached)
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        size_t size = 0;
        asset_absolute_path(path, absolute, sizeof(absolute));
        void* stored = SDL_LoadFile(absolute, &size);
        Impostor* impostor = stored ? impostor_create(stored, size) : NULL;
        SDL_free(stored);
        cached = add_cached(path, CACHE_IMPOSTOR);
        cached->data = impostor;
    }

    return cached->data;
}

Terrain* asset_swap_terrain(const char* path, Terrain* terrain)
{
    CacheEntry* cached = find_cached(path, CACHE_TERRAIN);

    if (!cached)
    {
        cached = add_cached(path, CACHE_TERRAIN);
    }

    Terrain* before = cached->data;
    cached->data = terrain;
    return before;
}

// --- For the engine -----------------------------------------------------------------------------------

static const ModelAsset* source_model(const char* path)
{
    const LoadedModel* model = asset_get_model(path);
    return model ? &model->asset : NULL;
}

static const LevelMesh* source_level_mesh(uint32_t handle)
{
    const EditMeshGpu* mesh = edit_mesh_gpu_get(handle);
    return mesh ? &mesh->level : NULL;
}

static const TiledMap* source_tilemap(const char* path)
{
    return asset_get_tilemap(path);
}

static void* source_collision(const char* model_path, uint32_t handle, CollisionKind kind)
{
    if (handle)
    {
        const EditMesh* mesh = edit_mesh_store_get(handle);
        return mesh ? collision_cook_edit_mesh(mesh, kind) : NULL;
    }

    const LoadedModel* model = asset_get_model(model_path);
    return model ? collision_cook_model(&model->data, kind) : NULL;
}

static const AssetSource source = {
    source_model,
    source_level_mesh,
    asset_get_material_texture,
    asset_get_sprite,
    asset_get_environment,
    asset_get_sky,
    asset_get_material,
    asset_get_physics_material,
    source_tilemap,
    asset_get_terrain,
    asset_get_impostor,
    asset_get_audio,
    source_collision,
    collision_free
};
