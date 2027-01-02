#include "assets/pak.h"

#include <lz4.h>
#include <stddef.h>
#include <stdio.h>

#include "assets/pak_internal.h"
#include "jobs/jobs.h"
#include "renderer/gpu.h"
#include "scene/scene_animation.h"
#include "scene/scene_hlod.h"
#include "scene/scene_lighting.h"
#include "scene/scene_render.h"
#include "terrain/terrain.h"
#include "tiled/tiled_map_internal.h"
#include "debug.h"

#define PAK_VERSION 5
#define BATCH_SIZE (64ull << 20) // read at once
#define MAX_GAP (1ull << 20)     // of the file, read for nothing rather than skipped

typedef struct
{
    Texture* texture;
    int width;
    int height;
} Sprite;

typedef struct
{
    PakModel* model; // its blob
    ModelAsset asset;
} Model;

#define NOT_LOOKED_FOR -2

PakState pak;

static PakGame* game;
static PakGroup* scene_group;            // what's loaded for as long as the scene is
static int* level_meshes;                // its meshes' entries, by handle - 1 ; -1 : none ; or NOT_LOOKED_FOR
static int level_mesh_count;

uint64_t pak_key(PakKind kind, const char* name)
{
    uint64_t hash = assets_hash(name) ^ ((uint64_t)kind + 1) * 0x9E3779B97F4A7C15ull;
    return hash ? hash : 1; // 0 : none
}

uint64_t pak_level_key(uint64_t key, int piece, int level)
{
    uint64_t hash = (key ^ ((uint64_t)piece << 8 | (uint64_t)level) + 1) * 0xBF58476D1CE4E5B9ull;
    hash ^= hash >> 31;
    return hash ? hash : 1;
}

uint32_t pak_layout(void)
{
    const size_t sizes[] = {
        PAK_VERSION, sizeof(void*), sizeof(PakGame), sizeof(PakEntry), sizeof(PakTexture), sizeof(PakModel), sizeof(PakPiece), sizeof(DetailPart), sizeof(DetailPiece), sizeof(PakLevelMesh), sizeof(PakScene),
        sizeof(PakWorld), sizeof(WorldCell), hlod_layout(),
        sizeof(ProjectSettings), sizeof(Render3DQuality), sizeof(Render3DLook), sizeof(Render2DSettings), sizeof(Scene), sizeof(SceneObject),
        sizeof(EnvironmentData), sizeof(MaterialAsset), sizeof(PhysicsMaterial), sizeof(struct TiledMap), sizeof(PbrMaterial), sizeof(ModelSubmesh),
        sizeof(LevelMeshPart), sizeof(MeshVertex), sizeof(VertexSkin), sizeof(AnimNode), sizeof(AnimJoint), sizeof(AnimClip), sizeof(AnimTrack),
        sizeof(BakeCompiledHeader), sizeof(BakeCompiledObject), sizeof(BakeCompiledCrowd), sizeof(BakeCrowdGroup), sizeof(BakeCrowdLight), sizeof(BakeReflectionProbe), impostor_layout(), GPU_FORMAT_BC5
    };
    uint32_t hash = 2166136261u;

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        hash = (hash ^ (uint32_t)sizes[i]) * 16777619u;
    }

    return hash;
}

// --- Reading ------------------------------------------------------------------------------------------------

int pak_find_entry(uint64_t key)
{
    int low = 0;
    int high = pak.entry_count - 1;

    while (low <= high)
    {
        int middle = (low + high) / 2;

        if (pak.entries[middle].key == key)
        {
            return middle;
        }

        if (pak.entries[middle].key < key)
        {
            low = middle + 1;
        }
        else
        {
            high = middle - 1;
        }
    }

    return -1;
}

int pak_read_at(SDL_IOStream* file, uint64_t offset, void* out, uint64_t size)
{
    uint8_t* bytes = out;

    if (SDL_SeekIO(file, (Sint64)offset, SDL_IO_SEEK_SET) < 0)
    {
        return 0;
    }

    while (size > 0)
    {
        size_t read = SDL_ReadIO(file, bytes, (size_t)size);

        if (read == 0)
        {
            return 0;
        }

        bytes += read;
        size -= read;
    }

    return 1;
}

