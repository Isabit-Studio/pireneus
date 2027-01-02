#include "scene/scene_hlod.h"

#include <SDL3/SDL.h>

#include "renderer/gpu.h"
#include "scene/scene_streaming.h"

// A cell goes back to its proxy a bit further than it left it : standing on the limit, it doesn't flicker.
#define COLLAPSE_RATIO 0.85f
// Proxies are read this much before they're needed, on both sides of where they are.
#define READ_RATIO 1.5f
#define UPLOAD_MILLISECONDS 1.5
#define MAX_MEMORY ((size_t)256 * 1024 * 1024) // of proxies that are of no use right now
#define MAX_REQUESTS 32      // given to the reading thread at once : what's the most urgent changes with the camera
#define PROXY_ALPHA_CUTOFF 0.5f

typedef enum
{
    PROXY_NONE,
    PROXY_READ,              // in memory, not on the GPU yet
    PROXY_READY,
    PROXY_FAILED             // not tried again
} ProxyState;

typedef struct
{
    // Its proxy.
    int state;               // ProxyState. The reading thread's results come through `results`
    HlodMesh* data;
    Mesh* mesh;
    GpuBuffer* light_uvs;
    GpuBuffer* light_rects;
    Texture* textures[HLOD_TEXTURE_COUNT];
    int vertex_count;
    int index_count;
    int opaque_index_count;
    float emissive_scale;
    size_t memory;
    uint64_t last_used;      // frame

    // What it stands for.
    int present;             // its members that are in the scene
    int cell;                // in the world's grid ; -1 : it has none, its members are always there
    float visible_error;     // this frame
    int is_expanded;         // this frame : its members and its children are drawn, rather than its proxy
    int is_close;            // this frame : for that reason, rather than for want of a proxy
    int is_complete;         // it can be : they're all there
    int is_changed;          // its proxy isn't right anymore
} Node;

typedef struct
{
    int node;
    float urgency;
} Request;

static HlodHeader* header;   // NULL : no HLODs
static Node* nodes;
static uint8_t* member_present;
static int* member_nodes;
static int* member_table;    // by object and part, open addressing ; -1 : free
static uint32_t member_table_mask;
static uint64_t frame;
static size_t memory;
static const WorldGrid* grid; // the one that the nodes' cells were looked up in

static SceneHlodMode mode;
static int mode_level;
static int mode_colors;

static SceneHlodDraw* draws;
static int draw_count;
static SceneHlodStats stats;

// The reading thread, and what it shares with the main one, under `lock`.
static SceneHlodSource source;
static int has_source;
static SDL_Thread* reader;
static SDL_Mutex* lock;
static SDL_Condition* wake;
static SDL_Condition* read_one;
static int is_closing;
static Request requests[MAX_REQUESTS];
static int request_count;
static HlodMesh** results;   // per node
static uint8_t* has_result;
static int result_count;

// --- Reading ------------------------------------------------------------------------------------------------------

static int SDLCALL read_proxies(void* unused)
{
    (void)unused;
    SDL_LockMutex(lock);

    while (!is_closing)
    {
        int node = -1;

        for (int i = 0; i < request_count && node < 0; i++)
        {
            node = has_result[requests[i].node] ? -1 : requests[i].node;
        }

        if (node < 0)
        {
            SDL_WaitCondition(wake, lock);
            continue;
        }

        SDL_UnlockMutex(lock);
        HlodMesh* mesh = source.read(source.context, node);
        SDL_LockMutex(lock);
        results[node] = mesh;
        has_result[node] = 1;
        result_count++;
        SDL_SignalCondition(read_one);
    }

    SDL_UnlockMutex(lock);
    return 0;
}

void scene_hlod_detach(void)
{
    if (!has_source)
    {
        return;
    }

    SDL_LockMutex(lock);
    is_closing = 1;
    SDL_SignalCondition(wake);
    SDL_UnlockMutex(lock);
    SDL_WaitThread(reader, NULL);

    for (int n = 0; n < header->node_count; n++)
    {
        SDL_free(results[n]);
    }

    SDL_free(results);
    SDL_free(has_result);
    SDL_DestroyCondition(read_one);
    SDL_DestroyCondition(wake);
    SDL_DestroyMutex(lock);
    source.release(source.context);
    results = NULL;
    has_result = NULL;
    reader = NULL;
    has_source = 0;
    request_count = 0;
}

