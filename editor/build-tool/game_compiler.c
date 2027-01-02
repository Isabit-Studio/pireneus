#include "game_compiler.h"

#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

#include "assets/asset_database.h"
#include "assets/builtin_materials.h"
#include "assets/image_file.h"
#include "bake/bake.h"
#include "bake/bake_data_internal.h"
#include "detail/mesh_detail_build.h"
#include "hlod/hlod_file.h"
#include "hlod/hlod_scene.h"
#include "jobs/jobs.h"
#include "meshedit/edit_mesh.h"
#include "meshedit/edit_mesh_geometry.h"
#include "model/model.h"
#include "model/model_material.h"
#include "pak_writer.h"
#include "physics/collision_cook.h"
#include "physics/physics.h"
#include "render/environment_build.h"
#include "render/texture_compiler.h"
#include "renderer/render3d/half_float.h"
#include "scene/scene_file.h"
#include "scene/scene_tilemap.h"
#include "script/script_registry.h"
#include "script_compiler.h"
#include "tiled/tiled_map_internal.h"
#include "world/world_build.h"

#define RUNTIME_NAME "pireneus-runtime"
#define PATH_SIZE (PROJECT_PATH_SIZE + ASSET_PATH_SIZE)
#define MAX_ADDED_FILES 256
#define PCM_MAX_SECONDS 8.0f // sounds longer than this stay compressed, and are decoded while playing

#ifdef _WIN32
#define EXECUTABLE_EXTENSION ".exe"
#else
#define EXECUTABLE_EXTENSION ""
#endif

// A model of the game, imported once.
typedef struct
{
    char path[ASSET_PATH_SIZE];
    ModelData data;
    int loaded;
    int is_linked;       // its entry to those of its textures
    int* textures;       // per ModelData::textures : its index in `textures`, -1 : unused
    int needs_rig;       // something moves, or might. Else it's as good as without one, and lighter
    int has_lightmap;    // in one scene at least
    int* sources;        // per vertex, as it's in the game : which of ModelData::vertices it is
    int vertex_count;    // there
} CompiledModel;

// A material texture to compile.
typedef struct
{
    char name[600];      // what its key is made from
    char path[600];      // absolute, or a built-in material's ; "" : in memory
    const void* data;    // an image file's contents, in its model
    size_t data_size;
    int srgb;
    int is_normal_map;   // everything that uses it does as one
    PbrTextureInfo info; // found when it's compiled
    void* compiled;
    size_t compiled_size;
} CompiledTexture;

typedef struct
{
    char path[ASSET_PATH_SIZE];
    Scene* scene;
    WorldBuild* world;      // with the scenes placed in it, and its cells
    BakeResult* bake;       // its lighting ; NULL : none
    SceneObject* objects;   // those that are always there, as they are in the game
    int object_count;
    uint64_t owner;         // the entry that what's found now is needed by
    uint32_t* mesh_numbers; // per handle of the mesh store : its number in the game ; 0 : none yet
    uint32_t mesh_capacity;
    uint32_t mesh_count;
} CompiledScene;

// What a build script added.
typedef struct
{
    char source[ASSET_PATH_SIZE];
    char destination[ASSET_PATH_SIZE]; // "" : an asset, for the pack
} AddedFile;

static Project* project;     // a copy : build scripts can change it
static ScriptBuild script_build;
static AddedFile added_files[MAX_ADDED_FILES];
static int added_file_count;
static PakWriter* writer;
static CompiledModel* models;
static int model_count;
static int model_capacity;
static CompiledTexture* textures;
static int texture_count;
static int texture_capacity;
static CompiledScene scenes[PROJECT_MAX_BUILD_SCENES + 1];
static int scene_count;
static int warning_count;
static SDL_AtomicInt textures_done;

// In a single printf() : textures are compiled on several threads, whose lines would mix.
static void print_line(const char* prefix, const char* format, va_list args)
{
    char text[2048];
    SDL_vsnprintf(text, sizeof(text), format, args);
    printf("%s%s\n", prefix, text);
    fflush(stdout);
}

static void progress(int percent, const char* format, ...)
{
    char prefix[16];
    SDL_snprintf(prefix, sizeof(prefix), "[%3d%%] ", percent);

    va_list args;
    va_start(args, format);
    print_line(prefix, format, args);
    va_end(args);
}

static void warn(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    print_line("Warning: ", format, args);
    va_end(args);
    warning_count++;
}

// --- What the scenes need ---------------------------------------------------------------------------------------

static void depend(CompiledScene* scene, PakKind kind, const char* name)
{
    pak_writer_link(writer, scene->owner, pak_key(kind, name));
}

// What's found from now on is needed by that entry, rather than by what needs it. Returns the previous one, to go back to.
static uint64_t own(CompiledScene* scene, PakKind kind, const char* name)
{
    uint64_t previous = scene->owner;
    scene->owner = pak_key(kind, name);
    return previous;
}

static int find_model(const char* path)
{
    for (int i = 0; i < model_count; i++)
    {
        if (SDL_strcmp(models[i].path, path) == 0)
        {
            return i;
        }
    }

    return -1;
}

static void add_model_path(const char* path)
{
    if (find_model(path) >= 0)
    {
        return;
    }

    if (model_count == model_capacity)
    {
        model_capacity = SDL_max(64, model_capacity * 2);
        models = SDL_realloc(models, sizeof(CompiledModel) * (size_t)model_capacity);
    }

    SDL_zero(models[model_count]);
    SDL_snprintf(models[model_count++].path, sizeof(models[0].path), "%s", path);
}

static int add_texture(const char* name, const char* absolute, const void* data, size_t data_size, int srgb, int is_normal_map)
{
    for (int i = 0; i < texture_count; i++)
    {
        if (textures[i].srgb == srgb && SDL_strcmp(textures[i].name, name) == 0)
        {
            textures[i].is_normal_map &= is_normal_map;
            return i;
        }
    }

    if (texture_count == texture_capacity)
    {
        texture_capacity = SDL_max(64, texture_capacity * 2);
        textures = SDL_realloc(textures, sizeof(CompiledTexture) * (size_t)texture_capacity);
    }

    CompiledTexture* texture = &textures[texture_count];
    SDL_zerop(texture);
    SDL_snprintf(texture->name, sizeof(texture->name), "%s", name);
    SDL_snprintf(texture->path, sizeof(texture->path), "%s", absolute);
    texture->data = data;
    texture->data_size = data_size;
    texture->srgb = srgb;
    texture->is_normal_map = is_normal_map;
    return texture_count++;
}

static void depend_texture(CompiledScene* scene, int index)
{
    depend(scene, textures[index].srgb ? PAK_TEXTURE_SRGB : PAK_TEXTURE, textures[index].name);
}

// By asset path.
static void need_texture(CompiledScene* scene, const char* path, int srgb, int is_normal_map)
{
    if (path[0])
    {
        char absolute[PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));
        depend_texture(scene, add_texture(path, asset_find_builtin_material(path) ? path : absolute, NULL, 0, srgb, is_normal_map));
    }
}

// The path of a surface's material : an asset, or a texture alone (assets_surface()).
static void need_surface(CompiledScene* scene, const char* path)
{
    if (!material_is_asset(path))
    {
        need_texture(scene, path, 1, 0);
        return;
    }

    depend(scene, PAK_MATERIAL, path);

    if (!pak_writer_has(writer, pak_key(PAK_MATERIAL, path)))
    {
        const MaterialAsset* material = asset_get_material(path);

        if (!material)
        {
            warn("the material '%s' can't be read.", path);
            return;
        }

        uint64_t previous = own(scene, PAK_MATERIAL, path);
        need_texture(scene, material->albedo_texture, 1, 0);
        need_texture(scene, material->emissive_texture, 1, 0);
        need_texture(scene, material->normal_texture, 0, 1);
        need_texture(scene, material->metallic_roughness_texture, 0, 0);
        need_texture(scene, material->occlusion_texture, 0, 0);
        scene->owner = previous;
        pak_writer_add(writer, PAK_MATERIAL, path, SDL_memcpy(SDL_malloc(sizeof(*material)), material, sizeof(*material)), sizeof(*material), NULL);
    }
}

// A model's textures : under their asset path when they're in the project, so that they're shared with what else uses them.
static void find_model_textures(CompiledModel* model)
{
    ModelData* data = &model->data;
    size_t root = SDL_strlen(project->root);
    model->textures = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, data->texture_count));
    model_texture_slots(data, model->textures);

    for (int t = 0; t < data->texture_count; t++)
    {
        const ModelTexture* texture = &data->textures[t];
        int slot = model->textures[t];
        char name[600];

        if (slot == MODEL_TEXTURE_UNUSED)
        {
            continue;
        }

        if (texture->data)
        {
            SDL_snprintf(name, sizeof(name), "%s#%d", model->path, t);
        }
        else
        {
            SDL_snprintf(name, sizeof(name), "%s", texture->path);

            for (char* c = name; *c; c++)
            {
                *c = *c == '\\' ? '/' : *c;
            }

            if (SDL_strncasecmp(name, project->root, root) == 0)
            {
                SDL_memmove(name, name + root, SDL_strlen(name + root) + 1);
            }
        }

        model->textures[t] = add_texture(name, texture->data ? "" : texture->path, texture->data, texture->size, model_slot_is_srgb(slot),
            slot == MODEL_SLOT_NORMAL);
    }
}

// `mesh` : a level mesh, rather than the model `name`.
static void add_collision(CompiledScene* scene, const char* name, const EditMesh* mesh, CollisionKind kind)
{
    PakKind entry_kind = kind == COLLISION_HULL ? PAK_COLLISION_HULL : PAK_COLLISION_MESH;
    int model = mesh ? -1 : find_model(name);

    if (!pak_writer_has(writer, pak_key(entry_kind, name)))
    {
        void* cooked = mesh ? collision_cook_edit_mesh(mesh, kind) : model >= 0 && models[model].loaded ? collision_cook_model(&models[model].data, kind) : NULL;

        if (!cooked)
        {
            return; // a box, then
        }

        size_t size = collision_size(cooked, kind);
        pak_writer_add(writer, entry_kind, name, SDL_memcpy(SDL_malloc(size), cooked, size), size, NULL);
        collision_free(cooked, kind);
    }

    depend(scene, entry_kind, name);
}

