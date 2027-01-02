#include "hlod/hlod_build.h"

#include <stdio.h>

#include <SDL3/SDL.h>

#include "hlod/hlod_file.h"
#include "proxy/proxy_terrain.h"

// One more whenever what's built changes, for the same scene : everything is built again.
#define BUILD_VERSION 7
#define NEW_FILE_EXTENSION ".new"
#define PATH_SIZE 1024
#define MAX_THREADS 64
// A material's texture is never looked at closer than a proxy's texels : its first levels aren't worth their memory.
#define SOURCE_TEXTURE_SIZE 512
// A proxy replaces at least this many draws, or has less than half of their triangles.
#define WORTH_DRAWS 3
// How wide leaves and the like become, in pixels at the distance where a proxy appears.
#define CUTOUT_PIXELS 8.0f
// How deep terrains go below their neighbors' at the borders of cells, in times what a proxy may be off by : coarser ones,
// which are off by more, are made from these.
#define SKIRT_ERRORS 6.0f
// What is as large as a cell may be slightly larger once it's measured : a terrain's chunks are.
#define CELL_TOLERANCE 1.02

typedef struct
{
    int32_t cell[4];         // x, y, z, level
    int parent;              // -1 : none
    int* children;
    int child_count;
    int* parts;              // the proxy scene's
    int part_count;
    int part_capacity;
    int order;               // its index in the file

    uint64_t content;
    int source_triangles;
    int draws;               // of what it replaces
    int kind;                // HlodNodeKind
    int built;               // 0 : to be, or being
    float error;
    float surface_error;
    double bounds[6];        // world
    int triangle_count;
    void* packed;            // its proxy, as it's stored
    size_t packed_size;
    size_t size;
    ProxyMesh mesh;          // until its parent is built
    int has_mesh;
} BuildNode;

typedef struct
{
    ProxyScene* proxies;
    HlodSettings settings;
    HlodGrid grid;
    HlodProgress* progress;
    HlodFile* previous;

    BuildNode* nodes;
    int node_count;
    int node_capacity;
    int* table;              // by cell
    int table_size;

    int* queue;              // nodes of a level, to build
    int queue_count;
    SDL_AtomicInt queue_next;
    int threads_per_node;
} Builder;

static int cancelled(const Builder* b)
{
    return SDL_GetAtomicInt(&b->progress->cancelled);
}

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
    }

    return hash;
}

// --- The tree ---------------------------------------------------------------------------------------------------

static uint32_t cell_slot(const Builder* b, const int32_t cell[4])
{
    return (uint32_t)(hash_bytes(14695981039346656037ull, cell, sizeof(int32_t) * 4) >> 20) & (uint32_t)(b->table_size - 1);
}

static void index_nodes(Builder* b, int size)
{
    SDL_free(b->table);
    b->table_size = size;
    b->table = SDL_malloc(sizeof(int) * (size_t)size);
    SDL_memset(b->table, 0xFF, sizeof(int) * (size_t)size);

    for (int n = 0; n < b->node_count; n++)
    {
        uint32_t slot = cell_slot(b, b->nodes[n].cell);

        while (b->table[slot] >= 0)
        {
            slot = (slot + 1) & (uint32_t)(size - 1);
        }

        b->table[slot] = n;
    }
}

static int find_or_add_node(Builder* b, const int32_t cell[4])
{
    if ((b->node_count + 1) * 2 > b->table_size)
    {
        index_nodes(b, SDL_max(256, b->table_size * 2));
    }

    uint32_t slot = cell_slot(b, cell);

    while (b->table[slot] >= 0)
    {
        if (SDL_memcmp(b->nodes[b->table[slot]].cell, cell, sizeof(int32_t) * 4) == 0)
        {
            return b->table[slot];
        }

        slot = (slot + 1) & (uint32_t)(b->table_size - 1);
    }

    if (b->node_count == b->node_capacity)
    {
        b->node_capacity = SDL_max(64, b->node_capacity * 2);
        b->nodes = SDL_realloc(b->nodes, sizeof(BuildNode) * (size_t)b->node_capacity);
    }

    BuildNode* node = &b->nodes[b->node_count];
    SDL_zerop(node);
    SDL_memcpy(node->cell, cell, sizeof(node->cell));
    node->parent = -1;

    for (int axis = 0; axis < 3; axis++)
    {
        node->bounds[axis] = 1e300;
        node->bounds[axis + 3] = -1e300;
    }

    b->table[slot] = b->node_count;
    return b->node_count++;
}