static void attach(const SceneHlodSource* new_source)
{
    source = *new_source;
    results = SDL_calloc((size_t)SDL_max(1, header->node_count), sizeof(HlodMesh*));
    has_result = SDL_calloc((size_t)SDL_max(1, header->node_count), 1);
    lock = SDL_CreateMutex();
    wake = SDL_CreateCondition();
    read_one = SDL_CreateCondition();
    is_closing = 0;
    request_count = 0;
    result_count = 0;
    has_source = 1;
    reader = SDL_CreateThread(read_proxies, "hlod reader", NULL);
}

// What was read since the last frame ; `wait` : or for something to be.
static void take_results(int wait)
{
    SDL_LockMutex(lock);

    while (wait && result_count == 0)
    {
        SDL_WaitCondition(read_one, lock);
    }

    for (int n = 0; result_count > 0 && n < header->node_count; n++)
    {
        if (has_result[n])
        {
            nodes[n].data = results[n];
            nodes[n].state = results[n] ? PROXY_READ : PROXY_FAILED;
            results[n] = NULL;
            has_result[n] = 0;
            result_count--;
            request_count = 0; // these may still be in there : choose() asks again for the others
        }
    }

    SDL_UnlockMutex(lock);
}

// --- On the GPU ---------------------------------------------------------------------------------------------------

static void release_proxy(Node* node)
{
    if (node->mesh)
    {
        destroy_mesh(node->mesh);
    }

    if (node->light_uvs)
    {
        gpu_destroy_buffer(node->light_uvs);
    }

    if (node->light_rects)
    {
        gpu_destroy_buffer(node->light_rects);
    }

    for (int slot = 0; slot < HLOD_TEXTURE_COUNT; slot++)
    {
        if (node->textures[slot])
        {
            destroy_texture(node->textures[slot]);
            node->textures[slot] = NULL;
        }
    }

    SDL_free(node->data);
    memory -= node->memory;
    node->memory = 0;
    node->data = NULL;
    node->mesh = NULL;
    node->light_uvs = node->light_rects = NULL;
    node->state = node->state == PROXY_FAILED ? PROXY_FAILED : PROXY_NONE;
}

static Texture* create_texture(const HlodMesh* mesh, const HlodTexture* from)
{
    GpuTextureDesc desc;
    const uint8_t* level = (const uint8_t*)mesh + from->offset;
    SDL_zero(desc);

    if (from->offset == 0)
    {
        return NULL;
    }

    desc.width = from->width;
    desc.height = from->height;
    desc.format = (GpuFormat)from->format;
    desc.mip_count = from->mip_count;
    desc.usage = GPU_USAGE_SAMPLED;

    for (int i = 0; i < from->mip_count; i++)
    {
        desc.mips[i] = level;
        level += gpu_format_level_size(desc.format, SDL_max(1, from->width >> i), SDL_max(1, from->height >> i));
    }

    return gpu_create_texture(&desc);
}

static void create_proxy(Node* node, size_t size)
{
    const HlodMesh* data = node->data;
    const MeshVertex* vertices = (const MeshVertex*)((const uint8_t*)data + data->vertices);
    const uint32_t* indices = (const uint32_t*)((const uint8_t*)data + data->indices);
    int complete = 1;
    node->mesh = create_mesh(vertices, data->vertex_count, indices, data->index_count);
    node->vertex_count = data->vertex_count;
    node->index_count = data->index_count;
    node->opaque_index_count = data->opaque_index_count;
    node->emissive_scale = data->emissive_scale;

    for (int slot = 0; slot < HLOD_TEXTURE_COUNT; slot++)
    {
        node->textures[slot] = create_texture(data, &data->textures[slot]);
        complete = complete && (node->textures[slot] || data->textures[slot].offset == 0);
    }

    if (node->textures[HLOD_LIGHT] && data->light_rects)
    {
        float* uvs = SDL_malloc(sizeof(float) * 2 * (size_t)data->vertex_count);

        for (int v = 0; uvs && v < data->vertex_count; v++)
        {
            uvs[v * 2] = vertices[v].u;
            uvs[v * 2 + 1] = vertices[v].v;
        }

        node->light_uvs = uvs ? gpu_create_buffer(uvs, sizeof(float) * 2 * (size_t)data->vertex_count) : NULL;
        node->light_rects = gpu_create_buffer((const uint8_t*)data + data->light_rects, sizeof(uint16_t) * 4 * (size_t)data->vertex_count);
        complete = complete && node->light_uvs && node->light_rects;
        SDL_free(uvs);
    }

    node->memory = size;
    memory += size;

    if (!node->mesh || !complete)
    {
        node->state = PROXY_FAILED;
        release_proxy(node);
        return;
    }

    SDL_free(node->data);
    node->data = NULL;
    node->state = PROXY_READY;
}