static void need_collision(CompiledScene* scene, const SceneObject* object, const char* mesh_name)
{
    int collider = physics_collider(object);

    // Its scripts may give it a body.
    if ((object->body_type == SCENE_BODY_NONE && scene_object_script_count(object) == 0) || object->is_2d || object->terrain[0] ||
        (collider != SCENE_COLLIDER_CONVEX && collider != SCENE_COLLIDER_MESH))
    {
        return;
    }

    const EditMesh* mesh = object->mesh ? edit_mesh_store_get(object->mesh) : NULL;

    if (mesh || !object->mesh)
    {
        add_collision(scene, object->mesh ? mesh_name : object->model, mesh, collider == SCENE_COLLIDER_CONVEX ? COLLISION_HULL : COLLISION_MESH);
    }
}

static void need_sprite(CompiledScene* scene, const char* path)
{
    if (pak_writer_has(writer, pak_key(PAK_SPRITE, path)))
    {
        depend(scene, PAK_SPRITE, path);
        return;
    }

    char absolute[PATH_SIZE];
    int width = 0;
    int height = 0;
    asset_absolute_path(path, absolute, sizeof(absolute));
    uint8_t* pixels = image_load(absolute, &width, &height);

    if (!pixels)
    {
        warn("the sprite '%s' can't be read.", path);
        return;
    }

    size_t size = 0;
    void* compiled = texture_compile_sprite(pixels, width, height, &size);
    SDL_free(pixels);
    pak_writer_add(writer, PAK_SPRITE, path, compiled, size, NULL);
    depend(scene, PAK_SPRITE, path);
}

static void need_tilemap(CompiledScene* scene, const char* path)
{
    depend(scene, PAK_TILEMAP, path);

    if (pak_writer_has(writer, pak_key(PAK_TILEMAP, path)))
    {
        return;
    }

    const TiledMap* map = asset_get_tilemap(path);

    if (!map)
    {
        warn("the tilemap '%s' can't be read.", path);
        return;
    }

    char tileset[SCENE_PATH_SIZE * 2];
    scene_tilemap_tileset_path(path, map, tileset, sizeof(tileset));
    uint64_t previous = own(scene, PAK_TILEMAP, path);
    need_sprite(scene, tileset);
    scene->owner = previous;

    Blob blob = { 0 };
    struct TiledMap stored = *map;
    blob_add(&blob, &stored, sizeof(stored));

    for (int layer = 0; layer < TILED_MAX_LAYERS; layer++)
    {
        stored.layers[layer].tiles = layer < map->layer_count ? (uint32_t*)(uintptr_t)blob_add(&blob, map->layers[layer].tiles,
            sizeof(uint32_t) * (size_t)map->width * (size_t)map->height) : NULL;
    }

    stored.storage = NULL;
    SDL_memcpy(blob.data, &stored, sizeof(stored));
    pak_writer_add(writer, PAK_TILEMAP, path, blob.data, blob.size, NULL);
}

static void need_model(CompiledScene* compiled, const char* path);
static void need_impostor(CompiledScene* scene, const char* path);

static void need_plant_type(CompiledScene* scene, const TerrainPlantType* type)
{
    if (!type->model[0] || find_model(type->model) < 0)
    {
        return;
    }

    need_model(scene, type->model);

    if (type->material[0])
    {
        need_surface(scene, type->material);
    }

    if (type->impostor[0] && project->settings.render_path != RENDER_PATH_2D)
    {
        need_impostor(scene, type->impostor);
    }

    if (type->collision == TERRAIN_PLANT_HULL)
    {
        add_collision(scene, type->model, NULL, COLLISION_HULL);
    }
}

static void need_terrain(CompiledScene* scene, const char* path)
{
    depend(scene, PAK_TERRAIN, path);

    if (pak_writer_has(writer, pak_key(PAK_TERRAIN, path)))
    {
        return;
    }

    const Terrain* terrain = asset_get_terrain(path);

    if (!terrain)
    {
        warn("the terrain '%s' can't be read.", path);
        return;
    }

    size_t size = 0;
    void* stored = terrain_serialize(terrain, &size);

    if (!stored)
    {
        warn("the terrain '%s' doesn't fit in memory.", path);
        return;
    }

    uint64_t previous = own(scene, PAK_TERRAIN, path);

    for (int i = 0; i < TERRAIN_LAYERS; i++)
    {
        if (terrain->layers[i].material[0])
        {
            need_surface(scene, terrain->layers[i].material);
        }
    }

    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        need_plant_type(scene, &terrain->plant_types[t]);
    }

    scene->owner = previous;
    pak_writer_add(writer, PAK_TERRAIN, path, stored, size, NULL);
}

// A short sound as its samples : nothing to decode when it's played. Anything longer as it is in its file.
static void need_audio(CompiledScene* scene, const char* path, int is_music)
{
    if (pak_writer_has(writer, pak_key(PAK_AUDIO, path)))
    {
        depend(scene, PAK_AUDIO, path);
        return;
    }

    char absolute[PATH_SIZE];
    SDL_AudioSpec spec;
    asset_absolute_path(path, absolute, sizeof(absolute));
    MIX_AudioDecoder* decoder = MIX_CreateAudioDecoder(absolute, 0);

    if (!decoder || !MIX_GetAudioDecoderFormat(decoder, &spec))
    {
        warn("the sound '%s' can't be read : %s", path, SDL_GetError());
        return;
    }

    uint32_t info[3] = { PAK_AUDIO_FILE, 0, 0 };
    spec.format = SDL_AUDIO_S16;
    size_t limit = (size_t)(PCM_MAX_SECONDS * (float)spec.freq) * (size_t)spec.channels * 2;
    size_t size = 0;
    uint8_t* data = is_music ? NULL : SDL_malloc(limit);

    while (data)
    {
        // One more read than what fits : it's short enough only if there's nothing left.
        uint8_t overflow[64];
        int full = size == limit;
        int read = MIX_DecodeAudio(decoder, full ? overflow : data + size, full ? (int)sizeof(overflow) : (int)(limit - size), &spec);

        if (read <= 0 && size > 0)
        {
            info[0] = PAK_AUDIO_PCM16;
            info[1] = (uint32_t)spec.freq;
            info[2] = (uint32_t)spec.channels;
            break;
        }

        if (read <= 0 || full)
        {
            SDL_free(data);
            data = NULL;
            size = 0;
            break;
        }

        size += (size_t)read;
    }

    MIX_DestroyAudioDecoder(decoder);

    if (!data)
    {
        data = SDL_LoadFile(absolute, &size);
    }

    if (data)
    {
        pak_writer_add(writer, PAK_AUDIO, path, data, size, info);
        depend(scene, PAK_AUDIO, path);
    }
}

static void add_environment(const char* name, EnvironmentData* data)
{
    Blob blob = { 0 };
    EnvironmentData stored = *data;
    blob_add(&blob, &stored, sizeof(stored));
    stored.panorama = (const uint16_t*)(uintptr_t)blob_add(&blob, data->panorama, (size_t)data->width * (size_t)data->height * 8);

    for (int m = 0; m < data->prefiltered_mips; m++)
    {
        size_t size = (size_t)SDL_max(1, data->prefiltered_width >> m) * (size_t)SDL_max(1, data->prefiltered_height >> m) * 8;
        stored.prefiltered[m] = (const uint16_t*)(uintptr_t)blob_add(&blob, data->prefiltered[m], size);
    }

    SDL_memcpy(blob.data, &stored, sizeof(stored));
    pak_writer_add(writer, PAK_ENVIRONMENT, name, blob.data, blob.size, NULL);
}

static int need_skybox(CompiledScene* compiled, const char* path)
{
    if (!pak_writer_has(writer, pak_key(PAK_ENVIRONMENT, path)))
    {
        EnvironmentData data;
        char absolute[PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));

        if (!environment_build_file(absolute, &data))
        {
            warn("the skybox '%s' can't be read.", path);
            return 0;
        }

        add_environment(path, &data);
        environment_data_free(&data);
    }

    depend(compiled, PAK_ENVIRONMENT, path);
    return 1;
}

static void need_environment(CompiledScene* compiled)
{
    const Scene* scene = compiled->scene;
    EnvironmentData data;

    if (scene->skybox[0] && need_skybox(compiled, scene->skybox))
    {
        return;
    }

    char name[SCENE_PATH_SIZE + 16];
    const float sun[3] = {
        SDL_cosf(scene->sun_pitch) * SDL_sinf(scene->sun_yaw),
        SDL_sinf(scene->sun_pitch),
        SDL_cosf(scene->sun_pitch) * SDL_cosf(scene->sun_yaw)
    };
    SDL_snprintf(name, sizeof(name), "%s#sky", compiled->path);
    environment_build_procedural(sun, &data);
    add_environment(name, &data);
    environment_data_free(&data);
    depend(compiled, PAK_ENVIRONMENT, name);
}

// Without the faces of tool materials (nodraw, clip...), that only collide.
static void add_detail(Blob* blob, const MeshDetail* detail, MeshDetail* out_stored);