static void merge_bounds(double to[6], const double from[6])
{
    for (int axis = 0; axis < 3; axis++)
    {
        to[axis] = SDL_min(to[axis], from[axis]);
        to[axis + 3] = SDL_max(to[axis + 3], from[axis + 3]);
    }
}

// The cell of what has these bounds : of the first level whose cells are larger than it, around its center.
static void cell_around(const Builder* b, const double bounds[6], int32_t out[4])
{
    double size = 0.0;
    double cell = b->grid.cell_size;
    out[3] = 0;

    for (int axis = 0; axis < 3; axis++)
    {
        size = SDL_max(size, bounds[axis + 3] - bounds[axis]);
    }

    while (cell * CELL_TOLERANCE < size && out[3] < HLOD_MAX_LEVELS - 1)
    {
        cell *= 2.0;
        out[3]++;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = b->grid.divided[axis] ? (int32_t)SDL_floor((bounds[axis] + bounds[axis + 3]) * 0.5 / cell) : 0;
    }
}

static void sort_parts(Builder* b)
{
    int part_count = proxy_scene_part_count(b->proxies);

    for (int p = 0; p < part_count; p++)
    {
        const ProxyScenePart* part = proxy_scene_part(b->proxies, p);
        int32_t cell[4];

        if (b->grid.cell)
        {
            b->grid.cell(b->grid.context, part->object, part->bounds, cell);
        }
        else
        {
            cell_around(b, part->bounds, cell);
        }

        BuildNode* node = &b->nodes[find_or_add_node(b, cell)];

        if (node->part_count == node->part_capacity)
        {
            node->part_capacity = SDL_max(16, node->part_capacity * 2);
            node->parts = SDL_realloc(node->parts, sizeof(int) * (size_t)node->part_capacity);
        }

        node->parts[node->part_count++] = p;
        node->source_triangles += part->triangle_count;
        merge_bounds(node->bounds, part->bounds);
    }
}

static void parent_cell(const int32_t cell[4], int32_t out[4])
{
    // Rounded down, negative ones too.
    out[0] = cell[0] >> 1;
    out[1] = cell[1] >> 1;
    out[2] = cell[2] >> 1;
    out[3] = cell[3] + 1;
}

// Each level's cells go into the next one's, until that no longer gathers anything.
static void add_parents(Builder* b)
{
    for (int level = 0; level < HLOD_MAX_LEVELS - 1; level++)
    {
        int count = b->node_count;
        int here = 0;
        int above = 0;
        int added = 0;

        for (int n = 0; n < count; n++)
        {
            here += b->nodes[n].cell[3] == level;
            above += b->nodes[n].cell[3] > level;
        }

        for (int n = 0; n < count; n++)
        {
            if (b->nodes[n].cell[3] == level)
            {
                int32_t cell[4];
                parent_cell(b->nodes[n].cell, cell);
                int parent = find_or_add_node(b, cell);
                b->nodes[n].parent = parent;
                merge_bounds(b->nodes[parent].bounds, b->nodes[n].bounds);
            }
        }

        added = b->node_count - count;

        // As many as there were, and nothing of their own above : back to what it was.
        if (here > 0 && above == 0 && added == here)
        {
            for (int n = 0; n < count; n++)
            {
                b->nodes[n].parent = b->nodes[n].cell[3] == level ? -1 : b->nodes[n].parent;
            }

            b->node_count = count;
            break;
        }
    }
}

static int compare_cells(const int32_t* a, const int32_t* b)
{
    for (int i = 0; i < 3; i++)
    {
        if (a[i] != b[i])
        {
            return a[i] < b[i] ? -1 : 1;
        }
    }

    return 0;
}