// --- The tree -----------------------------------------------------------------------------------------------------

static uint32_t member_hash(uint64_t key, int part)
{
    uint64_t hash = (key ^ (uint64_t)(uint32_t)part * 0x9E3779B97F4A7C15ull) * 0xFF51AFD7ED558CCDull;
    return (uint32_t)(hash >> 32);
}

static void index_members(void)
{
    const HlodMember* members = hlod_members(header);
    uint32_t size = 64;

    while (size < (uint32_t)header->member_count * 2)
    {
        size *= 2;
    }

    member_table = SDL_malloc(sizeof(int) * size);
    member_table_mask = size - 1;
    SDL_memset(member_table, 0xFF, sizeof(int) * size);

    for (int m = 0; m < header->member_count; m++)
    {
        uint32_t slot = member_hash(members[m].object, members[m].part) & member_table_mask;

        while (member_table[slot] >= 0)
        {
            slot = (slot + 1) & member_table_mask;
        }

        member_table[slot] = m;
    }
}

// The old nodes' proxies, for the new ones that are the same. Both are in the same order, whatever was added or removed.
static void keep_proxies(const HlodHeader* old_header, Node* old_nodes)
{
    uint32_t size = 64;

    while (size < (uint32_t)old_header->node_count * 2)
    {
        size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * size);
    SDL_memset(table, 0xFF, sizeof(int) * size);

    for (int n = 0; n < old_header->node_count; n++)
    {
        uint32_t slot = member_hash(hlod_nodes(old_header)[n].content, 0) & (size - 1);

        while (table[slot] >= 0)
        {
            slot = (slot + 1) & (size - 1);
        }

        table[slot] = n;
    }

    for (int n = 0; n < header->node_count; n++)
    {
        uint64_t content = hlod_nodes(header)[n].content;

        for (uint32_t slot = member_hash(content, 0) & (size - 1); table[slot] >= 0; slot = (slot + 1) & (size - 1))
        {
            Node* old = &old_nodes[table[slot]];

            if (hlod_nodes(old_header)[table[slot]].content == content && old->state == PROXY_READY)
            {
                nodes[n] = *old;
                nodes[n].present = 0;
                SDL_zerop(old);
                break;
            }
        }
    }

    SDL_free(table);
}

void scene_hlod_set(const SceneHlodSource* new_source)
{
    HlodHeader* old_header = header;
    Node* old_nodes = nodes;
    scene_hlod_detach();
    SDL_free(member_present);
    SDL_free(member_nodes);
    SDL_free(member_table);
    SDL_free(draws);
    header = NULL;
    nodes = NULL;
    member_present = NULL;
    member_nodes = NULL;
    member_table = NULL;
    draws = NULL;
    draw_count = 0;
    grid = NULL;
    SDL_zero(stats);

    if (new_source)
    {
        size_t size = hlod_header_size(new_source->header);
        header = SDL_malloc(size);
        SDL_memcpy(header, new_source->header, size);
        nodes = SDL_calloc((size_t)SDL_max(1, header->node_count), sizeof(Node));
        member_present = SDL_calloc((size_t)SDL_max(1, header->member_count), 1);
        member_nodes = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, header->member_count));
        draws = SDL_malloc(sizeof(SceneHlodDraw) * 2 * (size_t)SDL_max(1, header->node_count));
        index_members();

        for (int n = 0; n < header->node_count; n++)
        {
            const HlodNode* node = &hlod_nodes(header)[n];
            nodes[n].cell = -1;

            for (int m = 0; m < node->member_count; m++)
            {
                member_nodes[node->first_member + m] = n;
            }
        }

        if (old_header)
        {
            keep_proxies(old_header, old_nodes);
        }

        attach(new_source);
    }

    for (int n = 0; old_header && n < old_header->node_count; n++)
    {
        release_proxy(&old_nodes[n]);
    }

    SDL_free(old_header);
    SDL_free(old_nodes);
}