static void add_level_mesh(CompiledScene* scene, const char* name, uint32_t handle)
{
    const EditMesh* mesh = edit_mesh_store_get(handle);
    depend(scene, PAK_LEVEL_MESH, name);

    if (!mesh || pak_writer_has(writer, pak_key(PAK_LEVEL_MESH, name)))
    {
        return;
    }

    uint64_t previous = own(scene, PAK_LEVEL_MESH, name);

    for (int m = 0; m < mesh->material_count; m++)
    {
        if (!asset_is_tool_material(mesh->materials[m]))
        {
            need_surface(scene, mesh->materials[m]);
        }
    }

    scene->owner = previous;

    EditMeshGeometry geometry;
    edit_mesh_geometry_create(mesh, &geometry);

    // The vertices stay as they were baked : lightmap UVs are per vertex.
    uint32_t* indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, geometry.index_count));
    int index_count = 0;
    int part_count = 0;

    for (int p = 0; p < geometry.part_count; p++)
    {
        LevelMeshPart part = geometry.parts[p];

        if (!part.tool)
        {
            SDL_memcpy(&indices[index_count], &geometry.indices[part.first_index], sizeof(uint32_t) * (size_t)part.index_count);
            part.first_index = index_count;
            index_count += part.index_count;
            geometry.parts[part_count++] = part;
        }
    }

    Blob blob = { 0 };
    PakLevelMesh stored;
    SDL_zero(stored);
    blob_add(&blob, &stored, sizeof(stored));
    uint64_t parts = blob_add(&blob, geometry.parts, sizeof(LevelMeshPart) * (size_t)part_count);

    for (int p = 0; p < part_count; p++)
    {
        const char* material = geometry.parts[p].material;
        uint64_t offset = blob_add(&blob, material, SDL_strlen(material) + 1);
        ((LevelMeshPart*)(blob.data + parts))[p].material = (const char*)(uintptr_t)offset;
    }

    MeshDetailBuild build;
    DetailSource* sources = SDL_malloc(sizeof(DetailSource) * (size_t)SDL_max(1, part_count));

    for (int p = 0; p < part_count; p++)
    {
        sources[p].first_index = geometry.parts[p].first_index;
        sources[p].index_count = geometry.parts[p].index_count;
    }

    if (mesh_detail_build(geometry.vertices, geometry.vertex_count, indices, NULL, sources, part_count, 0, &build))
    {
        add_detail(&blob, &build.detail, &stored.detail);
        mesh_detail_free(&build);
    }

    SDL_free(sources);
    stored.kept_size = (uint32_t)blob.size;
    stored.level.vertex_count = geometry.vertex_count;
    stored.level.parts = (const LevelMeshPart*)(uintptr_t)parts;
    stored.level.part_count = part_count;
    stored.level.shape = edit_mesh_geometry_shape(&geometry);
    SDL_memcpy(stored.level.bounds, geometry.bounds, sizeof(stored.level.bounds));
    stored.index_count = index_count;
    stored.vertices = blob_add(&blob, geometry.vertices, index_count > 0 ? sizeof(MeshVertex) * (size_t)geometry.vertex_count : 0);
    stored.indices = blob_add(&blob, indices, sizeof(uint32_t) * (size_t)index_count);
    SDL_memcpy(blob.data, &stored, sizeof(stored));

    pak_writer_add(writer, PAK_LEVEL_MESH, name, blob.data, blob.size, NULL);
    SDL_free(indices);
    edit_mesh_geometry_free(&geometry);
}

static void need_model(CompiledScene* compiled, const char* path)
{
    CompiledModel* model = &models[find_model(path)];

    if (!model->loaded)
    {
        return;
    }

    depend(compiled, PAK_MODEL, path);

    if (model->is_linked)
    {
        return;
    }

    uint64_t previous = own(compiled, PAK_MODEL, path);
    model->is_linked = 1;

    for (int t = 0; t < model->data.texture_count; t++)
    {
        if (model->textures[t] >= 0)
        {
            depend_texture(compiled, model->textures[t]);
        }
    }

    compiled->owner = previous;
}

static void need_physics_material(CompiledScene* compiled, const char* path)
{
    const PhysicsMaterial* material = asset_get_physics_material(path);

    if (!material)
    {
        return;
    }

    if (!pak_writer_has(writer, pak_key(PAK_PHYSICS_MATERIAL, path)))
    {
        pak_writer_add(writer, PAK_PHYSICS_MATERIAL, path, SDL_memcpy(SDL_malloc(sizeof(PhysicsMaterial)), material, sizeof(PhysicsMaterial)),
            sizeof(PhysicsMaterial), NULL);
    }

    depend(compiled, PAK_PHYSICS_MATERIAL, path);
}

// What only a script refers to : one of its properties, or a build script. Scenes are already there (load_scenes()).
static void need_asset(CompiledScene* compiled, const char* path, AssetType type)
{
    switch (type)
    {
    case ASSET_MODEL:
    {
        // It may well give it a body.
        SceneObject object;
        scene_object_init(&object, "");
        SDL_snprintf(object.model, sizeof(object.model), "%s", path);
        object.body_type = SCENE_BODY_DYNAMIC;
        need_model(compiled, path);
        need_collision(compiled, &object, "");
        models[find_model(path)].needs_rig = 1;
        break;
    }

    case ASSET_TEXTURE: need_texture(compiled, path, 1, 0); break;
    case ASSET_SPRITE: need_sprite(compiled, path); break;
    case ASSET_AUDIO: need_audio(compiled, path, 0); break;
    case ASSET_MATERIAL: need_surface(compiled, path); break;
    case ASSET_PHYSICS_MATERIAL: need_physics_material(compiled, path); break;
    case ASSET_TILEMAP: need_tilemap(compiled, path); break;
    case ASSET_TERRAIN: need_terrain(compiled, path); break;
    case ASSET_SKYBOX: need_skybox(compiled, path); break;
    case ASSET_SCENE: break;
    default: warn("'%s' isn't an asset the game can load : see add_file().", path); break;
    }
}

static void need_impostor(CompiledScene* scene, const char* path)
{
    if (!pak_writer_has(writer, pak_key(PAK_IMPOSTOR, path)))
    {
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        size_t size = 0;
        asset_absolute_path(path, absolute, sizeof(absolute));
        void* stored = SDL_LoadFile(absolute, &size);

        if (!impostor_valid(stored, size))
        {
            warn("the impostor '%s' can't be read : it has to be baked again.", path);
            SDL_free(stored);
            return;
        }

        pak_writer_add(writer, PAK_IMPOSTOR, path, stored, size, NULL);
    }

    depend(scene, PAK_IMPOSTOR, path);
}

// A level mesh's number in the game : those that several placed scenes share are only there once.
static uint32_t mesh_number(CompiledScene* compiled, uint32_t handle)
{
    if (handle >= compiled->mesh_capacity)
    {
        uint32_t capacity = SDL_max(handle + 1, compiled->mesh_capacity * 2);
        compiled->mesh_numbers = SDL_realloc(compiled->mesh_numbers, sizeof(uint32_t) * capacity);
        SDL_memset(compiled->mesh_numbers + compiled->mesh_capacity, 0, sizeof(uint32_t) * (capacity - compiled->mesh_capacity));
        compiled->mesh_capacity = capacity;
    }

    if (!compiled->mesh_numbers[handle])
    {
        compiled->mesh_numbers[handle] = ++compiled->mesh_count;
    }

    return compiled->mesh_numbers[handle];
}

// All that an object uses, but for the models and their textures : those are the longest to import, and done together.
// It's then as it will be in the game.
static void gather_object(CompiledScene* compiled, SceneObject* object)
{
    char mesh_name[SCENE_PATH_SIZE + 16] = "";

    if (object->mesh)
    {
        SDL_snprintf(mesh_name, sizeof(mesh_name), "%s#%u", compiled->path, mesh_number(compiled, object->mesh));
        add_level_mesh(compiled, mesh_name, object->mesh);
    }
    else if (object->model[0])
    {
        need_model(compiled, object->model);
        models[find_model(object->model)].needs_rig |= !scene_object_is_static(object);
    }
    else if (object->terrain[0])
    {
        need_terrain(compiled, object->terrain);
    }
    else if (object->tilemap[0])
    {
        need_tilemap(compiled, object->tilemap);
    }
    else if (object->sprite[0])
    {
        need_sprite(compiled, object->sprite);
    }

    if (object->impostor[0] && project->settings.render_path != RENDER_PATH_2D)
    {
        need_impostor(compiled, object->impostor);
    }

    if (object->override_material && object->material[0])
    {
        need_surface(compiled, object->material);
    }
    else if (object->override_material)
    {
        need_texture(compiled, object->albedo_texture, 1, 0);
        need_texture(compiled, object->normal_texture, 0, 1);
        need_texture(compiled, object->metallic_roughness_texture, 0, 0);
    }

    if (object->audio[0])
    {
        need_audio(compiled, object->audio, object->audio_is_music);
    }

    if (object->physics_material[0])
    {
        need_physics_material(compiled, object->physics_material);
    }

    for (int s = 0; s < scene_object_script_count(object); s++)
    {
        char path[SCENE_PATH_SIZE];
        int position = 0;

        for (const ScriptProperty* property; (property = script_next_asset(&object->scripts[s], &position, path)) != NULL; )
        {
            need_asset(compiled, path, script_asset_type(property->asset));
        }

        if (!script_find_class(object->scripts[s].name))
        {
            warn("'%s', in '%s', has a script that the project doesn't : '%s'.", object->name, compiled->path, object->scripts[s].name);
        }
    }

    need_collision(compiled, object, mesh_name);
    object->mesh = object->mesh ? mesh_number(compiled, object->mesh) : 0;
    object->hidden = object->selected = 0;
}

// The objects of a cell, or those that are always loaded. SDL_free() them.
static SceneObject* gather_cell(CompiledScene* compiled, int cell, int* out_count)
{
    const int* indices;
    *out_count = world_build_cell(compiled->world, cell, &indices);
    SceneObject* objects = SDL_malloc(sizeof(SceneObject) * (size_t)SDL_max(1, *out_count));

    for (int i = 0; i < *out_count; i++)
    {
        world_build_object(compiled->world, indices[i], &objects[i]);
        gather_object(compiled, &objects[i]);
    }

    return objects;
}