int pak_unpack(const PakEntry* entry, const void* packed, void* out)
{
    if (entry->packed_size == entry->size)
    {
        SDL_memcpy(out, packed, (size_t)entry->size);
        return 1;
    }

    return LZ4_decompress_safe(packed, out, (int)entry->packed_size, (int)entry->size) == (int)entry->size;
}

// One entry, alone. SDL_free() it ; NULL on failure.
void* pak_read_entry(int index)
{
    if (index < 0)
    {
        return NULL;
    }

    const PakEntry* entry = &pak.entries[index];
    void* data = SDL_malloc((size_t)SDL_max(1, entry->size));

    if (entry->packed_size == entry->size)
    {
        if (data && pak_read_at(pak.file, entry->offset, data, entry->size))
        {
            return data;
        }
    }
    else
    {
        void* packed = SDL_malloc((size_t)entry->packed_size);
        int read = data && packed && pak_read_at(pak.file, entry->offset, packed, entry->packed_size) && pak_unpack(entry, packed, data);
        SDL_free(packed);

        if (read)
        {
            return data;
        }
    }

    SDL_free(data);
    return NULL;
}

// --- From an entry's data to what the engine uses -------------------------------------------------------------

// A pointer that was stored as an offset.
#define RELOCATE(pointer, base) ((pointer) = (void*)((uint8_t*)(base) + (uintptr_t)(pointer)))

static Texture* create_texture(const PakTexture* source)
{
    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = SDL_max(1, source->width >> source->first_mip);
    desc.height = SDL_max(1, source->height >> source->first_mip);
    desc.mip_count = source->mip_count - source->first_mip;
    desc.format = (GpuFormat)source->format;
    desc.usage = GPU_USAGE_SAMPLED;

    if (!gpu_format_supported(desc.format))
    {
        printf("The GPU can't sample this game's compressed textures.\n");
        return NULL;
    }

    const uint8_t* level = (const uint8_t*)(source + 1);

    for (int m = 0; m < desc.mip_count; m++)
    {
        desc.mips[m] = level;
        level += gpu_format_level_size(desc.format, SDL_max(1, desc.width >> m), SDL_max(1, desc.height >> m));
    }

    return gpu_create_texture(&desc);
}

// The same, whose finer levels come when they're needed.
static Texture* create_streamed_texture(uint64_t key, const PakTexture* source)
{
    AssetStreamingLevel levels[ASSET_STREAMING_MAX_LEVELS];
    Texture* texture = create_texture(source);
    int is_whole = texture && source->first_mip <= ASSET_STREAMING_MAX_LEVELS;
    SDL_zeroa(levels);

    for (int l = 0; is_whole && l < source->first_mip; l++)
    {
        levels[l].part = pak_find_entry(pak_level_key(key, 0, l));
        levels[l].size = levels[l].part >= 0 ? (uint32_t)pak.entries[levels[l].part].size : 0;
        is_whole = levels[l].part >= 0;
    }

    if (is_whole && source->first_mip > 0)
    {
        asset_streaming_add_texture(texture, (GpuFormat)source->format, source->width, source->height, source->first_mip, levels, pak_level_source());
    }

    return texture;
}

static Environment* create_environment(EnvironmentData* data)
{
    Environment* environment = SDL_malloc(sizeof(Environment));
    RELOCATE(data->panorama, data);

    for (int m = 0; m < data->prefiltered_mips; m++)
    {
        RELOCATE(data->prefiltered[m], data);
    }

    if (!environment || !environment_create(data, environment))
    {
        SDL_free(environment);
        return NULL;
    }

    return environment;
}

static void* entry_value(int index);

static Texture* texture_by_key(uint64_t key)
{
    return key ? entry_value(pak_find_entry(key)) : NULL;
}

static void relocate_detail(MeshDetail* detail, void* blob)
{
    RELOCATE(detail->parts, blob);
    RELOCATE(detail->clusters, blob);
    RELOCATE(detail->pieces, blob);
}

static void destroy_pieces(const MeshDetail* detail)
{
    for (int i = 0; i < detail->piece_count; i++)
    {
        asset_streaming_remove(detail->pieces[i].asset);

        if (detail->pieces[i].mesh)
        {
            destroy_mesh(detail->pieces[i].mesh);
        }
    }
}