int scene_hlod_active(void)
{
    return header != NULL;
}

int scene_hlod_enter(uint64_t object_key, int part)
{
    const HlodMember* members = header ? hlod_members(header) : NULL;

    for (uint32_t slot = member_hash(object_key, part) & member_table_mask; header && member_table[slot] >= 0; slot = (slot + 1) & member_table_mask)
    {
        int m = member_table[slot];

        // Two objects may be the same, at the same place.
        if (members[m].object == object_key && members[m].part == part && !member_present[m])
        {
            member_present[m] = 1;
            nodes[member_nodes[m]].present++;
            return m;
        }
    }

    return -1;
}

void scene_hlod_leave(int member)
{
    if (header && member >= 0 && member < header->member_count && member_present[member])
    {
        member_present[member] = 0;
        nodes[member_nodes[member]].present--;
    }
}

void scene_hlod_leave_all(void)
{
    if (header)
    {
        SDL_memset(member_present, 0, (size_t)header->member_count);

        for (int n = 0; n < header->node_count; n++)
        {
            nodes[n].present = 0;
        }
    }
}

// --- What's drawn -------------------------------------------------------------------------------------------------

// Where the nodes' objects come from, if the world is partitioned.
static void find_cells(void)
{
    const WorldGrid* current = scene_streaming_grid();

    if (current == grid)
    {
        return;
    }

    grid = current;

    for (int n = 0; n < header->node_count; n++)
    {
        const HlodNode* node = &hlod_nodes(header)[n];
        WorldCellCoord coord = { node->x, node->y, node->z, node->level };
        nodes[n].cell = grid && node->member_count > 0 ? world_find_cell(grid, coord) : -1;
    }
}

static int is_displayable(const HlodNode* node, const Node* state)
{
    return node->kind == HLOD_NODE_EMPTY || (node->kind == HLOD_NODE_PROXY && state->state == PROXY_READY) || state->is_complete;
}

// From the finest to the coarsest : which ones can be drawn as their contents, and which ones must be.
static void check_contents(void)
{
    for (int n = header->node_count - 1; n >= 0; n--)
    {
        const HlodNode* node = &hlod_nodes(header)[n];
        Node* state = &nodes[n];
        int is_in = state->cell < 0 || scene_streaming_cell(state->cell) == SCENE_CELL_IN;
        state->is_complete = is_in;
        state->is_changed = is_in && state->present < node->member_count;

        for (int c = node->first_child; c < node->first_child + node->child_count; c++)
        {
            state->is_complete = state->is_complete && is_displayable(&hlod_nodes(header)[c], &nodes[c]);
            state->is_changed = state->is_changed || nodes[c].is_changed;
        }
    }
}

// How much its proxy would differ from what it stands for, in pixels : relative to what's allowed, 1 is the limit.
static float visible_error(const HlodNode* node, const SceneView* view, const double eye[3])
{
    // The same on any screen : what's allowed is for one of 1080 pixels.
    float scale = 540.0f * SDL_fabsf(view->projection.m[5]);
    float distance = view->orthographic ? 1.0f : SDL_max(hlod_node_distance(node, eye), 0.01f);
    return node->error * scale / (distance * SDL_max(header->settings.pixel_error, 0.01f));
}

// Where its objects may soon leave a partitioned world, if they haven't : the distance it was built for, or about.
static int is_far(const HlodNode* node, const double eye[3])
{
    return hlod_node_distance(node, eye) * READ_RATIO > header->settings.distance * (float)(1 << node->level);
}

static void want(int n, float urgency, Request* wanted, int* wanted_count)
{
    Node* state = &nodes[n];
    state->last_used = frame;

    if (state->state != PROXY_NONE || !has_source)
    {
        return;
    }

    // The most urgent ones, sorted.
    int i = SDL_min(*wanted_count, MAX_REQUESTS - 1);

    if (*wanted_count == MAX_REQUESTS && wanted[i].urgency >= urgency)
    {
        return;
    }

    for (; i > 0 && wanted[i - 1].urgency < urgency; i--)
    {
        wanted[i] = wanted[i - 1];
    }

    wanted[i].node = n;
    wanted[i].urgency = urgency;
    *wanted_count = SDL_min(*wanted_count + 1, MAX_REQUESTS);
}