static void add_world(CompiledScene* compiled)
{
    const WorldGrid* grid = world_build_grid(compiled->world);
    PakWorld stored;
    Blob blob = { 0 };
    SDL_zero(stored);

    for (int cell = 0; cell < grid->cell_count; cell++)
    {
        char name[SCENE_PATH_SIZE + 16];
        int count = 0;
        SDL_snprintf(name, sizeof(name), "%s@%d", compiled->path, cell);
        own(compiled, PAK_CELL, name);
        SceneObject* objects = gather_cell(compiled, cell, &count);
        pak_writer_add(writer, PAK_CELL, name, objects, sizeof(SceneObject) * (size_t)count, NULL);
    }

    stored.settings = grid->settings;
    stored.cell_count = grid->cell_count;
    stored.object_count = grid->object_count;
    blob_add(&blob, &stored, sizeof(stored));
    stored.cells = blob_add(&blob, grid->cells, sizeof(WorldCell) * (size_t)grid->cell_count);
    SDL_memcpy(blob.data, &stored, sizeof(stored));
    pak_writer_add(writer, PAK_WORLD, compiled->path, blob.data, blob.size, NULL);
}

// What physics_object_extent() says, without the assets that the game loads.
static void object_extent(void* context, const SceneObject* object, float out_half[3], float out_center[3])
{
    float bounds[6] = { 0 };
    int has_bounds = 0;
    (void)context;

    if (object->mesh)
    {
        const EditMesh* mesh = edit_mesh_store_get(object->mesh);

        if (mesh)
        {
            edit_mesh_bounds(mesh, bounds);
            has_bounds = 1;
        }
    }
    else if (object->model[0])
    {
        const CompiledModel* model = &models[find_model(object->model)];
        has_bounds = model->loaded;

        for (int axis = 0; axis < 3 && has_bounds; axis++)
        {
            bounds[axis] = model->data.bounds_min[axis];
            bounds[axis + 3] = model->data.bounds_max[axis];
        }
    }
    else if (object->terrain[0])
    {
        const Terrain* terrain = asset_get_terrain(object->terrain);

        if (terrain)
        {
            terrain_bounds(terrain, bounds);
            has_bounds = 1;
        }
    }
    else if (object->tilemap[0])
    {
        const TiledMap* map = asset_get_tilemap(object->tilemap);
        float size[2];

        if (map)
        {
            scene_tilemap_size(object, map, size);
            bounds[0] = -(bounds[3] = size[0] * 0.5f);
            bounds[1] = -(bounds[4] = size[1] * 0.5f);
            has_bounds = 1;
        }
    }

    physics_extent_of_bounds(object, has_bounds ? bounds : NULL, out_half, out_center);
}

static void gather(CompiledScene* compiled)
{
    const WorldGrid* grid = world_build_grid(compiled->world);
    world_build_partition(compiled->world);
    own(compiled, PAK_SCENE, compiled->path);
    compiled->objects = gather_cell(compiled, WORLD_ALWAYS_LOADED, &compiled->object_count);

    for (int i = 0; i < added_file_count; i++)
    {
        if (!added_files[i].destination[0])
        {
            need_asset(compiled, added_files[i].source, asset_type_for_path(added_files[i].source));
        }
    }

    if (project->settings.render_path != RENDER_PATH_2D)
    {
        need_environment(compiled);
    }

    if (compiled->object_count > SCENE_MAX_OBJECTS)
    {
        warn("'%s' has %d objects that are always there, and a game can only have %d at once : the others are left out. See docs/World-Partition.md.",
            compiled->path, compiled->object_count, SCENE_MAX_OBJECTS);
        compiled->object_count = SCENE_MAX_OBJECTS;
    }

    if (grid->settings.grid != SCENE_GRID_NONE)
    {
        add_world(compiled);
        progress(8, "World of %s : %d objects, %d always loaded, %d cells", compiled->path, world_build_count(compiled->world), compiled->object_count,
            grid->cell_count);
    }
}

// --- Models and textures --------------------------------------------------------------------------------------------

static void load_models(void* context, int begin, int end)
{
    (void)context;

    for (int i = begin; i < end; i++)
    {
        char absolute[PATH_SIZE];
        asset_absolute_path(models[i].path, absolute, sizeof(absolute));
        models[i].loaded = model_load(absolute, &models[i].data);
    }
}

static void compile_textures(void* context, int begin, int end)
{
    CompiledTexture* batch = context;

    for (int i = begin; i < end; i++)
    {
        CompiledTexture* texture = &batch[i];
        PbrImage image;
        int loaded = 0;
        uint8_t* builtin = texture->data ? NULL : asset_builtin_pixels(texture->path, ASSET_BUILTIN_TEXTURE_SIZE);

        if (builtin)
        {
            pbr_image_from_pixels(builtin, ASSET_BUILTIN_TEXTURE_SIZE, ASSET_BUILTIN_TEXTURE_SIZE, texture->srgb, &image);
            SDL_free(builtin);
            loaded = 1;
        }
        else
        {
            loaded = texture->data ? pbr_image_load_memory(texture->data, texture->data_size, texture->srgb, &image) :
                pbr_image_load(texture->path, texture->srgb, &image);
        }

        if (loaded)
        {
            texture->info = image.info;
            texture->compiled = texture_compile(&image, texture->is_normal_map, project->build.compress_textures, &texture->compiled_size);
            pbr_image_free(&image);
        }

        int done = SDL_AddAtomicInt(&textures_done, 1) + 1;
        progress(20 + 60 * done / SDL_max(1, texture_count), "Texture %s", texture->name);
    }
}

// Its finer levels, the coarsest first : as they're read.
static void split_texture(CompiledTexture* texture)
{
    void* levels[GPU_MAX_MIPS];
    size_t sizes[GPU_MAX_MIPS];
    uint64_t key = pak_key(texture->srgb ? PAK_TEXTURE_SRGB : PAK_TEXTURE, texture->name);

    for (int l = texture_split(texture->compiled, &texture->compiled_size, levels, sizes) - 1; l >= 0; l--)
    {
        pak_writer_add_key(writer, PAK_STREAMED, pak_level_key(key, 0, l), levels[l], sizes[l], NULL);
    }

    texture->compiled = SDL_realloc(texture->compiled, texture->compiled_size);
}

static void add_detail(Blob* blob, const MeshDetail* detail, MeshDetail* out_stored)
{
    *out_stored = *detail;
    out_stored->parts = (const DetailPart*)(uintptr_t)blob_add(blob, detail->parts, sizeof(DetailPart) * (size_t)detail->part_count);
    out_stored->clusters = (const DetailCluster*)(uintptr_t)blob_add(blob, detail->clusters, sizeof(DetailCluster) * (size_t)detail->cluster_count);
    out_stored->pieces = (DetailPiece*)(uintptr_t)blob_add(blob, detail->pieces, sizeof(DetailPiece) * (size_t)detail->piece_count);
}

// Per vertex of the game's model, what was per vertex of its file. SDL_free() it.
static void* reorder(const CompiledModel* model, const void* data, size_t stride)
{
    uint8_t* out = SDL_malloc(stride * (size_t)SDL_max(1, model->vertex_count));

    for (int v = 0; v < model->vertex_count; v++)
    {
        SDL_memcpy(out + stride * (size_t)v, (const uint8_t*)data + stride * (size_t)model->sources[v], stride);
    }

    return out;
}

// The levels of its pieces that are read when they're needed, the coarsest first.
static void add_model_levels(const CompiledModel* model, const MeshDetailBuild* build, const MeshVertex* vertices)
{
    uint64_t key = pak_key(PAK_MODEL, model->path);

    for (int p = 0; p < build->detail.piece_count; p++)
    {
        const DetailLayout* layout = &build->layouts[p];
        const MeshVertex* piece_vertices = vertices + build->detail.pieces[p].first_vertex;
        const uint32_t* piece_indices = build->indices + layout->first_index;

        for (int l = layout->base - 1; l >= 0; l--)
        {
            int first_vertex = layout->vertex_counts[l + 1];
            int first_index = layout->index_counts[l + 1];
            size_t vertices_size = sizeof(MeshVertex) * (size_t)(layout->vertex_counts[l] - first_vertex);
            size_t indices_size = sizeof(uint32_t) * (size_t)(layout->index_counts[l] - first_index);
            uint8_t* level = SDL_malloc(SDL_max(1, vertices_size + indices_size));
            SDL_memcpy(level, piece_vertices + first_vertex, vertices_size);
            SDL_memcpy(level + vertices_size, piece_indices + first_index, indices_size);
            pak_writer_add_key(writer, PAK_STREAMED, pak_level_key(key, p, l), level, vertices_size + indices_size, NULL);
        }
    }
}