// A model's meshes, with the levels that are always there ; the others come when they're needed.
static int create_pieces(uint64_t key, PakModel* blob)
{
    DetailPiece* pieces = (DetailPiece*)((uint8_t*)blob + (uintptr_t)blob->detail.pieces);
    const PakPiece* stored = (const PakPiece*)((uint8_t*)blob + blob->pieces);

    for (int i = 0; i < blob->detail.piece_count; i++)
    {
        const PakPiece* from = &stored[i];
        AssetStreamingLevel levels[MESH_DETAIL_MAX_LEVELS];
        int has_levels = from->base > 0;
        pieces[i].mesh = create_mesh((const MeshVertex*)((uint8_t*)blob + from->vertices), from->vertex_counts[from->base],
            (const uint32_t*)((uint8_t*)blob + from->indices), from->index_counts[from->base]);

        if (!pieces[i].mesh)
        {
            return 0;
        }

        for (int l = 0; l < from->base; l++)
        {
            levels[l].part = pak_find_entry(pak_level_key(key, i, l));
            levels[l].size = levels[l].part >= 0 ? (uint32_t)pak.entries[levels[l].part].size : 0;
            levels[l].vertex_count = from->vertex_counts[l];
            levels[l].index_count = from->index_counts[l];
            has_levels &= levels[l].part >= 0;
        }

        pieces[i].asset = has_levels ? asset_streaming_add_mesh(pieces[i].mesh, from->vertex_counts[from->base], from->index_counts[from->base],
            from->base, levels, pak_level_source()) : -1;

        // Its finer levels are missing, and nothing would know.
        if (from->base > 0 && pieces[i].asset < 0)
        {
            return 0;
        }
    }

    return 1;
}

// Takes `blob`.
static Model* create_model(uint64_t key, PakModel* blob)
{
    if (!pak.is_headless && !create_pieces(key, blob))
    {
        relocate_detail(&blob->detail, blob);
        destroy_pieces(&blob->detail);
        SDL_free(blob);
        return NULL;
    }

    // The geometry is the GPU's now.
    PakModel* kept = SDL_realloc(blob, blob->kept_size);
    blob = kept ? kept : blob;

    Model* model = SDL_malloc(sizeof(Model));
    ModelAsset* asset = &model->asset;
    model->model = blob;
    *asset = blob->asset;
    relocate_detail(&blob->detail, blob);
    asset->detail = &blob->detail;
    asset->mesh = blob->detail.piece_count > 0 ? blob->detail.pieces[0].mesh : NULL;
    RELOCATE(asset->submeshes, blob);
    RELOCATE(asset->materials, blob);

    PbrMaterial* materials = (PbrMaterial*)asset->materials;
    const uint64_t* textures = (const uint64_t*)((uint8_t*)blob + blob->texture_keys);

    for (int i = 0; i < asset->material_count; i++, textures += PAK_MATERIAL_TEXTURES)
    {
        materials[i].base_color_texture = texture_by_key(textures[0]);
        materials[i].emissive_texture = texture_by_key(textures[1]);
        materials[i].normal_texture = texture_by_key(textures[2]);
        materials[i].metallic_roughness_texture = texture_by_key(textures[3]);
        materials[i].occlusion_texture = texture_by_key(textures[4]);
    }

    if (blob->rig.node_count > 0)
    {
        AnimRig* rig = &blob->rig;
        RELOCATE(rig->nodes, blob);
        RELOCATE(rig->joints, blob);
        RELOCATE(rig->clips, blob);

        for (int c = 0; c < rig->clip_count; c++)
        {
            AnimClip* clip = &rig->clips[c];
            RELOCATE(clip->samples, blob);
            RELOCATE(clip->constants, blob);
            RELOCATE(clip->tracks, blob);
            RELOCATE(clip->constant_tracks, blob);
        }

        asset->rig = rig;
        asset->vertices = (const MeshVertex*)((uint8_t*)blob + blob->vertices);
        asset->skins = (const VertexSkin*)((uint8_t*)blob + blob->skins);
        asset->skins_buffer = asset->mesh ? gpu_create_buffer(asset->skins, sizeof(VertexSkin) * (size_t)asset->vertex_count) : NULL;
    }

    return model;
}

