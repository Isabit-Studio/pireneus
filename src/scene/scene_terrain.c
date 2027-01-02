#include "scene/scene_terrain.h"

#include <SDL3/SDL.h>

#include "assets/assets.h"
#include "debug.h"
#include "jobs/jobs.h"
#include "renderer/gpu.h"
#include "scene/scene_lighting.h"
#include "scene/scene_view.h"

#define RETIRE_DELAY 3      // frames : the GPU may still be drawing what was just replaced
#define MAX_FAR_PLANE 20000.0f

// Mirrors TerrainLayer in render3d_common.slang.
typedef struct
{
    float color[4];         // w : the normal map's strength
    float params[4];        // x : repeats per meter ; y : roughness ; z : metallic ; w : variation
    uint32_t textures[4];   // base color, normal, metallic-roughness, occlusion
    uint32_t flags[4];      // x : 1 if the normal map's green points down
} GpuLayer;

typedef struct
{
    uint32_t revision;      // the chunk's, when its mesh was made ; 0 : never
    Mesh* mesh;             // NULL : there's nothing in it
    TerrainLod lods[TERRAIN_LODS];
    float bounds[6];
    uint32_t hash;
    int vertex_count;
    int lightmapped;        // made with TERRAIN_MESH_LIGHTMAPPED
    TerrainLightmapSource* lightmap_sources; // for the vertices after the first level's surface ; NULL : there are none
} ChunkMesh;

typedef struct
{
    uint32_t id;            // Terrain::id
    uint32_t revision;
    int chunk_count;
    ChunkMesh* chunks;
    uint8_t* levels;        // each chunk's level of detail, while drawing
    GpuLayer layers[TERRAIN_LAYERS];
    GpuBuffer* layers_buffer;
    SceneTerrainStats stats;
    uint64_t look;          // scene_terrain_look()'s ; 0 : not known yet
    int last_used;
} Entry;

typedef struct
{
    Mesh* mesh;             // one or the other
    GpuBuffer* buffer;
    int frame;
} Retired;

static Entry* entries;
static int entry_count;
static int entry_capacity;
static Retired* retired;
static int retired_count;
static int retired_capacity;
static int frame_number;
static SceneTerrainFilter filter;

static void release(Mesh* mesh, GpuBuffer* buffer)
{
    if (mesh)
    {
        destroy_mesh(mesh);
    }

    gpu_destroy_buffer(buffer);
}

static void retire(Mesh* mesh, GpuBuffer* buffer)
{
    if (!mesh && !buffer)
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
            release(mesh, buffer);
            return;
        }

        retired = grown;
        retired_capacity = capacity;
    }

    Retired* added = &retired[retired_count++];
    added->mesh = mesh;
    added->buffer = buffer;
    added->frame = frame_number;
}

static Entry* find_entry(const Terrain* terrain)
{
    for (int i = 0; i < entry_count; i++)
    {
        if (entries[i].id == terrain->id)
        {
            return &entries[i];
        }
    }

    return NULL;
}