// The file's order : the roots, then each one's children next to each other.
static int* order_nodes(Builder* b, int* out_root_count)
{
    int* order = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, b->node_count));
    int* child_counts = SDL_calloc((size_t)SDL_max(1, b->node_count), sizeof(int));
    int count = 0;

    for (int n = 0; n < b->node_count; n++)
    {
        if (b->nodes[n].parent >= 0)
        {
            child_counts[b->nodes[n].parent]++;
        }
    }

    for (int n = 0; n < b->node_count; n++)
    {
        b->nodes[n].children = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, child_counts[n]));
    }

    for (int n = 0; n < b->node_count; n++)
    {
        if (b->nodes[n].parent < 0)
        {
            order[count++] = n;
            continue;
        }

        // By cell, so that the same scene always gives the same file.
        BuildNode* parent = &b->nodes[b->nodes[n].parent];
        int i = parent->child_count++;

        for (; i > 0 && compare_cells(b->nodes[parent->children[i - 1]].cell, b->nodes[n].cell) > 0; i--)
        {
            parent->children[i] = parent->children[i - 1];
        }

        parent->children[i] = n;
    }

    *out_root_count = count;

    for (int i = 0; i < count; i++)
    {
        const BuildNode* node = &b->nodes[order[i]];

        for (int c = 0; c < node->child_count; c++)
        {
            order[count++] = node->children[c];
        }
    }

    for (int i = 0; i < count; i++)
    {
        b->nodes[order[i]].order = i;
    }

    SDL_free(child_counts);
    return order;
}

static void node_corner(const Builder* b, const BuildNode* node, double out[3])
{
    double size = (double)b->grid.cell_size * (double)(1 << node->cell[3]);

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = node->cell[axis] * size;
    }
}

// From the finest to the coarsest : each one's depends on its children's.
static void hash_nodes(Builder* b, const int* order)
{
    for (int i = b->node_count - 1; i >= 0; i--)
    {
        BuildNode* node = &b->nodes[order[i]];
        const HlodSettings* s = &b->settings;
        const float values[] = { (float)BUILD_VERSION, s->distance, s->pixel_error, (float)s->max_texture_size, (float)s->foliage, b->grid.cell_size, (float)b->grid.streamed };
        uint64_t content = hash_bytes(14695981039346656037ull, values, sizeof(values));
        content = hash_bytes(content, node->cell, sizeof(node->cell));

        for (int p = 0; p < node->part_count; p++)
        {
            uint64_t part = proxy_scene_part(b->proxies, node->parts[p])->content;
            content = hash_bytes(content, &part, sizeof(part));
        }

        for (int c = 0; c < node->child_count; c++)
        {
            content = hash_bytes(content, &b->nodes[node->children[c]].content, sizeof(content));
        }

        node->content = content;
    }
}

// --- Proxies ----------------------------------------------------------------------------------------------------

// What the previous file has that's still right.
static void reuse_nodes(Builder* b)
{
    const HlodHeader* header = b->previous ? hlod_file_header(b->previous) : NULL;

    for (int i = 0; header && i < header->node_count; i++)
    {
        const HlodNode* stored = &hlod_nodes(header)[i];
        const int32_t cell[4] = { stored->x, stored->y, stored->z, stored->level };
        uint32_t slot = cell_slot(b, cell);
        BuildNode* node = NULL;

        for (; b->table[slot] >= 0; slot = (slot + 1) & (uint32_t)(b->table_size - 1))
        {
            if (SDL_memcmp(b->nodes[b->table[slot]].cell, cell, sizeof(cell)) == 0)
            {
                node = &b->nodes[b->table[slot]];
                break;
            }
        }

        if (!node || node->content != stored->content)
        {
            continue;
        }

        node->packed = stored->kind == HLOD_NODE_PROXY ? hlod_file_read_packed(b->previous, i) : NULL;

        if (stored->kind != HLOD_NODE_PROXY || node->packed)
        {
            node->built = 1;
            node->kind = stored->kind;
            node->error = stored->error;
            node->surface_error = stored->surface_error;
            node->triangle_count = stored->triangle_count;
            node->packed_size = (size_t)stored->packed_size;
            node->size = (size_t)stored->size;
            SDL_AddAtomicInt(&b->progress->reused, 1);
        }
    }
}