static void add_model(CompiledModel* model)
{
    const ModelData* data = &model->data;
    const AnimRig* rig = model->needs_rig ? data->rig : NULL;
    DetailSource* parts = SDL_malloc(sizeof(DetailSource) * (size_t)SDL_max(1, data->submesh_count));
    MeshDetailBuild build;

    for (int s = 0; s < data->submesh_count; s++)
    {
        parts[s].first_index = data->submeshes[s].first_index;
        parts[s].index_count = data->submeshes[s].index_count;
    }

    // An animated one is deformed whole, in memory : it has levels to draw, but they're all there.
    int is_built = mesh_detail_build(data->vertices, data->vertex_count, data->indices, model->has_lightmap ? data->vertex_charts : NULL, parts,
        data->submesh_count, rig ? MESH_DETAIL_LEVELS : MESH_DETAIL_LEVELS | MESH_DETAIL_PIECES, &build);
    SDL_free(parts);

    if (!is_built)
    {
        warn("there isn't enough memory for the model '%s'.", model->path);
        return;
    }

    model->vertex_count = build.vertex_count;
    model->sources = build.sources;
    build.sources = NULL;

    Blob blob = { 0 };
    PakModel stored;
    SDL_zero(stored);
    blob_add(&blob, &stored, sizeof(stored));

    ModelAsset* asset = &stored.asset;
    asset->vertex_count = model->vertex_count;
    asset->submesh_count = data->submesh_count;
    asset->material_count = data->material_count;
    asset->submeshes = (const ModelSubmesh*)(uintptr_t)blob_add(&blob, data->submeshes, sizeof(ModelSubmesh) * (size_t)data->submesh_count);

    add_detail(&blob, &build.detail, &stored.detail);
    PakPiece* pieces = SDL_calloc((size_t)build.detail.piece_count, sizeof(PakPiece));
    MeshVertex* vertices = reorder(model, data->vertices, sizeof(MeshVertex));
    stored.pieces = blob_add(&blob, pieces, sizeof(PakPiece) * (size_t)build.detail.piece_count); // filled below

    for (int axis = 0; axis < 3; axis++)
    {
        asset->bounds[axis] = data->bounds_min[axis];
        asset->bounds[axis + 3] = data->bounds_max[axis];
    }

    PbrTextureInfo* infos = SDL_calloc((size_t)SDL_max(1, data->texture_count), sizeof(PbrTextureInfo));
    PbrMaterial* materials = SDL_malloc(sizeof(PbrMaterial) * (size_t)SDL_max(1, data->material_count));
    uint64_t* keys = SDL_calloc((size_t)SDL_max(1, data->material_count) * PAK_MATERIAL_TEXTURES, sizeof(uint64_t));

    for (int t = 0; t < data->texture_count; t++)
    {
        if (model->textures[t] >= 0)
        {
            infos[t] = textures[model->textures[t]].info;
        }
    }

    for (int m = 0; m < data->material_count; m++)
    {
        int slots[MODEL_SLOT_COUNT];
        model_material_convert(&data->materials[m], infos, &materials[m], slots);

        for (int slot = 0; slot < MODEL_SLOT_COUNT; slot++)
        {
            if (slots[slot] != MODEL_NO_TEXTURE)
            {
                const CompiledTexture* texture = &textures[model->textures[slots[slot]]];
                keys[m * PAK_MATERIAL_TEXTURES + slot] = pak_key(texture->srgb ? PAK_TEXTURE_SRGB : PAK_TEXTURE, texture->name);
            }
        }
    }

    asset->materials = (const PbrMaterial*)(uintptr_t)blob_add(&blob, materials, sizeof(PbrMaterial) * (size_t)data->material_count);
    stored.texture_keys = blob_add(&blob, keys, sizeof(uint64_t) * PAK_MATERIAL_TEXTURES * (size_t)data->material_count);
    SDL_free(infos);
    SDL_free(materials);
    SDL_free(keys);

    if (rig)
    {
        AnimClip* clips = SDL_malloc(sizeof(AnimClip) * (size_t)SDL_max(1, rig->clip_count));

        for (int c = 0; c < rig->clip_count; c++)
        {
            const AnimClip* clip = &rig->clips[c];
            int constants = 0;

            for (int t = 0; t < clip->constant_track_count; t++)
            {
                constants = SDL_max(constants, clip->constant_tracks[t].offset + (clip->constant_tracks[t].channel == ANIM_ROTATION ? 4 : 3));
            }

            clips[c] = *clip;
            clips[c].samples = (float*)(uintptr_t)blob_add(&blob, clip->samples, sizeof(float) * (size_t)clip->sample_count * (size_t)clip->row_size);
            clips[c].constants = (float*)(uintptr_t)blob_add(&blob, clip->constants, sizeof(float) * (size_t)constants);
            clips[c].tracks = (AnimTrack*)(uintptr_t)blob_add(&blob, clip->tracks, sizeof(AnimTrack) * (size_t)clip->track_count);
            clips[c].constant_tracks = (AnimTrack*)(uintptr_t)blob_add(&blob, clip->constant_tracks, sizeof(AnimTrack) * (size_t)clip->constant_track_count);
        }

        stored.rig = *rig;
        stored.rig.nodes = (AnimNode*)(uintptr_t)blob_add(&blob, rig->nodes, sizeof(AnimNode) * (size_t)rig->node_count);
        stored.rig.joints = (AnimJoint*)(uintptr_t)blob_add(&blob, rig->joints, sizeof(AnimJoint) * (size_t)rig->joint_count);
        stored.rig.clips = (AnimClip*)(uintptr_t)blob_add(&blob, clips, sizeof(AnimClip) * (size_t)rig->clip_count);
        SDL_free(clips);

        // What deforms it on the CPU stays there.
        VertexSkin* skins = reorder(model, data->skins, sizeof(VertexSkin));
        stored.skins = blob_add(&blob, skins, sizeof(VertexSkin) * (size_t)model->vertex_count);
        stored.vertices = blob_add(&blob, vertices, sizeof(MeshVertex) * (size_t)model->vertex_count);
        SDL_free(skins);
    }

    stored.kept_size = (uint32_t)blob.size;

    for (int p = 0; p < build.detail.piece_count; p++)
    {
        const DetailLayout* layout = &build.layouts[p];
        pieces[p].base = layout->base;
        SDL_memcpy(pieces[p].vertex_counts, layout->vertex_counts, sizeof(pieces[p].vertex_counts));
        SDL_memcpy(pieces[p].index_counts, layout->index_counts, sizeof(pieces[p].index_counts));
        pieces[p].vertices = rig ? stored.vertices : blob_add(&blob, vertices + build.detail.pieces[p].first_vertex,
            sizeof(MeshVertex) * (size_t)layout->vertex_counts[layout->base]);
        pieces[p].indices = blob_add(&blob, build.indices + layout->first_index, sizeof(uint32_t) * (size_t)layout->index_counts[layout->base]);
    }

    SDL_memcpy(blob.data + stored.pieces, pieces, sizeof(PakPiece) * (size_t)build.detail.piece_count);
    SDL_memcpy(blob.data, &stored, sizeof(stored));
    add_model_levels(model, &build, vertices);
    pak_writer_add(writer, PAK_MODEL, model->path, blob.data, blob.size, NULL);
    SDL_free(pieces);
    SDL_free(vertices);
    mesh_detail_free(&build);
}

// --- Baked lighting ---------------------------------------------------------------------------------------------------

// The model that an object of the bake is, by its key. NULL : it's something else, whose vertices stay where they are.
static CompiledModel* find_baked_model(const CompiledScene* scene, uint32_t key, int* out_is_model)
{
    const SceneObject* objects;
    int count = 0;
    world_build_scene(scene->world, 0, &objects, &count);
    *out_is_model = 0;

    for (int i = 0; i < count; i++)
    {
        if (!objects[i].mesh && objects[i].model[0] && bake_key(objects[i].name) == key)
        {
            int model = find_model(objects[i].model);
            *out_is_model = 1;
            return model >= 0 && models[model].loaded ? &models[model] : NULL;
        }
    }

    return NULL;
}

// The same for one of its crowds : vegetation. NULL : the model isn't there any more, or it changed since.
static CompiledModel* find_crowd_model(const BakeCrowdLightmaps* crowd)
{
    for (int m = 0; m < model_count; m++)
    {
        if (models[m].loaded && bake_key(models[m].path) == crowd->key)
        {
            return models[m].data.vertex_count == crowd->vertex_count ? &models[m] : NULL;
        }
    }

    return NULL;
}