static Entry* add_entry(const Terrain* terrain)
{
    if (entry_count == entry_capacity)
    {
        int capacity = SDL_max(8, entry_capacity * 2);
        Entry* grown = SDL_realloc(entries, sizeof(Entry) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        entries = grown;
        entry_capacity = capacity;
    }

    Entry* entry = &entries[entry_count];
    SDL_zerop(entry);
    entry->id = terrain->id;
    entry->chunk_count = terrain_chunk_count(terrain);
    entry->chunks = SDL_calloc((size_t)entry->chunk_count, sizeof(ChunkMesh));
    entry->levels = SDL_calloc((size_t)entry->chunk_count, 1);

    if (!entry->chunks || !entry->levels)
    {
        SDL_free(entry->chunks);
        SDL_free(entry->levels);
        return NULL;
    }

    entry_count++;
    return entry;
}

// Its meshes go to the retired ones ; `now` : the GPU is idle.
static void free_entry(Entry* entry, int now)
{
    for (int i = 0; i < entry->chunk_count; i++)
    {
        if (now)
        {
            release(entry->chunks[i].mesh, NULL);
        }
        else
        {
            retire(entry->chunks[i].mesh, NULL);
        }

        SDL_free(entry->chunks[i].lightmap_sources);
    }

    if (now)
    {
        release(NULL, entry->layers_buffer);
    }
    else
    {
        retire(NULL, entry->layers_buffer);
    }

    SDL_free(entry->chunks);
    SDL_free(entry->levels);
}

// --- Its layers' materials ------------------------------------------------------------------------------

static uint32_t texture_index(Texture* texture)
{
    return texture ? gpu_texture_index(texture) : 0xFFFFFFFFu;
}

static void update_layers(Entry* entry, const Terrain* terrain)
{
    GpuLayer layers[TERRAIN_LAYERS];
    SDL_zeroa(layers);

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const TerrainLayer* layer = &terrain->layers[l];
        GpuLayer* out = &layers[l];
        PbrMaterial material;

        render3d_default_material(&material);
        material.roughness = layer->roughness;
        material.metallic = 0.0f;

        if (layer->material[0])
        {
            assets_surface(layer->material, &material);
        }

        for (int c = 0; c < 3; c++)
        {
            out->color[c] = layer->color[c] * material.base_color[c];
        }

        out->color[3] = material.normal_scale;
        out->params[0] = 1.0f / SDL_max(layer->size, 0.01f);
        out->params[1] = material.roughness;
        out->params[2] = material.metallic;
        out->params[3] = SDL_clamp(layer->variation, 0.0f, 1.0f);
        out->textures[0] = texture_index(material.base_color_texture);
        out->textures[1] = texture_index(material.normal_texture);
        out->textures[2] = texture_index(material.metallic_roughness_texture);
        out->textures[3] = texture_index(material.occlusion_texture);
        out->flags[0] = material.normal_y_down ? 1u : 0u;
    }

    if (!entry->layers_buffer || SDL_memcmp(layers, entry->layers, sizeof(layers)) != 0)
    {
        retire(NULL, entry->layers_buffer);
        SDL_memcpy(entry->layers, layers, sizeof(layers));
        entry->look = 0;
        entry->layers_buffer = gpu_create_buffer(layers, sizeof(layers));
    }
}

// --- Its meshes -----------------------------------------------------------------------------------------

typedef struct
{
    const Terrain* terrain;
    const int* chunks;
    TerrainMesh* meshes;
    TerrainMeshUse use;
} Build;

static void build_meshes(void* context, int begin, int end)
{
    const Build* build = context;

    for (int i = begin; i < end; i++)
    {
        terrain_mesh_build(build->terrain, build->chunks[i], build->use, &build->meshes[i]);
    }
}

static void take_mesh(ChunkMesh* chunk, TerrainMesh* mesh, uint32_t revision, TerrainMeshUse use)
{
    retire(chunk->mesh, NULL);
    SDL_free(chunk->lightmap_sources);
    SDL_zerop(chunk);
    chunk->revision = revision;

    if (mesh->index_count == 0)
    {
        return;
    }

    chunk->mesh = create_mesh(mesh->vertices, mesh->vertex_count, mesh->indices, mesh->index_count);
    chunk->hash = mesh->hash;
    chunk->vertex_count = mesh->vertex_count;
    chunk->lightmapped = use == TERRAIN_MESH_LIGHTMAPPED;
    SDL_memcpy(chunk->lods, mesh->lods, sizeof(chunk->lods));
    SDL_memcpy(chunk->bounds, mesh->bounds, sizeof(chunk->bounds));

    if (!mesh->lightmap_sources)
    {
        return;
    }

    // The first ones have UVs of their own.
    int own = mesh->lods[0].vertex_count;
    size_t size = sizeof(TerrainLightmapSource) * (size_t)(mesh->vertex_count - own);

    if (own > 0 && size > 0)
    {
        chunk->lightmap_sources = SDL_malloc(size);

        if (chunk->lightmap_sources)
        {
            SDL_memcpy(chunk->lightmap_sources, &mesh->lightmap_sources[own], size);
        }
    }
}