typedef struct
{
    ProxySource* sources;
    int count;
    int capacity;
    ProxyMeshSources** meshes; // of the children's proxies
    int mesh_count;
    ProxySkirts* skirts;       // a terrain's, where a node ends
    int skirt_count;
    float child_error;
    float child_surface_error;
    int draws;
    int triangles;
} NodeSources;

static ProxySource* add_source(NodeSources* sources)
{
    if (sources->count == sources->capacity)
    {
        sources->capacity = SDL_max(64, sources->capacity * 2);
        sources->sources = SDL_realloc(sources->sources, sizeof(ProxySource) * (size_t)sources->capacity);
    }

    return &sources->sources[sources->count++];
}

// A node's own parts, then its children : their proxies, or what they're made of if they have none.
static void gather_sources(Builder* b, const BuildNode* node, const double corner[3], NodeSources* out)
{
    int first = out->count;

    for (int p = 0; p < node->part_count; p++)
    {
        proxy_scene_source(b->proxies, node->parts[p], corner, add_source(out));
    }

    ProxySkirts skirts;
    proxy_skirts_create(&out->sources[first], node->part_count, hlod_level_error(&b->settings, node->cell[3]) * SKIRT_ERRORS, &skirts);

    if (skirts.count > 0)
    {
        out->skirts = SDL_realloc(out->skirts, sizeof(ProxySkirts) * (size_t)(out->skirt_count + 1));
        out->skirts[out->skirt_count++] = skirts;
    }

    for (int i = 0; i < skirts.count; i++)
    {
        *add_source(out) = skirts.sources[i];
    }

    out->draws += node->part_count;
    out->triangles += node->source_triangles;

    for (int c = 0; c < node->child_count; c++)
    {
        const BuildNode* child = &b->nodes[node->children[c]];

        if (child->kind == HLOD_NODE_OPEN)
        {
            gather_sources(b, child, corner, out);
            continue;
        }

        if (!child->has_mesh)
        {
            continue;
        }

        double child_corner[3];
        out->meshes = SDL_realloc(out->meshes, sizeof(ProxyMeshSources*) * (size_t)(out->mesh_count + 1));
        ProxyMeshSources* mesh = SDL_malloc(sizeof(ProxyMeshSources)); // the sources point into it
        out->meshes[out->mesh_count++] = mesh;
        node_corner(b, child, child_corner);
        proxy_mesh_sources(&child->mesh, mesh);

        for (int i = 0; i < mesh->count; i++)
        {
            ProxySource* source = add_source(out);
            *source = mesh->sources[i];

            for (int row = 0; row < 3; row++)
            {
                source->transform[row * 4 + 3] = (float)(child_corner[row] - corner[row]);
            }
        }

        out->child_error = SDL_max(out->child_error, child->error);
        out->child_surface_error = SDL_max(out->child_surface_error, child->surface_error);
        out->draws++;
        out->triangles += child->triangle_count;
    }
}

static void free_sources(NodeSources* sources)
{
    for (int i = 0; i < sources->mesh_count; i++)
    {
        proxy_mesh_sources_free(sources->meshes[i]);
        SDL_free(sources->meshes[i]);
    }

    for (int i = 0; i < sources->skirt_count; i++)
    {
        proxy_skirts_free(&sources->skirts[i]);
    }

    SDL_free(sources->skirts);
    SDL_free(sources->meshes);
    SDL_free(sources->sources);
}