// Takes `blob`.
static PakLevelMesh* create_level_mesh(PakLevelMesh* blob)
{
    Mesh* mesh = blob->index_count > 0 && !pak.is_headless ? create_mesh((const MeshVertex*)((uint8_t*)blob + blob->vertices), blob->level.vertex_count,
        (const uint32_t*)((uint8_t*)blob + blob->indices), blob->index_count) : NULL;
    PakLevelMesh* kept = SDL_realloc(blob, blob->kept_size);
    blob = kept ? kept : blob;
    blob->level.mesh = mesh;
    relocate_detail(&blob->detail, blob);

    if (blob->detail.piece_count > 0)
    {
        blob->detail.pieces[0].mesh = mesh;
        blob->level.detail = &blob->detail;
    }

    RELOCATE(blob->level.parts, blob);

    for (int p = 0; p < blob->level.part_count; p++)
    {
        RELOCATE(((LevelMeshPart*)blob->level.parts)[p].material, blob);
    }

    return blob;
}

// Takes `blob`.
static TiledMap* create_tilemap(TiledMap* blob)
{
    TiledMap* map = SDL_malloc(sizeof(struct TiledMap));
    *map = *blob;
    map->storage = blob;

    for (int layer = 0; layer < map->layer_count; layer++)
    {
        RELOCATE(map->layers[layer].tiles, blob);
    }

    return map;
}

// Kinds whose data is only needed until they're on the GPU.
int pak_is_transient(uint32_t kind)
{
    return kind == PAK_TEXTURE || kind == PAK_TEXTURE_SRGB || kind == PAK_SPRITE || kind == PAK_ENVIRONMENT || kind == PAK_IMPOSTOR;
}

int pak_is_skipped(uint32_t kind)
{
    return pak.is_headless && (pak_is_transient(kind) || kind == PAK_AUDIO);
}

// Takes `data`, unless the kind is transient. NULL on failure.
static void* create_value(const PakEntry* entry, void* data)
{
    switch (entry->kind)
    {
    case PAK_TEXTURE:
    case PAK_TEXTURE_SRGB:
        return create_streamed_texture(entry->key, data);

    case PAK_SPRITE:
    {
        Sprite* sprite = SDL_malloc(sizeof(Sprite));
        sprite->texture = create_texture(data);
        sprite->width = ((const PakTexture*)data)->width;
        sprite->height = ((const PakTexture*)data)->height;
        return sprite;
    }

    case PAK_ENVIRONMENT:
        return create_environment(data);

    case PAK_IMPOSTOR:
        return impostor_create(data, (size_t)entry->size);

    case PAK_MODEL:
        return create_model(entry->key, data);

    case PAK_LEVEL_MESH:
        return create_level_mesh(data);

    case PAK_TILEMAP:
        return create_tilemap(data);

    case PAK_TERRAIN:
    {
        Terrain* terrain = terrain_deserialize(data, (size_t)entry->size);
        SDL_free(data);
        return terrain;
    }

    case PAK_AUDIO:
        return entry->info[0] == PAK_AUDIO_PCM16 ? audio_create_pcm16(data, (size_t)entry->size, (int)entry->info[1], (int)entry->info[2]) :
            audio_load_memory(data, (size_t)entry->size);

    default:
        return data; // ready as it is
    }
}

static void release_value(const PakEntry* entry, void* value)
{
    if (!value)
    {
        return;
    }

    switch (entry->kind)
    {
    case PAK_TEXTURE:
    case PAK_TEXTURE_SRGB:
        asset_streaming_remove(asset_streaming_find_texture(value));
        destroy_texture(value);
        break;

    case PAK_SPRITE:
        if (((Sprite*)value)->texture)
        {
            destroy_texture(((Sprite*)value)->texture);
        }

        SDL_free(value);
        break;

    case PAK_ENVIRONMENT:
        environment_destroy(value);
        SDL_free(value);
        break;

    case PAK_IMPOSTOR:
        impostor_destroy(value);
        break;

    case PAK_MODEL:
    {
        Model* model = value;

        if (model->asset.mesh)
        {
            destroy_pieces(model->asset.detail);
            gpu_destroy_buffer(model->asset.skins_buffer);
        }

        SDL_free(model->model);
        SDL_free(model);
        break;
    }

    case PAK_LEVEL_MESH:
        if (((PakLevelMesh*)value)->level.mesh)
        {
            destroy_mesh(((PakLevelMesh*)value)->level.mesh);
        }

        SDL_free(value);
        break;

    case PAK_TILEMAP:
        tiled_map_destroy(value);
        break;

    case PAK_TERRAIN:
        terrain_destroy(value);
        break;

    case PAK_AUDIO:
        audio_destroy_clip(value);
        break;

    default:
        SDL_free(value);
        break;
    }
}