static int make_meshes(Entry* entry, const Terrain* terrain, const int* chunks, int chunk_count, TerrainMeshUse use)
{
    // A few at a time : a large terrain's meshes would take several times its own size in memory.
    enum { BATCH = 256 };
    TerrainMesh* meshes = SDL_calloc(BATCH, sizeof(TerrainMesh));
    Uint64 start = SDL_GetTicksNS();

    if (!meshes)
    {
        return 0;
    }

    for (int first = 0; first < chunk_count; first += BATCH)
    {
        int count = SDL_min(BATCH, chunk_count - first);
        Build build = { terrain, &chunks[first], meshes, use };
        jobs_parallel_for(count, 1, build_meshes, &build);

        for (int i = 0; i < count; i++)
        {
            int chunk = chunks[first + i];
            take_mesh(&entry->chunks[chunk], &meshes[i], terrain->data[chunk].revision, use);
            terrain_mesh_free(&meshes[i]);
        }
    }

    if (chunk_count > 64)
    {
        DEBUG_LOG("[terrain] %d chunks meshed in %.1f ms\n", chunk_count, (double)(SDL_GetTicksNS() - start) / 1e6);
    }

    (void)start;
    SDL_free(meshes);
    return 1;
}

// The chunks that were baked as they are now : their meshes again, with what their lightmap needs.
static void add_lightmaps(Entry* entry, const Terrain* terrain, const SceneObject* object)
{
    int* baked = NULL;
    int count = 0;

    for (int i = 0; i < entry->chunk_count; i++)
    {
        const ChunkMesh* chunk = &entry->chunks[i];

        if (!chunk->mesh || chunk->lightmapped || !scene_lighting_has_mesh(object, terrain_chunk_bake_key(object->name, i, chunk->hash)))
        {
            continue;
        }

        baked = baked ? baked : SDL_malloc(sizeof(int) * (size_t)entry->chunk_count);

        if (!baked)
        {
            return;
        }

        baked[count++] = i;
    }

    if (count > 0)
    {
        make_meshes(entry, terrain, baked, count, TERRAIN_MESH_LIGHTMAPPED);
    }

    SDL_free(baked);
}

void scene_terrain_update(const Terrain* terrain)
{
    Entry* entry = find_entry(terrain);
    entry = entry ? entry : add_entry(terrain);

    if (!entry)
    {
        return;
    }

    entry->last_used = frame_number;
    update_layers(entry, terrain);

    if (entry->revision == terrain->revision)
    {
        return;
    }

    entry->look = 0;
    int* changed = SDL_malloc(sizeof(int) * (size_t)entry->chunk_count);
    int changed_count = 0;

    if (!changed)
    {
        return;
    }

    for (int i = 0; i < entry->chunk_count; i++)
    {
        ChunkMesh* chunk = &entry->chunks[i];

        if (chunk->revision == terrain->data[i].revision)
        {
            continue;
        }

        if (terrain_chunk_has_surface(terrain, i))
        {
            changed[changed_count++] = i;
        }
        else
        {
            TerrainMesh none;
            SDL_zero(none);
            take_mesh(chunk, &none, terrain->data[i].revision, TERRAIN_MESH_DRAW);
        }
    }

    // Without their lightmap's part, that takes most of the time : add_lightmaps() sees to it, if there's one.
    if (make_meshes(entry, terrain, changed, changed_count, TERRAIN_MESH_DRAW))
    {
        entry->revision = terrain->revision;
    }

    SDL_free(changed);
}

void scene_terrain_end_update(void)
{
    frame_number++;
    int kept = 0;

    for (int i = 0; i < entry_count; i++)
    {
        if (frame_number - entries[i].last_used > RETIRE_DELAY)
        {
            free_entry(&entries[i], 0);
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
            release(retired[i].mesh, retired[i].buffer);
        }
        else
        {
            retired[kept++] = retired[i];
        }
    }

    retired_count = kept;
}

void scene_terrain_clear(void)
{
    for (int i = 0; i < entry_count; i++)
    {
        free_entry(&entries[i], 1);
    }

    for (int i = 0; i < retired_count; i++)
    {
        release(retired[i].mesh, retired[i].buffer);
    }

    SDL_free(entries);
    SDL_free(retired);
    entries = NULL;
    retired = NULL;
    entry_count = entry_capacity = 0;
    retired_count = retired_capacity = 0;
}