static void build_node(Builder* b, BuildNode* node)
{
    NodeSources sources;
    ProxySettings settings;
    double corner[3];
    float error = hlod_level_error(&b->settings, node->cell[3]);
    SDL_zero(sources);
    node_corner(b, node, corner);
    gather_sources(b, node, corner, &sources);

    // Its children are already off by theirs.
    proxy_default_settings(&settings);
    settings.max_error = SDL_max(error - sources.child_surface_error, error * 0.25f);
    settings.texel_size = error;
    settings.max_texture_size = b->settings.max_texture_size;
    settings.drop_size = error * 2.0f;
    settings.cutout_size = b->settings.foliage ? error * CUTOUT_PIXELS / b->settings.pixel_error : 0.0f;
    settings.crack_size = sources.child_surface_error * 2.0f;
    settings.thread_count = b->threads_per_node;
    settings.cancelled = &b->progress->cancelled;

    node->has_mesh = sources.count > 0 && proxy_bake(sources.sources, sources.count, &settings, &node->mesh);
    node->kind = node->has_mesh ? HLOD_NODE_PROXY : HLOD_NODE_EMPTY;
    node->triangle_count = node->has_mesh ? node->mesh.index_count / 3 : 0;
    node->surface_error = (node->has_mesh ? node->mesh.error : error) + sources.child_surface_error;
    node->error = SDL_max(SDL_max(node->surface_error, node->has_mesh ? node->mesh.texel_size : 0.0f), sources.child_error * 1.01f);

    // Nothing to gain : a draw for another, as heavy. What doesn't stay loaded needs something to stand for it anyway.
    if (node->has_mesh && !b->grid.streamed && sources.draws < WORTH_DRAWS && node->triangle_count * 2 > sources.triangles)
    {
        proxy_mesh_free(&node->mesh);
        node->has_mesh = 0;
        node->kind = HLOD_NODE_OPEN;
        node->triangle_count = 0;
        node->error = sources.child_error;
        node->surface_error = sources.child_surface_error;
    }

    free_sources(&sources);

    if (node->has_mesh && !cancelled(b))
    {
        HlodMesh* mesh = hlod_mesh_create(&node->mesh, &node->size);
        node->packed = hlod_mesh_pack(mesh, node->size, &node->packed_size);
        SDL_free(mesh);
    }

    node->built = 1;
}

static int SDLCALL build_queue(void* context)
{
    Builder* b = context;

    for (int i; !cancelled(b) && (i = SDL_AddAtomicInt(&b->queue_next, 1)) < b->queue_count;)
    {
        build_node(b, &b->nodes[b->queue[i]]);
        SDL_AddAtomicInt(&b->progress->done, 1);
    }

    return 0;
}

// What a node's sources are made of, for the children whose proxies aren't in memory : not built again, or a while ago.
static void read_children(Builder* b, const BuildNode* node)
{
    for (int c = 0; c < node->child_count; c++)
    {
        BuildNode* child = &b->nodes[node->children[c]];

        if (child->kind == HLOD_NODE_OPEN)
        {
            read_children(b, child);
        }
        else if (!child->has_mesh && child->packed)
        {
            HlodMesh* mesh = hlod_mesh_unpack(child->packed, child->packed_size, child->size);
            child->has_mesh = mesh && hlod_mesh_read(mesh, &child->mesh);
            SDL_free(mesh);
        }
    }
}

static int compare_sizes(void* context, const void* a, const void* b)
{
    const BuildNode* nodes = context;
    int size_a = nodes[*(const int*)a].source_triangles;
    int size_b = nodes[*(const int*)b].source_triangles;
    return size_a > size_b ? -1 : size_a < size_b;
}

static void build_level(Builder* b, int level)
{
    SDL_Thread* threads[MAX_THREADS];
    int cores = SDL_clamp(SDL_GetNumLogicalCPUCores() - 1, 1, MAX_THREADS); // the editor is still there
    b->queue_count = 0;
    SDL_SetAtomicInt(&b->queue_next, 0);

    for (int n = 0; n < b->node_count; n++)
    {
        BuildNode* node = &b->nodes[n];

        if (node->cell[3] != level || node->built)
        {
            continue;
        }

        b->queue[b->queue_count++] = n;
        read_children(b, node);
    }

    // The largest first : the last threads to finish have the least left.
    SDL_qsort_r(b->queue, (size_t)b->queue_count, sizeof(int), compare_sizes, b->nodes);
    int thread_count = SDL_min(cores, b->queue_count);
    b->threads_per_node = SDL_max(1, cores / SDL_max(1, thread_count));

    for (int t = 1; t < thread_count; t++)
    {
        threads[t] = SDL_CreateThread(build_queue, "hlod build", b);
    }

    build_queue(b);

    for (int t = 1; t < thread_count; t++)
    {
        SDL_WaitThread(threads[t], NULL);
    }

    // Their children's meshes aren't needed anymore.
    for (int n = 0; n < b->node_count; n++)
    {
        BuildNode* node = &b->nodes[n];

        if (node->cell[3] < level && node->has_mesh)
        {
            proxy_mesh_free(&node->mesh);
            node->has_mesh = 0;
        }
    }
}