void pak_finish_entry(int index, void* data)
{
    const PakEntry* entry = &pak.entries[index];
    PakSlot* slot = &pak.slots[index];
    slot->value = data ? create_value(entry, data) : NULL;
    slot->state = slot->value ? SLOT_LOADED : SLOT_FAILED;

    if (pak_is_transient(entry->kind))
    {
        SDL_free(data);
    }
}

void pak_empty_slot(int index)
{
    release_value(&pak.entries[index], pak.slots[index].value);
    pak.slots[index].value = NULL;
    pak.slots[index].state = SLOT_EMPTY;
}

// --- Loading many entries ---------------------------------------------------------------------------------------

typedef struct
{
    const int* indices;
    const uint8_t* packed;  // the batch, as read
    uint64_t packed_offset; // where it starts in the file
    void** data;            // per entry : unpacked ; NULL on failure
} UnpackJob;

static void unpack_entries(void* context, int begin, int end)
{
    UnpackJob* job = context;

    for (int i = begin; i < end; i++)
    {
        const PakEntry* entry = &pak.entries[job->indices[i]];
        const uint8_t* packed = job->packed + (entry->offset - job->packed_offset);

        // Straight from the batch to the GPU.
        if (pak_is_transient(entry->kind) && entry->packed_size == entry->size)
        {
            job->data[i] = (void*)packed;
            continue;
        }

        job->data[i] = SDL_malloc((size_t)SDL_max(1, entry->size));

        if (job->data[i] && !pak_unpack(entry, packed, job->data[i]))
        {
            SDL_free(job->data[i]);
            job->data[i] = NULL;
        }
    }
}