// --- Drawing it -----------------------------------------------------------------------------------------

// From how far the chunk is : its whole box, rather than its mesh, so that the levels don't depend on what's in it.
static int choose_level(const Terrain* terrain, int chunk, Vec3 eye)
{
    float box[6];
    float squared = 0.0f;
    terrain_chunk_bounds(terrain, chunk, box);

    for (int axis = 0; axis < 3; axis++)
    {
        float p = (&eye.x)[axis];
        float outside = SDL_max(0.0f, SDL_max(box[axis] - p, p - box[axis + 3]));
        squared += outside * outside;
    }

    float reach = SDL_max(terrain->lod_distance, 1.0f) * (float)TERRAIN_CHUNK_CELLS * terrain->voxel_size;
    int level = 0;

    while (level < TERRAIN_LODS - 1 && squared > reach * reach)
    {
        reach *= 2.0f;
        level++;
    }

    return level;
}

// Whether a chunk touches one drawn at another level, or something that stands for it : the cracks between them have to be hidden.
static int needs_skirts(const Terrain* terrain, const Entry* entry, int object, int chunk)
{
    int p[3];
    terrain_chunk_position(terrain, chunk, p);

    for (int i = 0; i < 27; i++)
    {
        int neighbor = terrain_chunk_index(terrain, p[0] + i % 3 - 1, p[1] + i / 3 % 3 - 1, p[2] + i / 9 - 1);

        if (neighbor >= 0 && entry->chunks[neighbor].mesh && (entry->levels[neighbor] != entry->levels[chunk] || (filter && filter(object, neighbor))))
        {
            return 1;
        }
    }

    return 0;
}

static uint64_t hash_text(uint64_t hash, const char* text)
{
    do
    {
        hash = (hash ^ (uint8_t)*text) * 1099511628211ull;
    } while (*text++);

    return hash;
}

uint64_t scene_terrain_look(const Terrain* terrain)
{
    Entry* entry = find_entry(terrain);

    if (!entry)
    {
        return 0;
    }

    if (entry->look != 0)
    {
        return entry->look;
    }

    uint64_t hash = 14695981039346656037ull;

    for (int i = 0; i < entry->chunk_count; i++)
    {
        if (entry->chunks[i].mesh)
        {
            hash = (hash ^ (uint64_t)i) * 1099511628211ull;
            hash = (hash ^ entry->chunks[i].hash) * 1099511628211ull;
        }
    }

    // As text : the same numbers once they were saved in a file, and read again.
    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const TerrainLayer* layer = &terrain->layers[l];
        PbrMaterial material;
        char text[192];
        render3d_default_material(&material);

        if (layer->material[0])
        {
            assets_surface(layer->material, &material);
        }

        SDL_snprintf(text, sizeof(text), "%g %g %g %g %g %g", layer->color[0], layer->color[1], layer->color[2], layer->roughness, layer->size,
            layer->variation);
        hash = hash_text(hash, text);
        SDL_snprintf(text, sizeof(text), "%g %g %g %g %g %g %d", material.base_color[0], material.base_color[1], material.base_color[2],
            material.roughness, material.metallic, material.normal_scale, material.normal_y_down);
        hash = hash_text(hash, text);
        hash = hash_text(hash, layer->material);
    }

    entry->look = hash | 1u;
    return entry->look;
}

int scene_terrain_lightmapped(const SceneObject* object, const Terrain* terrain)
{
    const Entry* entry = scene_lighting_active() ? find_entry(terrain) : NULL;

    for (int i = 0; entry && i < entry->chunk_count; i++)
    {
        if (entry->chunks[i].mesh && scene_lighting_has_mesh(object, terrain_chunk_bake_key(object->name, i, entry->chunks[i].hash)))
        {
            return 1;
        }
    }

    return 0;
}