static int prepare_parts(Builder* b)
{
    int* parts = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, proxy_scene_part_count(b->proxies)));
    int count = 0;

    // A child without a proxy has its parts in its parent's : theirs too, whether it's built again or not.
    for (int n = 0; n < b->node_count; n++)
    {
        const BuildNode* node = &b->nodes[n];
        int needed = !node->built;

        for (int c = n; !needed && b->nodes[c].kind == HLOD_NODE_OPEN && b->nodes[c].parent >= 0; c = b->nodes[c].parent)
        {
            needed = !b->nodes[b->nodes[c].parent].built;
        }

        for (int p = 0; needed && p < node->part_count; p++)
        {
            parts[count++] = node->parts[p];
        }
    }

    int prepared = proxy_scene_prepare(b->proxies, parts, count, SOURCE_TEXTURE_SIZE, &b->progress->cancelled);
    SDL_free(parts);
    return prepared;
}

// --- The file ---------------------------------------------------------------------------------------------------

static HlodHeader* create_header(Builder* b, const int* order, int root_count)
{
    int member_count = 0;

    for (int n = 0; n < b->node_count; n++)
    {
        member_count += b->nodes[n].part_count;
    }

    HlodHeader* header = SDL_calloc(1, sizeof(HlodHeader) + sizeof(HlodNode) * (size_t)b->node_count + sizeof(HlodMember) * (size_t)member_count);
    SDL_memcpy(header->magic, HLOD_MAGIC, sizeof(header->magic));
    header->layout = hlod_layout();
    header->node_count = b->node_count;
    header->root_count = root_count;
    header->settings = b->settings;
    header->member_count = member_count;

    HlodNode* nodes = (HlodNode*)(header + 1);
    HlodMember* members = (HlodMember*)(nodes + b->node_count);
    member_count = 0;

    for (int i = 0; i < b->node_count; i++)
    {
        const BuildNode* from = &b->nodes[order[i]];
        HlodNode* node = &nodes[i];
        node->x = from->cell[0];
        node->y = from->cell[1];
        node->z = from->cell[2];
        node->level = from->cell[3];
        node->parent = from->parent >= 0 ? b->nodes[from->parent].order : -1;
        node->first_child = from->child_count > 0 ? b->nodes[from->children[0]].order : 0;
        node->child_count = from->child_count;
        node->first_member = member_count;
        node->member_count = from->part_count;
        node->triangle_count = from->triangle_count;
        node->error = from->error;
        node->surface_error = from->surface_error;
        node->kind = from->kind;
        node->content = from->content;
        node->packed_size = from->packed_size;
        node->size = from->size;
        node_corner(b, from, node->corner);

        for (int axis = 0; axis < 3; axis++)
        {
            node->bounds[axis] = (float)(from->bounds[axis] - node->corner[axis]);
            node->bounds[axis + 3] = (float)(from->bounds[axis + 3] - node->corner[axis]);
        }

        for (int p = 0; p < from->part_count; p++)
        {
            const ProxyScenePart* part = proxy_scene_part(b->proxies, from->parts[p]);
            members[member_count].object = part->key;
            members[member_count++].part = part->part;
        }
    }

    return header;
}