// Textures first, for the models that use them ; then in the file's order.
int SDLCALL pak_compare_loads(const void* a, const void* b)
{
    const PakEntry* x = &pak.entries[*(const int*)a];
    const PakEntry* y = &pak.entries[*(const int*)b];
    int late_x = !pak_is_transient(x->kind);
    int late_y = !pak_is_transient(y->kind);

    if (late_x != late_y)
    {
        return late_x - late_y;
    }

    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

void pak_load_entries(int* indices, int count)
{
    uint8_t* packed = NULL;
    uint64_t packed_capacity = 0;
    void** data = SDL_malloc(sizeof(void*) * (size_t)SDL_max(1, count));
    SDL_qsort(indices, (size_t)count, sizeof(int), pak_compare_loads);

    for (int begin = 0; begin < count;)
    {
        const PakEntry* first = &pak.entries[indices[begin]];
        uint64_t span_end = first->offset + first->packed_size;
        int end = begin + 1;

        for (; end < count; end++)
        {
            const PakEntry* next = &pak.entries[indices[end]];

            if (next->offset < span_end || next->offset - span_end > MAX_GAP || next->offset + next->packed_size - first->offset > BATCH_SIZE)
            {
                break;
            }

            span_end = next->offset + next->packed_size;
        }

        uint64_t size = span_end - first->offset;

        if (size > packed_capacity)
        {
            SDL_free(packed);
            packed_capacity = size;
            packed = SDL_malloc((size_t)size);
        }

        int read = packed && pak_read_at(pak.file, first->offset, packed, size);

        if (read)
        {
            UnpackJob job = { indices + begin, packed, first->offset, data };
            jobs_parallel_for(end - begin, 1, unpack_entries, &job);
        }
        else
        {
            printf("Could not read the game's pack: %s\n", SDL_GetError());
        }

        for (int i = begin; i < end; i++)
        {
            const PakEntry* entry = &pak.entries[indices[i]];
            void* unpacked = read ? data[i - begin] : NULL;
            void* value = unpacked ? create_value(entry, unpacked) : NULL;
            pak.slots[indices[i]].value = value;
            pak.slots[indices[i]].state = value ? SLOT_LOADED : SLOT_FAILED;

            if (pak_is_transient(entry->kind) && entry->packed_size != entry->size)
            {
                SDL_free(unpacked);
            }
        }

        begin = end;
    }

    SDL_free(packed);
    SDL_free(data);
}

static void* entry_value(int index)
{
    if (index < 0 || pak_is_skipped(pak.entries[index].kind))
    {
        return NULL;
    }

    PakSlot* slot = &pak.slots[index];

    // Everything a scene needs is loaded with it : only what a game asks for by itself gets here.
    if (slot->state == SLOT_EMPTY)
    {
        pak_demand(index);
    }

    slot->unused_since = SDL_GetTicks();
    return slot->value;
}

static void* find(PakKind kind, const char* name)
{
    return entry_value(pak_find_entry(pak_key(kind, name)));
}

// --- The engine's asset source ------------------------------------------------------------------------------------

static const ModelAsset* pak_model(const char* path)
{
    const Model* model = find(PAK_MODEL, path);
    return model ? &model->asset : NULL;
}

static const LevelMesh* pak_level_mesh(uint32_t handle)
{
    if (handle == 0 || handle > (uint32_t)level_mesh_count)
    {
        return NULL;
    }

    // A large world has many, most of which are never looked for.
    if (level_meshes[handle - 1] == NOT_LOOKED_FOR)
    {
        char name[SCENE_PATH_SIZE + 16];
        SDL_snprintf(name, sizeof(name), "%s#%u", pak.scene, handle);
        level_meshes[handle - 1] = pak_find_entry(pak_key(PAK_LEVEL_MESH, name));
    }

    const PakLevelMesh* mesh = entry_value(level_meshes[handle - 1]);
    return mesh ? &mesh->level : NULL;
}

static Texture* pak_texture(const char* path, int srgb)
{
    return find(srgb ? PAK_TEXTURE_SRGB : PAK_TEXTURE, path);
}

static Texture* pak_sprite(const char* path, int* out_width, int* out_height)
{
    const Sprite* sprite = find(PAK_SPRITE, path);

    if (!sprite)
    {
        return NULL;
    }

    if (out_width)
    {
        *out_width = sprite->width;
    }

    if (out_height)
    {
        *out_height = sprite->height;
    }

    return sprite->texture;
}

static const Environment* pak_environment(const char* path)
{
    return find(PAK_ENVIRONMENT, path);
}

// Computed for the scene's sun, which nothing moves.
static const Environment* pak_sky(const float sun_direction[3])
{
    char name[SCENE_PATH_SIZE + 16];
    (void)sun_direction;
    SDL_snprintf(name, sizeof(name), "%s#sky", pak.scene);
    return find(PAK_ENVIRONMENT, name);
}

static const MaterialAsset* pak_material(const char* path)
{
    return find(PAK_MATERIAL, path);
}

static const PhysicsMaterial* pak_physics_material(const char* path)
{
    return find(PAK_PHYSICS_MATERIAL, path);
}

static const TiledMap* pak_tilemap(const char* path)
{
    return find(PAK_TILEMAP, path);
}

static Terrain* pak_terrain(const char* path)
{
    return find(PAK_TERRAIN, path);
}

static const Impostor* pak_impostor(const char* path)
{
    return find(PAK_IMPOSTOR, path);
}

static AudioClip* pak_audio(const char* path)
{
    return find(PAK_AUDIO, path);
}

static void* pak_collision(const char* model, uint32_t mesh, CollisionKind kind)
{
    PakKind entry_kind = kind == COLLISION_HULL ? PAK_COLLISION_HULL : PAK_COLLISION_MESH;

    if (mesh)
    {
        char name[SCENE_PATH_SIZE + 16];
        SDL_snprintf(name, sizeof(name), "%s#%u", pak.scene, mesh);
        return find(entry_kind, name);
    }

    return find(entry_kind, model);
}

// The pack's, kept with the rest of the scene.
static void pak_release_collision(void* data, CollisionKind kind)
{
    (void)data;
    (void)kind;
}

static const AssetSource source = {
    pak_model,
    pak_level_mesh,
    pak_texture,
    pak_sprite,
    pak_environment,
    pak_sky,
    pak_material,
    pak_physics_material,
    pak_tilemap,
    pak_terrain,
    pak_impostor,
    pak_audio,
    pak_collision,
    pak_release_collision
};

static void* load_shader(const char* file_name, size_t* out_size)
{
    int index = pak_find_entry(pak_key(PAK_SHADER, file_name));
    *out_size = index >= 0 ? (size_t)pak.entries[index].size : 0;
    return pak_read_entry(index);
}

// --- Games and scenes ------------------------------------------------------------------------------------------

const PakGame* pak_open(const char* path)
{
    PakHeader header;
    SDL_snprintf(pak.path, sizeof(pak.path), "%s", path);
    pak.file = SDL_IOFromFile(path, "rb");

    if (!pak.file)
    {
        printf("Could not open '%s': %s\n", path, SDL_GetError());
        return NULL;
    }

    if (!pak_read_at(pak.file, 0, &header, sizeof(header)) || SDL_memcmp(header.magic, PAK_MAGIC, sizeof(header.magic)) != 0 || header.layout != pak_layout())
    {
        printf("'%s' isn't a pack, or was made by another version of the engine.\n", path);
        pak_close();
        return NULL;
    }

    pak.entry_count = (int)header.entry_count;
    pak.entries = SDL_malloc(sizeof(PakEntry) * (size_t)SDL_max(1, pak.entry_count));
    pak.links = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, header.link_count));
    pak.slots = SDL_calloc((size_t)SDL_max(1, pak.entry_count), sizeof(PakSlot));

    if (pak.entries && pak.links && pak.slots && pak_read_at(pak.file, header.toc_offset, pak.entries, sizeof(PakEntry) * (uint64_t)pak.entry_count) &&
        pak_read_at(pak.file, header.links_offset, pak.links, sizeof(uint32_t) * header.link_count) && pak_stream_open())
    {
        game = pak_read_entry(pak_find_entry(pak_key(PAK_GAME, "")));
    }

    if (!game)
    {
        printf("'%s' is damaged.\n", path);
        pak_close();
        return NULL;
    }

    assets_set_source(&source);
    renderer_set_shader_loader(load_shader);
    DEBUG_LOG("[pak] \"%s\" : %d entries\n", game->name, pak.entry_count);

    return game;
}