// `eye` : NULL for all of it, at its finest.
static void add_chunks(const SceneObject* object, int index, const Terrain* terrain, const Mat4* matrix, const Vec3* eye, float fade)
{
    Entry* entry = find_entry(terrain);

    if (!entry || !entry->layers_buffer)
    {
        return;
    }

    if (scene_lighting_active())
    {
        add_lightmaps(entry, terrain, object);
    }

    PbrMaterial material;
    render3d_default_material(&material);
    material.terrain_layers = entry->layers_buffer;

    float local[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    SDL_zero(entry->stats);

    if (eye)
    {
        mat4_transform(mat4_inverse(*matrix), eye->x, eye->y, eye->z, 1.0f, local);
    }

    for (int i = 0; i < entry->chunk_count; i++)
    {
        if (entry->chunks[i].mesh)
        {
            entry->levels[i] = eye ? (uint8_t)choose_level(terrain, i, vec3(local[0], local[1], local[2])) : 0;
        }
    }

    for (int i = 0; i < entry->chunk_count; i++)
    {
        const ChunkMesh* chunk = &entry->chunks[i];
        const TerrainLod* lod = &chunk->lods[entry->levels[i]];

        if (!chunk->mesh || (eye && filter && filter(index, i)))
        {
            continue;
        }

        entry->stats.chunks++;
        entry->stats.levels[entry->levels[i]]++;

        if (lod->index_count == 0)
        {
            continue;
        }

        int index_count = lod->index_count + (needs_skirts(terrain, entry, index, i) ? lod->skirt_index_count : 0);
        int own = chunk->lods[0].vertex_count;
        Render3DDrawOptions options;
        int id = scene_lighting_mesh_options(object, terrain_chunk_bake_key(object->name, i, chunk->hash), own, chunk->lightmap_sources,
            chunk->lightmap_sources ? chunk->vertex_count - own : 0, &options);

        options.hidden_from_view = eye && id >= 0 && !scene_lighting_visible(id);
        options.fade = fade;
        render3d_add(chunk->mesh, lod->first_index, index_count, matrix->m, chunk->bounds, &material, &options);
        entry->stats.triangles += index_count / 3;
    }
}

void scene_terrain_add(const SceneObject* object, int index, const Terrain* terrain, const Mat4* matrix, Vec3 eye, float fade)
{
    add_chunks(object, index, terrain, matrix, &eye, fade);
}

void scene_terrain_add_whole(const SceneObject* object, int index, const Terrain* terrain, const Mat4* matrix)
{
    add_chunks(object, index, terrain, matrix, NULL, 0.0f);
}

float scene_terrain_view_distance(const Scene* scene, WorldPos eye)
{
    float far_plane = 0.0f;

    for (int i = 0; i < scene->count; i++)
    {
        const SceneObject* object = &scene->objects[i];
        const Terrain* terrain = object->terrain[0] && object->state != SCENE_OBJECT_DESTROYED ? assets_terrain(object->terrain) : NULL;

        if (!terrain)
        {
            continue;
        }

        float box[6];
        terrain_bounds(terrain, box);
        Mat4 matrix = scene_object_matrix(object, eye);

        for (int corner = 0; corner < 8; corner++)
        {
            float p[4];
            mat4_transform(matrix, box[(corner & 1) * 3], box[((corner >> 1) & 1) * 3 + 1], box[(corner >> 2) * 3 + 2], 1.0f, p);
            far_plane = SDL_max(far_plane, vec3_length(vec3(p[0], p[1], p[2])));
        }
    }

    return SDL_min(far_plane, MAX_FAR_PLANE);
}

int scene_terrain_chunk_hash(const Terrain* terrain, int chunk, uint32_t* out_hash)
{
    const Entry* entry = find_entry(terrain);

    if (!entry || !entry->chunks[chunk].mesh)
    {
        return 0;
    }

    *out_hash = entry->chunks[chunk].hash;
    return 1;
}

void scene_terrain_set_filter(SceneTerrainFilter new_filter)
{
    filter = new_filter;
}

void scene_terrain_get_stats(const Terrain* terrain, SceneTerrainStats* out)
{
    const Entry* entry = find_entry(terrain);
    SDL_zerop(out);

    if (entry)
    {
        *out = entry->stats;
    }
}