// Whether the previous file says the same, whatever's in its proxies : those are the same too if nothing was built.
static int same_header(const Builder* b, const HlodHeader* header)
{
    const HlodHeader* previous = b->previous ? hlod_file_header(b->previous) : NULL;

    if (!previous || previous->node_count != header->node_count || previous->member_count != header->member_count ||
        SDL_memcmp(&previous->settings, &header->settings, sizeof(header->settings)) != 0 ||
        SDL_memcmp(hlod_members(previous), hlod_members(header), sizeof(HlodMember) * (size_t)header->member_count) != 0)
    {
        return 0;
    }

    for (int i = 0; i < header->node_count; i++)
    {
        HlodNode node = hlod_nodes(previous)[i];
        node.offset = 0;

        if (SDL_memcmp(&node, &hlod_nodes(header)[i], sizeof(node)) != 0)
        {
            return 0;
        }
    }

    return 1;
}

static void new_file_path(const char* path, char* out, size_t size)
{
    SDL_snprintf(out, size, "%s" NEW_FILE_EXTENSION, path);
}

static HlodBuildResult finish(Builder* b, const int* order, int root_count, const char* path)
{
    char new_path[PATH_SIZE];
    HlodHeader* header = create_header(b, order, root_count);
    HlodBuildResult result = HLOD_BUILD_UNCHANGED;

    if (!same_header(b, header))
    {
        void** packed = SDL_malloc(sizeof(void*) * (size_t)SDL_max(1, b->node_count));

        for (int i = 0; i < b->node_count; i++)
        {
            packed[i] = b->nodes[order[i]].packed;
        }

        new_file_path(path, new_path, sizeof(new_path));
        result = hlod_file_write(new_path, header, packed) ? HLOD_BUILD_DONE : HLOD_BUILD_FAILED;
        SDL_free(packed);
    }

    SDL_free(header);
    return result;
}

HlodBuildResult hlod_build(ProxyScene* proxies, const HlodSettings* settings, const HlodGrid* grid, const char* path, HlodProgress* progress)
{
    Builder b;
    SDL_zero(b);
    b.proxies = proxies;
    b.settings = *settings;
    b.progress = progress;
    b.grid.divided[0] = b.grid.divided[2] = 1;
    b.grid.cell_size = settings->cell_size;
    b.grid = grid ? *grid : b.grid;

    if (!proxy_scene_load(proxies, &progress->cancelled))
    {
        return HLOD_BUILD_FAILED;
    }

    int root_count;
    b.previous = hlod_file_open(path);
    sort_parts(&b);
    add_parents(&b);
    int* order = order_nodes(&b, &root_count);
    index_nodes(&b, SDL_max(256, b.table_size)); // without those add_parents() took back
    hash_nodes(&b, order);
    reuse_nodes(&b);

    int total = b.node_count - SDL_GetAtomicInt(&progress->reused);
    HlodBuildResult result = HLOD_BUILD_FAILED;
    SDL_SetAtomicInt(&progress->total, total);

    if (total == 0 || prepare_parts(&b))
    {
        b.queue = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, b.node_count));

        for (int level = 0; level <= HLOD_MAX_LEVELS && !cancelled(&b); level++)
        {
            build_level(&b, level);
        }

        if (!cancelled(&b))
        {
            result = finish(&b, order, root_count, path);
        }
    }

    for (int n = 0; n < b.node_count; n++)
    {
        if (b.nodes[n].has_mesh)
        {
            proxy_mesh_free(&b.nodes[n].mesh);
        }

        SDL_free(b.nodes[n].packed);
        SDL_free(b.nodes[n].children);
        SDL_free(b.nodes[n].parts);
    }

    hlod_file_close(b.previous);
    SDL_free(b.nodes);
    SDL_free(b.table);
    SDL_free(b.queue);
    SDL_free(order);
    return result;
}

int hlod_build_commit(const char* path)
{
    char new_path[PATH_SIZE];
    new_file_path(path, new_path, sizeof(new_path));
    SDL_RemovePath(path); // renaming over an existing file doesn't work everywhere

    if (!SDL_RenamePath(new_path, path))
    {
        printf("Could not write '%s': %s\n", path, SDL_GetError());
        return 0;
    }

    return 1;
}