void pak_close(void)
{
    if (pak.slots)
    {
        pak_close_world();
        pak_group_free(scene_group);
        pak_unpin_all();
        pak_release_unused(1);
        asset_streaming_shutdown();
    }

    pak_stream_close();

    if (pak.file)
    {
        SDL_CloseIO(pak.file);
    }

    SDL_free(pak.entries);
    SDL_free(pak.links);
    SDL_free(pak.slots);
    SDL_free(game);
    SDL_free(level_meshes);
    SDL_zero(pak);
    game = NULL;
    scene_group = NULL;
    level_meshes = NULL;
    level_mesh_count = 0;
    assets_set_source(NULL);
    renderer_set_shader_loader(NULL);
}

void pak_set_headless(int headless)
{
    pak.is_headless = headless;
}

// The scene's baked lighting, given to scene_lighting.h, which releases it.
static void load_lighting(void)
{
    int index = pak_find_entry(pak_key(PAK_LIGHTING, pak.scene));
    SceneLighting lighting;
    SDL_zero(lighting);
    lighting.bake = index >= 0 ? bake_from_compiled(pak_read_entry(index), (size_t)pak.entries[index].size) : NULL;

    if (!lighting.bake)
    {
        return;
    }

    char name[SCENE_PATH_SIZE + 32];
    int page_count = bake_page_count(lighting.bake);
    lighting.pages = SDL_calloc((size_t)SDL_max(1, page_count), sizeof(Texture*));

    for (int i = 0; i < page_count; i++)
    {
        SDL_snprintf(name, sizeof(name), "%s#%d", pak.scene, i);
        PakTexture* page = pak_read_entry(pak_find_entry(pak_key(PAK_LIGHTMAP, name)));
        lighting.pages[i] = page ? create_texture(page) : NULL;
        SDL_free(page);
    }

    int probes = pak_find_entry(pak_key(PAK_PROBES, pak.scene));

    if (probes >= 0)
    {
        void* data = pak_read_entry(probes);
        lighting.probes = data ? gpu_create_buffer(data, (size_t)pak.entries[probes].size) : NULL;
        SDL_free(data);
    }

    int reflection_count = bake_reflection_probe_count(lighting.bake);
    lighting.reflections = SDL_calloc((size_t)SDL_max(1, reflection_count), sizeof(Environment));

    for (int i = 0; i < reflection_count; i++)
    {
        SDL_snprintf(name, sizeof(name), "%s#probe%d", pak.scene, i);
        void* data = pak_read_entry(pak_find_entry(pak_key(PAK_ENVIRONMENT, name)));
        Environment* environment = data ? create_environment(data) : NULL;

        if (environment)
        {
            lighting.reflections[i] = *environment;
        }

        SDL_free(environment);
        SDL_free(data);
    }

    scene_lighting_set(&lighting);
}