// Chooses, and asks for the proxies that are missing. Returns how many should be drawn right now, but aren't there.
static int choose(const SceneView* view)
{
    const double eye[3] = { view->origin.x + view->eye.x, view->origin.y + view->eye.y, view->origin.z + view->eye.z };
    Request wanted[MAX_REQUESTS];
    int wanted_count = 0;
    int missing = 0;
    check_contents();

    for (int n = 0; n < header->node_count; n++)
    {
        const HlodNode* node = &hlod_nodes(header)[n];
        Node* state = &nodes[n];
        const Node* parent = node->parent >= 0 ? &nodes[node->parent] : NULL;
        int was_close = state->is_close;
        float error = mode == SCENE_HLOD_LEVEL ? (node->level > mode_level ? 1e6f : 0.0f) : visible_error(node, view, eye);
        state->visible_error = error;
        state->is_expanded = mode == SCENE_HLOD_OFF;
        state->is_close = 0;

        if (mode == SCENE_HLOD_OFF)
        {
            continue;
        }

        // Its proxy will be needed soon, or was until a while ago : around where it takes over from its contents, and
        // gives way to its parent's. In a partitioned world, its contents may not be there, or leave.
        float parent_error = parent && !parent->is_changed ? parent->visible_error : 1e6f;
        int is_needed = error < READ_RATIO || !state->is_complete || (grid && is_far(node, eye));
        int is_useful = node->kind == HLOD_NODE_PROXY && (!state->is_changed || !state->is_complete || state->cell >= 0);

        if (is_useful && is_needed && parent_error * READ_RATIO > 1.0f)
        {
            want(n, parent_error, wanted, &wanted_count); // the closest ones first, for their size
        }

        if (parent && !parent->is_expanded)
        {
            continue; // a proxy above is drawn
        }

        int has_proxy = node->kind == HLOD_NODE_EMPTY || (node->kind == HLOD_NODE_PROXY && state->state == PROXY_READY);
        state->is_close = error > (was_close ? COLLAPSE_RATIO : 1.0f);
        int expand = state->is_close || state->is_changed || node->kind == HLOD_NODE_OPEN;
        int should_wait = is_useful && !has_proxy && state->state != PROXY_FAILED && (!expand || !state->is_complete);

        if (should_wait)
        {
            want(n, 1e9f + (float)node->level, wanted, &wanted_count);
            missing++;
        }

        state->is_expanded = has_proxy ? expand && state->is_complete : 1;
    }

    if (has_source)
    {
        SDL_LockMutex(lock);
        SDL_memcpy(requests, wanted, sizeof(Request) * (size_t)wanted_count);
        request_count = wanted_count;
        SDL_SignalCondition(wake);
        SDL_UnlockMutex(lock);
    }

    stats.loading = wanted_count;

    for (int n = 0; n < header->node_count; n++)
    {
        stats.loading += nodes[n].state == PROXY_READ; // not on the GPU yet
    }

    return missing;
}

static void upload(uint64_t deadline)
{
    for (int n = 0; n < header->node_count; n++)
    {
        if (nodes[n].state == PROXY_READ)
        {
            create_proxy(&nodes[n], (size_t)hlod_nodes(header)[n].size);

            if (SDL_GetPerformanceCounter() > deadline)
            {
                return;
            }
        }
    }
}

// The least recently useful ones, when there are too many of them.
static void release_unused(void)
{
    while (memory > MAX_MEMORY)
    {
        int oldest = -1;

        for (int n = 0; n < header->node_count; n++)
        {
            if (nodes[n].state == PROXY_READY && nodes[n].last_used < frame && (oldest < 0 || nodes[n].last_used < nodes[oldest].last_used))
            {
                oldest = n;
            }
        }

        if (oldest < 0)
        {
            return;
        }

        release_proxy(&nodes[oldest]);
    }
}