static void load_lighting(CompiledScene* scene)
{
    char relative[ASSET_PATH_SIZE];
    char path[PATH_SIZE];
    SDL_snprintf(relative, sizeof(relative), "%s", scene->path);
    char* dot = SDL_strrchr(relative, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SDL_strlcat(relative, ".bake", sizeof(relative));
    asset_absolute_path(relative, path, sizeof(path));

    if (!project->settings.use_baked_lighting || !SDL_GetPathInfo(path, NULL))
    {
        return;
    }

    scene->bake = bake_load(path);

    if (!scene->bake)
    {
        warn("the baked lighting of '%s' can't be read.", scene->path);
    }

    // Before the models are compiled : where they have lightmaps, all of their vertices matter.
    for (int i = 0; scene->bake && i < scene->bake->object_count; i++)
    {
        int is_model = 0;
        CompiledModel* model = scene->bake->objects[i].uvs ? find_baked_model(scene, scene->bake->objects[i].key, &is_model) : NULL;

        if (model && model->data.vertex_count == scene->bake->objects[i].vertex_count)
        {
            model->has_lightmap = 1;
        }
    }

    for (int i = 0; scene->bake && i < scene->bake->crowd_count; i++)
    {
        CompiledModel* model = scene->bake->crowds[i].uvs ? find_crowd_model(&scene->bake->crowds[i]) : NULL;

        if (model)
        {
            model->has_lightmap = 1;
        }
    }
}

static void add_crowds(const BakeResult* bake, Blob* blob, BakeCompiledHeader* header)
{
    BakeCompiledCrowd* crowds = SDL_calloc((size_t)SDL_max(1, bake->crowd_count), sizeof(BakeCompiledCrowd));

    for (int i = 0; i < bake->crowd_count; i++)
    {
        const BakeCrowdLightmaps* crowd = &bake->crowds[i];
        const CompiledModel* model = find_crowd_model(crowd);

        if (!model || !model->sources)
        {
            continue; // no vertex : it's nothing's
        }

        crowds[i].key = crowd->key;
        crowds[i].vertex_count = model->vertex_count;
        crowds[i].count = crowd->count;

        if (crowd->uvs)
        {
            float* uvs = reorder(model, crowd->uvs, sizeof(float) * 2);
            uint16_t* rects = reorder(model, crowd->rects, sizeof(uint16_t) * 4);
            crowds[i].uvs_offset = (uint32_t)blob_add(blob, uvs, sizeof(float) * 2 * (size_t)model->vertex_count);
            crowds[i].rects_offset = (uint32_t)blob_add(blob, rects, sizeof(uint16_t) * 4 * (size_t)model->vertex_count);
            crowds[i].lights_offset = (uint32_t)blob_add(blob, crowd->lights, sizeof(BakeCrowdLight) * (size_t)crowd->count);
            SDL_free(uvs);
            SDL_free(rects);
        }
    }

    header->crowd_count = bake->crowd_count;
    header->crowd_group_count = bake->crowd_group_count;
    header->crowds_offset = (uint32_t)blob_add(blob, crowds, sizeof(BakeCompiledCrowd) * (size_t)bake->crowd_count);
    header->crowd_groups_offset = (uint32_t)blob_add(blob, bake->crowd_groups, sizeof(BakeCrowdGroup) * (size_t)bake->crowd_group_count);
    SDL_free(crowds);
}

static int add_lighting(const CompiledScene* scene)
{
    char name[SCENE_PATH_SIZE + 32];
    const BakeResult* bake = scene->bake;

    if (!bake)
    {
        return 0;
    }

    Blob blob = { 0 };
    BakeCompiledHeader header;
    SDL_zero(header);
    blob_add(&blob, &header, sizeof(header));
    header.probes = bake->probes;
    header.probes.data = NULL;
    header.has_probes = bake->has_probes;
    header.probes_cover = bake->probes_cover;
    header.page_size = bake->page_size;
    header.page_count = bake->page_count;
    header.id = bake_id(bake);
    header.object_count = bake->object_count;
    header.has_sun = bake->has_sun;
    SDL_memcpy(header.sun_direction, bake->sun_direction, sizeof(header.sun_direction));
    header.has_culling = bake->has_culling;
    SDL_memcpy(header.culling_origin, bake->culling_origin, sizeof(header.culling_origin));
    header.culling_cell = bake->culling_cell;
    SDL_memcpy(header.culling_cells, bake->culling_cells, sizeof(header.culling_cells));
    header.culling_objects = bake->culling_objects;
    header.reflection_probe_count = bake->reflection_probe_count;

    BakeCompiledObject* objects = SDL_calloc((size_t)SDL_max(1, bake->object_count), sizeof(BakeCompiledObject));

    for (int i = 0; i < bake->object_count; i++)
    {
        const BakeObjectEntry* entry = &bake->objects[i];
        objects[i].key = entry->key;
        objects[i].vertex_count = entry->vertex_count;

        if (entry->uvs)
        {
            int is_model = 0;
            const CompiledModel* model = find_baked_model(scene, entry->key, &is_model);

            // The model changed since : its lightmap no longer fits it.
            if (is_model && (!model || !model->sources || model->data.vertex_count != entry->vertex_count))
            {
                continue;
            }

            // Its vertices were sorted by level of detail.
            float* uvs = model ? reorder(model, entry->uvs, sizeof(float) * 2) : NULL;
            uint16_t* rects = model && entry->rects ? reorder(model, entry->rects, sizeof(uint16_t) * 4) : NULL;
            int vertex_count = model ? model->vertex_count : entry->vertex_count;
            objects[i].vertex_count = vertex_count;
            objects[i].part_count = entry->part_count;
            objects[i].part_pages_offset = (uint32_t)blob_add(&blob, entry->part_pages, sizeof(int) * (size_t)entry->part_count);
            objects[i].uvs_offset = (uint32_t)blob_add(&blob, uvs ? uvs : entry->uvs, sizeof(float) * 2 * (size_t)vertex_count);

            if (entry->rects)
            {
                objects[i].rects_offset = (uint32_t)blob_add(&blob, rects ? rects : entry->rects, sizeof(uint16_t) * 4 * (size_t)vertex_count);
            }

            SDL_free(uvs);
            SDL_free(rects);
        }
    }

    header.objects_offset = (uint32_t)blob_add(&blob, objects, sizeof(BakeCompiledObject) * (size_t)bake->object_count);
    SDL_free(objects);

    add_crowds(bake, &blob, &header);

    if (bake->has_culling)
    {
        size_t cells = (size_t)bake->culling_cells[0] * (size_t)bake->culling_cells[1] * (size_t)bake->culling_cells[2];
        header.culling_offset = (uint32_t)blob_add(&blob, bake->culling_bits, cells * (size_t)((bake->culling_objects + 7) / 8));
    }

    BakeReflectionProbe* probes = SDL_malloc(sizeof(BakeReflectionProbe) * (size_t)SDL_max(1, bake->reflection_probe_count));

    for (int i = 0; i < bake->reflection_probe_count; i++)
    {
        const BakeReflectionProbe* probe = &bake->reflection_probes[i];
        size_t texels = (size_t)probe->width * (size_t)probe->height;
        float* rgb = SDL_malloc(sizeof(float) * 3 * SDL_max(1, texels));

        for (size_t t = 0; t < texels; t++)
        {
            for (int c = 0; c < 3; c++)
            {
                rgb[t * 3 + c] = half_to_float(probe->pixels[t * 4 + c]);
            }
        }

        EnvironmentData data;

        if (environment_build_pixels(rgb, probe->width, probe->height, &data))
        {
            SDL_snprintf(name, sizeof(name), "%s#probe%d", scene->path, i);
            add_environment(name, &data);
            environment_data_free(&data);
        }

        SDL_free(rgb);
        probes[i] = *probe;
        probes[i].pixels = NULL;
    }

    header.reflection_probes_offset = (uint32_t)blob_add(&blob, probes, sizeof(BakeReflectionProbe) * (size_t)bake->reflection_probe_count);
    SDL_free(probes);
    SDL_memcpy(blob.data, &header, sizeof(header));
    pak_writer_add(writer, PAK_LIGHTING, scene->path, blob.data, blob.size, NULL);

    size_t page_size = (size_t)bake->page_size * (size_t)bake->page_size * 8;

    for (int i = 0; i < bake->page_count; i++)
    {
        PakTexture* page = SDL_malloc(sizeof(PakTexture) + page_size);
        SDL_zerop(page);
        page->width = page->height = bake->page_size;
        page->format = GPU_FORMAT_RGBA16F;
        page->mip_count = 1;
        SDL_memcpy(page + 1, bake_page_pixels(bake, i), page_size);
        SDL_snprintf(name, sizeof(name), "%s#%d", scene->path, i);
        pak_writer_add(writer, PAK_LIGHTMAP, name, page, sizeof(PakTexture) + page_size, NULL);
    }

    BakeProbeVolume volume;

    if (bake_probe_volume(bake, &volume))
    {
        pak_writer_add(writer, PAK_PROBES, scene->path, SDL_memcpy(SDL_malloc(volume.size), volume.data, volume.size), volume.size, NULL);
    }

    return 1;
}

// --- HLODs ------------------------------------------------------------------------------------------------------------

typedef struct
{
    HlodScene* hlod;
    HlodProgress progress;
    SDL_AtomicInt is_done;
    HlodBuildResult result;
} HlodTask;

static int SDLCALL build_hlod(void* context)
{
    HlodTask* task = context;
    task->result = hlod_scene_build(task->hlod, &task->progress);
    SDL_SetAtomicInt(&task->is_done, 1);
    return 0;
}

// The ones next to the scene, once they're brought up to date : only what changed since is built again.
static int add_hlods(const CompiledScene* compiled)
{
    if (!compiled->scene->hlod.enabled || project->settings.render_path == RENDER_PATH_2D)
    {
        return 0;
    }

    HlodTask task;
    SDL_zero(task);
    task.hlod = hlod_scene_create(compiled->world, compiled->scene, compiled->path);
    SDL_Thread* thread = SDL_CreateThread(build_hlod, "hlods", &task);
    int shown = -5;

    while (!SDL_GetAtomicInt(&task.is_done))
    {
        int done = SDL_GetAtomicInt(&task.progress.done);
        int total = SDL_GetAtomicInt(&task.progress.total);

        int percent = total > 0 ? done * 100 / total : -1;

        if (percent / 5 != shown / 5) // a line each : not too many
        {
            progress(85, "HLODs of %s : %d proxies out of %d", compiled->path, done, total);
            shown = percent;
        }

        SDL_Delay(20);
    }

    SDL_WaitThread(thread, NULL);
    hlod_scene_free(task.hlod);

    char path[PATH_SIZE];
    char name[SCENE_PATH_SIZE + 32];
    hlod_scene_path(compiled->path, path, sizeof(path));

    if (task.result == HLOD_BUILD_FAILED || (task.result == HLOD_BUILD_DONE && !hlod_build_commit(path)))
    {
        warn("the HLODs of '%s' couldn't be built : it has none.", compiled->path);
        return 0;
    }

    HlodFile* file = hlod_file_open(path);

    if (!file)
    {
        warn("the HLODs of '%s' can't be read : it has none.", compiled->path);
        return 0;
    }

    const HlodHeader* header = hlod_file_header(file);
    size_t size = hlod_header_size(header);
    pak_writer_add(writer, PAK_HLOD, compiled->path, SDL_memcpy(SDL_malloc(size), header, size), size, NULL);

    for (int n = 0; n < header->node_count; n++)
    {
        HlodMesh* mesh = hlod_nodes(header)[n].kind == HLOD_NODE_PROXY ? hlod_file_read(file, n) : NULL;

        if (mesh)
        {
            SDL_snprintf(name, sizeof(name), "%s%%%d", compiled->path, n);
            pak_writer_add(writer, PAK_HLOD_PROXY, name, mesh, (size_t)hlod_nodes(header)[n].size, NULL);
        }
    }

    hlod_file_close(file);
    return 1;
}

static void add_scene(const CompiledScene* compiled)
{
    size_t tail = sizeof(Scene) - offsetof(Scene, count);
    PakScene stored;
    SDL_zero(stored);
    stored.object_count = compiled->object_count;
    stored.level_mesh_count = (int32_t)compiled->mesh_count;
    stored.has_lighting = add_lighting(compiled);
    stored.has_hlod = add_hlods(compiled);

    // The Scene's tail right after the header, whatever its alignment.
    Blob blob = { 0 };
    Scene* scene = compiled->scene;
    uint8_t* head = SDL_malloc(sizeof(stored) + tail);
    scene->count = compiled->object_count;
    scene->selected = -1;
    SDL_memcpy(head + sizeof(stored), &scene->count, tail);
    blob_add(&blob, head, sizeof(stored) + tail);
    stored.objects = blob_add(&blob, compiled->objects, sizeof(SceneObject) * (size_t)compiled->object_count);
    SDL_memcpy(blob.data, &stored, sizeof(stored));
    SDL_free(head);
    pak_writer_add(writer, PAK_SCENE, compiled->path, blob.data, blob.size, NULL);
}

// --- The game -----------------------------------------------------------------------------------------------------------

// The ones the renderer loads with this project's settings : not the editor's debug views, nor the 3D ones of a 2D game.
static SDL_EnumerationResult SDLCALL add_shader(void* user_data, const char* directory, const char* name)
{
    int* count = user_data;
    char path[1024];
    size_t size = 0;
    int is_debug = SDL_strncmp(name, "dbg_", 4) == 0 || SDL_strstr(name, "_debug_") != NULL;

    if (is_debug || (project->settings.render_path == RENDER_PATH_2D && SDL_strncmp(name, "sprite", 6) != 0))
    {
        return SDL_ENUM_CONTINUE;
    }

    SDL_snprintf(path, sizeof(path), "%s%s", directory, name);
    void* data = SDL_LoadFile(path, &size);

    if (data)
    {
        pak_writer_add(writer, PAK_SHADER, name, data, size, NULL);
        (*count)++;
    }

    return SDL_ENUM_CONTINUE;
}

// The build scripts' chance to change a scene, whether it's played or placed in another.
static void change_scene(void* context, const char* path, Scene* scene)
{
    const ScriptLibrary* library = scripts_library();
    (void)context;

    for (int i = 0; library && library->build_scripts[i]; i++)
    {
        if (library->build_scripts[i]->scene)
        {
            library->build_scripts[i]->scene(&script_build, path, scene);
        }
    }
}

// 0 : it can't be read. One that's already there isn't added again.
static int add_scene_file(const char* path)
{
    char absolute[PATH_SIZE];

    for (int s = 0; s < scene_count; s++)
    {
        if (SDL_strcmp(scenes[s].path, path) == 0)
        {
            return 1;
        }
    }

    if (scene_count == (int)SDL_arraysize(scenes))
    {
        warn("a game has no more than %d scenes : '%s' is left out.", scene_count, path);
        return 1;
    }

    CompiledScene* compiled = &scenes[scene_count];
    SDL_zerop(compiled);
    SDL_snprintf(compiled->path, sizeof(compiled->path), "%s", path);
    asset_absolute_path(path, absolute, sizeof(absolute));
    compiled->scene = SDL_calloc(1, sizeof(Scene));

    if (!scene_load(compiled->scene, absolute))
    {
        SDL_free(compiled->scene);
        return 0;
    }

    scene_count++;
    return 1;
}

// The project's, then those that their scripts refer to.
static int load_scenes(void)
{
    if (!add_scene_file(project->settings.startup_scene))
    {
        printf("Error: the project's startup scene '%s' can't be read.\n", project->settings.startup_scene);
        return 0;
    }

    for (int i = 0; i < project->build.scene_count; i++)
    {
        if (project->build.scenes[i][0] && !add_scene_file(project->build.scenes[i]))
        {
            warn("the scene '%s' can't be read : it's left out.", project->build.scenes[i]);
        }
    }

    for (int i = 0; i < added_file_count; i++)
    {
        const char* path = added_files[i].source;

        if (!added_files[i].destination[0] && asset_type_for_path(path) == ASSET_SCENE && !add_scene_file(path))
        {
            warn("the scene '%s' can't be read : it's left out.", path);
        }
    }

    const WorldBuildOptions options = { object_extent, change_scene, NULL };
    SceneObject object;

    for (int s = 0; s < scene_count; s++) // more come as it goes
    {
        change_scene(NULL, scenes[s].path, scenes[s].scene);
        scenes[s].world = world_build_create(scenes[s].scene, scenes[s].path, &options);

        for (int i = 0; i < world_build_count(scenes[s].world); i++)
        {
            world_build_object(scenes[s].world, i, &object);

            for (int k = 0; k < scene_object_script_count(&object); k++)
            {
                char path[SCENE_PATH_SIZE];
                int position = 0;

                for (const ScriptProperty* property; (property = script_next_asset(&object.scripts[k], &position, path)) != NULL; )
                {
                    if (property->asset == SCRIPT_ASSET_SCENE && !add_scene_file(path))
                    {
                        warn("the scene '%s' can't be read : it's left out.", path);
                    }
                }
            }
        }
    }

    return 1;
}

static void find_plant_models(const char* path)
{
    const Terrain* terrain = asset_get_terrain(path);

    for (int t = 0; terrain && t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        if (terrain->plant_types[t].model[0])
        {
            add_model_path(terrain->plant_types[t].model);
        }
    }
}

static void find_models(void)
{
    SceneObject object;

    for (int s = 0; s < scene_count; s++)
    {
        for (int i = 0; i < world_build_count(scenes[s].world); i++)
        {
            world_build_object(scenes[s].world, i, &object);

            if (object.model[0] && !object.mesh)
            {
                add_model_path(object.model);
            }
            else if (object.terrain[0] && !object.mesh)
            {
                find_plant_models(object.terrain);
            }

            for (int k = 0; k < scene_object_script_count(&object); k++)
            {
                char path[SCENE_PATH_SIZE];
                int position = 0;

                for (const ScriptProperty* property; (property = script_next_asset(&object.scripts[k], &position, path)) != NULL; )
                {
                    if (property->asset == SCRIPT_ASSET_MODEL)
                    {
                        add_model_path(path);
                    }
                    else if (property->asset == SCRIPT_ASSET_TERRAIN)
                    {
                        find_plant_models(path);
                    }
                }
            }
        }
    }

    for (int i = 0; i < added_file_count; i++)
    {
        if (!added_files[i].destination[0] && asset_type_for_path(added_files[i].source) == ASSET_MODEL)
        {
            add_model_path(added_files[i].source);
        }
        else if (!added_files[i].destination[0] && asset_type_for_path(added_files[i].source) == ASSET_TERRAIN)
        {
            find_plant_models(added_files[i].source);
        }
    }
}

static int copy_file(const char* from, const char* to)
{
    size_t size = 0;
    void* data = SDL_LoadFile(from, &size);
    int copied = data && SDL_SaveFile(to, data, size);
    SDL_free(data);

    if (!copied)
    {
        printf("Error: could not copy '%s' to '%s': %s\n", from, to, SDL_GetError());
    }

    return copied;
}

static int copy_program(const char* from, const char* folder)
{
    char to[PATH_SIZE + 80];
    SDL_snprintf(to, sizeof(to), "%s%s" EXECUTABLE_EXTENSION, folder, project->name);

    if (!copy_file(from, to))
    {
        return 0;
    }

#ifndef _WIN32
    char* arguments[] = { "chmod", "+x", to, NULL };
    SDL_Process* process = SDL_CreateProcess((const char* const*)arguments, false);
    SDL_WaitProcess(process, true, NULL);
    SDL_DestroyProcess(process);
#endif

    return 1;
}

// --- Scripts --------------------------------------------------------------------------------------------------------

static int add_file(const char* source, const char* destination)
{
    if (added_file_count == MAX_ADDED_FILES || !source[0] || SDL_strlen(source) >= ASSET_PATH_SIZE || SDL_strlen(destination) >= ASSET_PATH_SIZE)
    {
        warn("'%s' can't be added to the game.", source);
        return 0;
    }

    AddedFile* file = &added_files[added_file_count++];
    SDL_snprintf(file->source, sizeof(file->source), "%s", source);
    SDL_snprintf(file->destination, sizeof(file->destination), "%s", destination);
    return 1;
}

static int host_add_asset(const char* path)
{
    return add_file(path, "");
}

static int host_add_file(const char* source, const char* destination)
{
    const char* name = SDL_strrchr(source, '/');
    return add_file(source, destination && destination[0] ? destination : name ? name + 1 : source);
}

static int copy_added_files(const char* folder)
{
    for (int i = 0; i < added_file_count; i++)
    {
        const AddedFile* file = &added_files[i];
        char from[PATH_SIZE];
        char to[PATH_SIZE * 2];

        if (!file->destination[0])
        {
            continue;
        }

        SDL_snprintf(from, sizeof(from), "%s%s", project->root, file->source);
        SDL_snprintf(to, sizeof(to), "%s%s", folder, file->destination);
        char* end = SDL_strrchr(to, '/');
        *end = '\0';
        SDL_CreateDirectory(to);
        *end = '/';

        if (!copy_file(from, to))
        {
            return 0;
        }
    }

    return 1;
}

static void add_separator(char* folder, size_t size)
{
    for (char* c = folder; *c; c++)
    {
        *c = *c == '\\' ? '/' : *c;
    }

    if (folder[0] && folder[SDL_strlen(folder) - 1] != '/')
    {
        SDL_strlcat(folder, "/", size);
    }
}

// Compiles the scripts, for this program to know what they need, and lets the build scripts change what they want.
// `folder` : the game's.
static int prepare_scripts(char* folder, size_t folder_size)
{
    char library_path[1024];

    if (!scripts_compile(project, SCRIPT_LINK_DYNAMIC, library_path, sizeof(library_path)) || !scripts_open(library_path))
    {
        return 0;
    }

    ScriptHost host = { 0 };
    host.add_asset = host_add_asset;
    host.add_file = host_add_file;
    scripts_set_host(&host);

    ScriptBuild* build = &script_build;
    ProjectSettings* settings = &project->settings;
    SDL_zerop(build);
    build->project = project->root;
    SDL_snprintf(build->name, sizeof(build->name), "%s", project->name);
    SDL_snprintf(build->output, sizeof(build->output), "%s", folder);
    SDL_snprintf(build->startup_scene, sizeof(build->startup_scene), "%s", settings->startup_scene);
    build->scene_count = SDL_min(project->build.scene_count, SCRIPT_BUILD_MAX_SCENES);

    for (int i = 0; i < build->scene_count; i++)
    {
        SDL_snprintf(build->scenes[i], sizeof(build->scenes[i]), "%s", project->build.scenes[i]);
    }

    build->link = project->build.script_link;
    build->compress_textures = project->build.compress_textures;
    build->window_width = settings->window_width;
    build->window_height = settings->window_height;
    build->fullscreen = settings->fullscreen;
#ifdef DEBUG
    build->is_debug = 1;
#endif

    const ScriptBuildHooks* const* hooks = scripts_library()->build_scripts;

    for (int i = 0; hooks[i]; i++)
    {
        if (hooks[i]->before)
        {
            hooks[i]->before(build);
        }
    }

    SDL_snprintf(project->name, sizeof(project->name), "%s", build->name);
    SDL_snprintf(folder, folder_size, "%s", build->output);
    SDL_snprintf(settings->startup_scene, sizeof(settings->startup_scene), "%s", build->startup_scene);
    project->build.scene_count = SDL_clamp(build->scene_count, 0, PROJECT_MAX_BUILD_SCENES);

    for (int i = 0; i < project->build.scene_count; i++)
    {
        SDL_snprintf(project->build.scenes[i], sizeof(project->build.scenes[i]), "%s", build->scenes[i]);
    }

    project->build.script_link = build->link;
    project->build.compress_textures = build->compress_textures;
    settings->window_width = build->window_width;
    settings->window_height = build->window_height;
    settings->fullscreen = build->fullscreen;

    return 1;
}

static void finish_scripts(const char* folder, int succeeded)
{
    const ScriptLibrary* library = scripts_library();
    SDL_snprintf(script_build.output, sizeof(script_build.output), "%s", folder);

    for (int i = 0; library && library->build_scripts[i]; i++)
    {
        if (library->build_scripts[i]->after)
        {
            library->build_scripts[i]->after(&script_build, succeeded);
        }
    }

    scripts_close();
}

// The runtime, or the one linked for this project ; and its scripts, if they aren't in it.
static int copy_programs(const char* folder, int has_scripts)
{
    char from[1024];
    char library[PATH_SIZE + 32];
    int is_static = has_scripts && project->build.script_link == SCRIPT_LINK_STATIC;
    SDL_snprintf(library, sizeof(library), "%s" SCRIPT_LIBRARY_FILE_NAME, folder);

    if (is_static)
    {
        script_project_output(project, SCRIPT_LINK_STATIC, from, sizeof(from));
    }
    else
    {
        const char* base_path = SDL_GetBasePath();
        SDL_snprintf(from, sizeof(from), "%s" RUNTIME_NAME EXECUTABLE_EXTENSION, base_path ? base_path : "");
    }

    if (!copy_program(from, folder))
    {
        return 0;
    }

    if (!has_scripts || is_static)
    {
        SDL_RemovePath(library); // a previous build's
        return 1;
    }

    script_project_output(project, SCRIPT_LINK_DYNAMIC, from, sizeof(from));
    return copy_file(from, library);
}

static void compile_assets(void)
{
    progress(2, "Models");
    find_models();
    jobs_parallel_for(model_count, 1, load_models, NULL);

    for (int i = 0; i < model_count; i++)
    {
        if (models[i].loaded)
        {
            find_model_textures(&models[i]);
        }
        else
        {
            warn("the model '%s' can't be read.", models[i].path);
        }
    }

    for (int i = 0; i < scene_count; i++)
    {
        progress(8 + 12 * i / scene_count, "Scene %s", scenes[i].path);
        gather(&scenes[i]);
        load_lighting(&scenes[i]);
    }

    // As many at a time as there are threads, twice over : enough to keep them busy, not to hold them all in memory.
    int batch = SDL_max(1, jobs_thread_count() * 2);

    for (int i = 0; i < texture_count; i += batch)
    {
        int count = SDL_min(batch, texture_count - i);
        jobs_parallel_for(count, 1, compile_textures, &textures[i]);

        for (int t = i; t < i + count; t++)
        {
            if (textures[t].compiled)
            {
                split_texture(&textures[t]);
            }
            else
            {
                warn("the texture '%s' can't be read.", textures[t].name);
            }
        }
    }

    // What's left of them, which is loaded with the scenes : all together, after what isn't.
    for (int t = 0; t < texture_count; t++)
    {
        if (textures[t].compiled)
        {
            pak_writer_add(writer, textures[t].srgb ? PAK_TEXTURE_SRGB : PAK_TEXTURE, textures[t].name, textures[t].compiled, textures[t].compiled_size, NULL);
        }
    }

    progress(82, "Geometry");

    for (int i = 0; i < model_count; i++)
    {
        if (models[i].loaded)
        {
            add_model(&models[i]);
        }
    }

    for (int i = 0; i < scene_count; i++)
    {
        progress(88 + 8 * i / scene_count, "Lighting of %s", scenes[i].path);
        add_scene(&scenes[i]);
    }
}

static void release(void)
{
    for (int i = 0; i < model_count; i++)
    {
        SDL_free(models[i].textures);
        SDL_free(models[i].sources);

        if (models[i].loaded)
        {
            model_free(&models[i].data);
        }
    }

    for (int i = 0; i < scene_count; i++)
    {
        world_build_free(scenes[i].world);
        bake_free(scenes[i].bake);
        SDL_free(scenes[i].scene);
        SDL_free(scenes[i].objects);
        SDL_free(scenes[i].mesh_numbers);
    }

    SDL_free(models);
    SDL_free(textures);
    models = NULL;
    textures = NULL;
    model_count = model_capacity = texture_count = texture_capacity = scene_count = 0;
    asset_database_close();
}

static int compile_pack(const char* folder, const char* path, int has_scripts)
{
    char shaders[1024];
    int shader_count = 0;

    MIX_Init();
    asset_database_open(project);

    // Written next to the previous one, which it replaces only once it's complete.
    char temporary[PATH_SIZE + 64];
    SDL_snprintf(temporary, sizeof(temporary), "%s.tmp", path);

    int compiled = load_scenes() && (writer = pak_writer_open(temporary)) != NULL;

    if (compiled)
    {
        PakGame* game = SDL_calloc(1, sizeof(PakGame));
        SDL_snprintf(game->name, sizeof(game->name), "%s", project->name);
        SDL_snprintf(game->startup_scene, sizeof(game->startup_scene), "%s", project->settings.startup_scene);
        game->settings = project->settings;
        game->scripts = !has_scripts ? PAK_NO_SCRIPTS : project->build.script_link == SCRIPT_LINK_STATIC ? PAK_SCRIPTS_IN_PROGRAM : PAK_SCRIPTS_IN_LIBRARY;
        pak_writer_add(writer, PAK_GAME, "", game, sizeof(PakGame), NULL);

        const char* base_path = SDL_GetBasePath();
        SDL_snprintf(shaders, sizeof(shaders), "%sshaders", base_path ? base_path : "");
        SDL_EnumerateDirectory(shaders, add_shader, &shader_count);

        if (shader_count == 0)
        {
            warn("there are no compiled shaders in '%s' : the game won't start.", shaders);
        }

        compile_assets();
        progress(96, "Writing " PAK_FILE_NAME);
        compiled = pak_writer_close(writer) && SDL_RenamePath(temporary, path);
        writer = NULL;
    }

    release();
    MIX_Quit();

    return compiled && copy_programs(folder, has_scripts) && copy_added_files(folder);
}

int game_compile(const Project* source, const char* output, int link)
{
    Uint64 start = SDL_GetTicks();
    char folder[PATH_SIZE];
    char path[PATH_SIZE + 32];
    project = SDL_malloc(sizeof(Project));
    *project = *source;
    warning_count = 0;
    added_file_count = 0;
    SDL_SetAtomicInt(&textures_done, 0);

    if (link >= 0)
    {
        project->build.script_link = link;
    }

    // The folder : absolute, or in the project.
    const char* wanted = output && output[0] ? output : project->build.output;

    if (output && output[0])
    {
        SDL_snprintf(folder, sizeof(folder), "%s", output);
    }
    else if (wanted[0] == '/' || (wanted[0] && wanted[1] == ':'))
    {
        SDL_snprintf(folder, sizeof(folder), "%s", wanted);
    }
    else
    {
        SDL_snprintf(folder, sizeof(folder), "%s%s", project->root, wanted[0] ? wanted : "Build");
    }

    add_separator(folder, sizeof(folder));
    progress(0, "%s", project->name);

    int has_scripts = script_project_exists(project);
    int compiled = 1;

    if (has_scripts)
    {
        char program[1024];
        progress(1, "Scripts");
        compiled = prepare_scripts(folder, sizeof(folder));
        add_separator(folder, sizeof(folder));

        // Now rather than last : that's where there can be mistakes to fix.
        if (compiled && project->build.script_link == SCRIPT_LINK_STATIC)
        {
            progress(1, "The game's program");
            compiled = scripts_compile(project, SCRIPT_LINK_STATIC, program, sizeof(program));
        }
    }

    if (compiled && !SDL_CreateDirectory(folder))
    {
        printf("Error: could not create '%s': %s\n", folder, SDL_GetError());
        compiled = 0;
    }

    SDL_snprintf(path, sizeof(path), "%s" PAK_FILE_NAME, folder);
    compiled = compiled && compile_pack(folder, path, has_scripts);
    finish_scripts(folder, compiled);

    if (compiled)
    {
        printf("Program: %s%s" EXECUTABLE_EXTENSION "\n", folder, project->name); // build scripts may have changed both
    }

    SDL_free(project);
    project = NULL;

    if (!compiled)
    {
        printf("Error: the game couldn't be built.\n");
        return 0;
    }

    SDL_PathInfo info;
    SDL_zero(info);
    SDL_GetPathInfo(path, &info);
    progress(100, "Built '%s' in %.1f s : " PAK_FILE_NAME " takes %.1f MB, %d warning(s).", folder, (double)(SDL_GetTicks() - start) / 1000.0,
        (double)info.size / (1024.0 * 1024.0), warning_count);

    return 1;
}