// Where the scene's proxies are read from : a file handle of their own, as it's from another thread.
typedef struct
{
    SDL_IOStream* file;
    int* entries;            // per node, -1 : none
} HlodReader;

static HlodMesh* read_proxy(void* context, int node)
{
    const HlodReader* reader = context;
    const PakEntry* entry = reader->entries[node] >= 0 ? &pak.entries[reader->entries[node]] : NULL;
    void* packed = entry ? SDL_malloc((size_t)entry->packed_size) : NULL;
    void* data = entry ? SDL_malloc((size_t)entry->size) : NULL;

    if (!packed || !data || !pak_read_at(reader->file, entry->offset, packed, entry->packed_size) || !pak_unpack(entry, packed, data))
    {
        SDL_free(data);
        data = NULL;
    }

    SDL_free(packed);
    return data;
}

static void close_proxies(void* context)
{
    HlodReader* reader = context;
    SDL_CloseIO(reader->file);
    SDL_free(reader->entries);
    SDL_free(reader);
}

static void load_hlods(void)
{
    int entry = pak_find_entry(pak_key(PAK_HLOD, pak.scene));
    HlodHeader* header = pak_read_entry(entry);

    if (!header || !hlod_header_valid(header, (size_t)pak.entries[entry].size))
    {
        SDL_free(header);
        return;
    }

    HlodReader* reader = SDL_calloc(1, sizeof(HlodReader));
    reader->file = SDL_IOFromFile(pak.path, "rb");
    reader->entries = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, header->node_count));

    for (int n = 0; n < header->node_count; n++)
    {
        char name[SCENE_PATH_SIZE + 32];
        SDL_snprintf(name, sizeof(name), "%s%%%d", pak.scene, n);
        reader->entries[n] = hlod_nodes(header)[n].kind == HLOD_NODE_PROXY ? pak_find_entry(pak_key(PAK_HLOD_PROXY, name)) : -1;
    }

    if (reader->file)
    {
        const SceneHlodSource source = { header, reader, read_proxy, close_proxies };
        scene_hlod_set(&source);
    }
    else
    {
        SDL_free(reader->entries);
        SDL_free(reader);
    }

    SDL_free(header);
}

int pak_has_scene(const char* path)
{
    return pak_find_entry(pak_key(PAK_SCENE, path)) >= 0;
}

int pak_load_scene(const char* path, Scene* out_scene)
{
    Uint64 start = SDL_GetTicks();
    int entry = pak_find_entry(pak_key(PAK_SCENE, path));
    PakScene* stored = pak_read_entry(entry);

    if (!stored)
    {
        printf("The game has no scene '%s'.\n", path);
        return 0;
    }

    SDL_memcpy(out_scene->objects, (uint8_t*)stored + stored->objects, sizeof(SceneObject) * (size_t)stored->object_count);
    SDL_memcpy(&out_scene->count, stored + 1, sizeof(Scene) - offsetof(Scene, count));

    if (!pak.is_headless)
    {
        wait_renderer_idle();
        scene_render_clear();
        scene_hlod_set(NULL);
        scene_lighting_set(NULL);
    }

    scene_animation_clear();
    pak_close_world();
    SDL_snprintf(pak.scene, sizeof(pak.scene), "%s", path);

    // What both scenes need stays ; the rest goes before the new one comes.
    PakGroup* previous = scene_group;
    scene_group = pak_group_create((const int*)&pak.links[pak.entries[entry].first_link], (int)pak.entries[entry].link_count);
    pak_group_free(previous);
    pak_unpin_all();
    pak_release_unused(1);

    if (scene_group)
    {
        pak_group_load(scene_group, UINT64_MAX);
    }

    level_mesh_count = stored->level_mesh_count;
    SDL_free(level_meshes);
    level_meshes = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, level_mesh_count));

    for (int i = 0; i < level_mesh_count; i++)
    {
        level_meshes[i] = NOT_LOOKED_FOR;
    }

    if (stored->has_lighting && !pak.is_headless)
    {
        load_lighting();
    }

    if (stored->has_hlod && !pak.is_headless)
    {
        load_hlods();
    }

    SDL_free(stored);
    pak_open_world();
    printf("Loaded '%s' in %d ms.\n", path, (int)(SDL_GetTicks() - start));

    return 1;
}