static void add_draw(const HlodNode* node, const Node* state, int first_index, int index_count, float alpha_cutoff)
{
    static const float colors[HLOD_MAX_LEVELS][3] = {
        { 0.3f, 1.0f, 0.3f }, { 1.0f, 0.9f, 0.2f }, { 1.0f, 0.5f, 0.1f }, { 1.0f, 0.2f, 0.2f },
        { 1.0f, 0.3f, 0.9f }, { 0.6f, 0.3f, 1.0f }, { 0.3f, 0.5f, 1.0f }, { 0.3f, 1.0f, 1.0f }
    };

    if (index_count == 0)
    {
        return;
    }

    SceneHlodDraw* draw = &draws[draw_count++];
    SDL_zerop(draw);
    draw->mesh = state->mesh;
    draw->first_index = first_index;
    draw->index_count = index_count;
    draw->level = node->level;
    SDL_memcpy(draw->corner, node->corner, sizeof(draw->corner));
    SDL_memcpy(draw->bounds, node->bounds, sizeof(draw->bounds));

    PbrMaterial* material = &draw->material;
    render3d_default_material(material);
    material->metallic = 1.0f; // the texture's
    material->roughness = 1.0f;
    material->alpha_cutoff = alpha_cutoff;
    material->ignore_vertex_color = 1;
    material->base_color_texture = state->textures[HLOD_BASE_COLOR];
    material->normal_texture = state->textures[HLOD_NORMAL];
    material->metallic_roughness_texture = state->textures[HLOD_SURFACE];
    material->occlusion_texture = state->textures[HLOD_SURFACE];
    material->emissive_texture = state->textures[HLOD_EMISSIVE];

    for (int c = 0; c < 3; c++)
    {
        material->emissive[c] = state->textures[HLOD_EMISSIVE] ? state->emissive_scale : 0.0f;
        material->base_color[c] = mode_colors ? colors[node->level % HLOD_MAX_LEVELS][c] : 1.0f;
    }

    if (state->light_uvs && alpha_cutoff == 0.0f)
    {
        draw->has_lightmap = 1;
        draw->lightmap.texture = state->textures[HLOD_LIGHT];
        draw->lightmap.uvs = state->light_uvs;
        draw->lightmap.rects = state->light_rects;
        draw->lightmap.scale_offset[0] = draw->lightmap.scale_offset[1] = 1.0f;
    }
}

static void list_draws(void)
{
    draw_count = 0;
    stats.proxies = 0;
    stats.triangles = 0;
    stats.replaced = 0;

    for (int n = 0; n < header->node_count; n++)
    {
        const HlodNode* node = &hlod_nodes(header)[n];
        const Node* state = &nodes[n];

        if (!state->is_expanded)
        {
            stats.replaced += state->present;
        }

        // The first ones from the top that aren't expanded.
        if (!state->is_expanded && state->state == PROXY_READY && (node->parent < 0 || nodes[node->parent].is_expanded))
        {
            add_draw(node, state, 0, state->opaque_index_count, 0.0f);
            add_draw(node, state, state->opaque_index_count, state->index_count - state->opaque_index_count, PROXY_ALPHA_CUTOFF);
            stats.proxies++;
            stats.triangles += state->index_count / 3;
        }
    }

    stats.memory = memory;
}

void scene_hlod_update(const SceneView* view, int wait)
{
    if (!header)
    {
        return;
    }

    frame++;
    find_cells();
    uint64_t deadline = SDL_GetPerformanceCounter() + (uint64_t)(UPLOAD_MILLISECONDS * 0.001 * (double)SDL_GetPerformanceFrequency());

    if (has_source)
    {
        take_results(0);
    }

    upload(wait ? UINT64_MAX : deadline);

    for (int missing = choose(view); missing > 0 && wait && has_source; missing = choose(view))
    {
        take_results(1);
        upload(UINT64_MAX);
    }

    release_unused();
    list_draws();
}

int scene_hlod_replaced(int member)
{
    return header && member >= 0 && !nodes[member_nodes[member]].is_expanded;
}

int scene_hlod_draws(const SceneHlodDraw** out_draws)
{
    *out_draws = draws;
    return header ? draw_count : 0;
}

void scene_hlod_set_mode(SceneHlodMode new_mode, int level, int colors)
{
    mode = new_mode;
    mode_level = level;
    mode_colors = colors;
}

void scene_hlod_get_stats(SceneHlodStats* out_stats)
{
    *out_stats = stats;
}
