// Loads a pack's entries while the game is being played : a thread reads and decompresses them, the main one only hands
// them to the GPU, for as long as it's given. And the cells of a partitioned world (scene/scene_streaming.h).

#include <stdio.h>

#include "assets/material.h"
#include "assets/pak_internal.h"
#include "script/script_registry.h"
#include "debug.h"

#define READ_SIZE (8ull << 20)        // at once, at most
#define READ_GAP (256ull << 10)       // of the file, read for nothing rather than skipped
#define MAX_READ_AHEAD (256ull << 20) // decompressed, and waiting for the main thread
#define UNUSED_TIME 2000              // milliseconds : who turns around finds it still there
#define RELEASED_AT_ONCE 16           // a frame

// --- The reading thread -------------------------------------------------------------------------------

static struct
{
    SDL_Thread* thread;
    SDL_Mutex* lock;
    SDL_Condition* wanted;   // there's something to read
    SDL_Condition* arrived;  // something was read
    SDL_IOStream* file;      // its own : the main thread reads too
    int* queue;              // entries, from `first`. Those no longer READ_QUEUED are skipped
    int first;
    int count;
    int capacity;
    uint64_t ahead;          // bytes
    int is_starving;         // the main thread waits for what's still in the queue, however much is ahead
    int quits;
} reader;

static int* unused;
static int unused_count;
static int unused_capacity;
static uint32_t last_mark;

static int grow(int** array, int* capacity, int count)
{
    if (count <= *capacity)
    {
        return 1;
    }

    int grown_capacity = SDL_max(count, SDL_max(256, *capacity * 2));
    int* grown = SDL_realloc(*array, sizeof(int) * (size_t)grown_capacity);

    if (!grown)
    {
        return 0;
    }

    *array = grown;
    *capacity = grown_capacity;
    return 1;
}

// The next entries of the queue that follow each other in the file. Under the lock.
static int next_run(int* out_indices, int max)
{
    int count = 0;
    uint64_t begin = 0;
    uint64_t end = 0;

    while (reader.count > 0 && count < max)
    {
        int index = reader.queue[reader.first];
        const PakEntry* entry = &pak.entries[index];

        if (pak.slots[index].read == READ_QUEUED)
        {
            if (count > 0 && (entry->offset < end || entry->offset - end > READ_GAP || entry->offset + entry->packed_size - begin > READ_SIZE))
            {
                break;
            }

            begin = count > 0 ? begin : entry->offset;
            end = entry->offset + entry->packed_size;
            pak.slots[index].read = READ_BUSY;
            out_indices[count++] = index;
        }

        reader.first++;
        reader.count--;
    }

    return count;
}

static int SDLCALL read_entries(void* context)
{
    int run[256];
    uint8_t* packed = NULL;
    uint64_t packed_capacity = 0;
    (void)context;

    SDL_LockMutex(reader.lock);

    while (!reader.quits)
    {
        int count = reader.ahead < MAX_READ_AHEAD || reader.is_starving ? next_run(run, (int)SDL_arraysize(run)) : 0;
        reader.is_starving = 0;

        if (count == 0)
        {
            SDL_WaitCondition(reader.wanted, reader.lock);
            continue;
        }

        SDL_UnlockMutex(reader.lock);

        const PakEntry* first = &pak.entries[run[0]];
        const PakEntry* last = &pak.entries[run[count - 1]];
        uint64_t size = last->offset + last->packed_size - first->offset;

        if (size > packed_capacity)
        {
            SDL_free(packed);
            packed = SDL_malloc((size_t)size);
            packed_capacity = packed ? size : 0;
        }

        int is_read = packed && pak_read_at(reader.file, first->offset, packed, size);

        for (int i = 0; i < count; i++)
        {
            const PakEntry* entry = &pak.entries[run[i]];
            PakSlot* slot = &pak.slots[run[i]];
            void* data = is_read ? SDL_malloc((size_t)SDL_max(1, entry->size)) : NULL;

            if (data && !pak_unpack(entry, packed + (entry->offset - first->offset), data))
            {
                SDL_free(data);
                data = NULL;
            }

            SDL_LockMutex(reader.lock);

            if (slot->is_dropped)
            {
                SDL_free(data);
                slot->is_dropped = 0;
                slot->read = READ_NONE;
            }
            else
            {
                slot->data = data;
                slot->read = READ_DONE;
                reader.ahead += entry->size;
            }

            SDL_BroadcastCondition(reader.arrived);
            SDL_UnlockMutex(reader.lock);
        }

        SDL_LockMutex(reader.lock);
    }

    SDL_UnlockMutex(reader.lock);
    SDL_free(packed);
    return 0;
}

int pak_stream_open(void)
{
    SDL_zero(reader);
    reader.lock = SDL_CreateMutex();
    reader.wanted = SDL_CreateCondition();
    reader.arrived = SDL_CreateCondition();
    reader.file = SDL_IOFromFile(pak.path, "rb");
    reader.thread = reader.lock && reader.wanted && reader.arrived && reader.file ? SDL_CreateThread(read_entries, "pak", NULL) : NULL;
    return reader.thread != NULL;
}

void pak_stream_close(void)
{
    if (reader.thread)
    {
        SDL_LockMutex(reader.lock);
        reader.quits = 1;
        SDL_SignalCondition(reader.wanted);
        SDL_UnlockMutex(reader.lock);
        SDL_WaitThread(reader.thread, NULL);
    }

    if (reader.file)
    {
        SDL_CloseIO(reader.file);
    }

    SDL_DestroyCondition(reader.wanted);
    SDL_DestroyCondition(reader.arrived);
    SDL_DestroyMutex(reader.lock);
    SDL_free(reader.queue);
    SDL_zero(reader);
    SDL_free(unused);
    unused = NULL;
    unused_count = unused_capacity = 0;
}

// Under the lock.
static void enqueue(int index)
{
    if (reader.first > 0 && reader.first + reader.count == reader.capacity)
    {
        SDL_memmove(reader.queue, reader.queue + reader.first, sizeof(int) * (size_t)reader.count);
        reader.first = 0;
    }

    if (grow(&reader.queue, &reader.capacity, reader.first + reader.count + 1))
    {
        reader.queue[reader.first + reader.count++] = index;
        pak.slots[index].read = READ_QUEUED;
    }
}

// What was read, if it was ; waited for if it's being read now. Under the lock. 1 : it's in out_data.
static int take_data(int index, void** out_data)
{
    PakSlot* slot = &pak.slots[index];

    while (slot->read == READ_BUSY)
    {
        SDL_WaitCondition(reader.arrived, reader.lock);
    }

    if (slot->read != READ_DONE)
    {
        return 0;
    }

    *out_data = slot->data;
    slot->data = NULL;
    slot->read = READ_NONE;
    reader.ahead -= pak.entries[index].size;
    SDL_SignalCondition(reader.wanted);
    return 1;
}

// --- Levels of textures and meshes ----------------------------------------------------------------------
//
// What a group asked for is read in its order, and so is this, one after the other : neither waits for long, as there's
// never much of this on its way.

static void request_level(void* context, int index)
{
    (void)context;
    SDL_LockMutex(reader.lock);

    if (pak.slots[index].read == READ_BUSY)
    {
        pak.slots[index].is_dropped = 0; // it was being read for nothing
    }
    else if (pak.slots[index].read == READ_NONE)
    {
        enqueue(index);
    }

    SDL_SignalCondition(reader.wanted);
    SDL_UnlockMutex(reader.lock);
}

static int take_level(void* context, int index, int wait, void** out_data)
{
    PakSlot* slot = &pak.slots[index];
    (void)context;
    SDL_LockMutex(reader.lock);

    while (wait && slot->read == READ_QUEUED)
    {
        reader.is_starving = 1;
        SDL_SignalCondition(reader.wanted);
        SDL_WaitCondition(reader.arrived, reader.lock);
    }

    int result = slot->read == READ_NONE ? -1 : wait || slot->read == READ_DONE ? take_data(index, out_data) : 0;
    SDL_UnlockMutex(reader.lock);
    return result == 1 && !*out_data ? -1 : result;
}

// Nobody wants what was read, or is going to be. SDL_free() what it returns, outside the lock.
static void* forget_data(int index)
{
    PakSlot* slot = &pak.slots[index];
    void* data = NULL;

    if (slot->read == READ_BUSY)
    {
        slot->is_dropped = 1;
    }
    else if (slot->read == READ_DONE)
    {
        take_data(index, &data);
    }

    slot->read = slot->read == READ_QUEUED ? READ_NONE : slot->read;
    return data;
}

static void cancel_level(void* context, int index)
{
    (void)context;
    SDL_LockMutex(reader.lock);
    void* data = forget_data(index);
    SDL_UnlockMutex(reader.lock);
    SDL_free(data);
}

const AssetStreamingSource* pak_level_source(void)
{
    static const AssetStreamingSource source = { NULL, request_level, take_level, cancel_level };
    return &source;
}

// --- Groups -------------------------------------------------------------------------------------------

static void use(int index)
{
    PakSlot* slot = &pak.slots[index];

    if (slot->users++ == 0 && slot->state == SLOT_EMPTY)
    {
        SDL_LockMutex(reader.lock);
        slot->is_dropped = 0;
        SDL_UnlockMutex(reader.lock);
    }
}

static void stop_using(int index)
{
    PakSlot* slot = &pak.slots[index];

    if (--slot->users > 0)
    {
        return;
    }

    if (slot->state == SLOT_EMPTY)
    {
        SDL_LockMutex(reader.lock);
        void* data = forget_data(index);
        SDL_UnlockMutex(reader.lock);
        SDL_free(data);
        return;
    }

    slot->unused_since = SDL_GetTicks();

    if (!slot->is_unused && grow(&unused, &unused_capacity, unused_count + 1))
    {
        slot->is_unused = 1;
        unused[unused_count++] = index;
    }
}

PakGroup* pak_group_create(const int* roots, int count)
{
    PakGroup* group = SDL_calloc(1, sizeof(PakGroup));
    int capacity = 0;
    last_mark++;

    for (int i = 0; group && i < count; i++)
    {
        if (roots[i] >= 0 && pak.slots[roots[i]].mark != last_mark && grow(&group->entries, &capacity, group->count + 1))
        {
            pak.slots[roots[i]].mark = last_mark;
            group->entries[group->count++] = roots[i];
        }
    }

    for (int i = 0; group && i < group->count; i++)
    {
        const PakEntry* entry = &pak.entries[group->entries[i]];

        for (uint32_t k = 0; k < entry->link_count; k++)
        {
            int linked = (int)pak.links[entry->first_link + k];

            if (pak.slots[linked].mark != last_mark && grow(&group->entries, &capacity, group->count + 1))
            {
                pak.slots[linked].mark = last_mark;
                group->entries[group->count++] = linked;
            }
        }
    }

    if (!group)
    {
        return NULL;
    }

    int kept = 0;

    for (int i = 0; i < group->count; i++)
    {
        if (!pak_is_skipped(pak.entries[group->entries[i]].kind))
        {
            group->entries[kept++] = group->entries[i];
        }
    }

    group->count = kept;
    SDL_qsort(group->entries, (size_t)group->count, sizeof(int), pak_compare_loads);

    for (int i = 0; i < group->count; i++)
    {
        use(group->entries[i]);
    }

    return group;
}

// All of it, now : what the thread has or is reading comes from it, the rest is read here.
static void load_now(PakGroup* group)
{
    int* missing = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, group->count));
    int missing_count = 0;

    for (int i = group->next; missing && i < group->count; i++)
    {
        PakSlot* slot = &pak.slots[group->entries[i]];

        if (slot->state == SLOT_EMPTY)
        {
            SDL_LockMutex(reader.lock);

            if (slot->read == READ_NONE || slot->read == READ_QUEUED)
            {
                slot->read = READ_NONE;
                missing[missing_count++] = group->entries[i];
            }

            SDL_UnlockMutex(reader.lock);
        }
    }

    // In the group's order, for what depends on something the thread has.
    for (int i = group->next; i < group->count; i++)
    {
        void* data = NULL;
        SDL_LockMutex(reader.lock);
        int is_taken = pak.slots[group->entries[i]].state == SLOT_EMPTY && pak.slots[group->entries[i]].read != READ_NONE && take_data(group->entries[i], &data);
        SDL_UnlockMutex(reader.lock);

        if (is_taken)
        {
            pak_finish_entry(group->entries[i], data);
        }
    }

    pak_load_entries(missing, missing_count);
    SDL_free(missing);
    group->next = group->count;
}

int pak_group_load(PakGroup* group, uint64_t deadline)
{
    if (deadline == UINT64_MAX)
    {
        load_now(group);
        return 1;
    }

    // The first time : all of it is asked for.
    if (group->next == 0)
    {
        SDL_LockMutex(reader.lock);

        for (int i = 0; i < group->count; i++)
        {
            if (pak.slots[group->entries[i]].state == SLOT_EMPTY && pak.slots[group->entries[i]].read == READ_NONE)
            {
                enqueue(group->entries[i]);
            }
        }

        SDL_SignalCondition(reader.wanted);
        SDL_UnlockMutex(reader.lock);
    }

    while (group->next < group->count)
    {
        int index = group->entries[group->next];

        if (pak.slots[index].state == SLOT_EMPTY)
        {
            void* data = NULL;

            if (SDL_GetPerformanceCounter() >= deadline)
            {
                return 0;
            }

            SDL_LockMutex(reader.lock);
            int is_taken = pak.slots[index].read == READ_DONE && take_data(index, &data);

            if (!is_taken && reader.ahead >= MAX_READ_AHEAD)
            {
                reader.is_starving = 1;
                SDL_SignalCondition(reader.wanted);
            }

            SDL_UnlockMutex(reader.lock);

            if (!is_taken)
            {
                return 0;
            }

            pak_finish_entry(index, data);
        }

        group->next++;
    }

    return 1;
}

void pak_group_free(PakGroup* group)
{
    if (!group)
    {
        return;
    }

    for (int i = 0; i < group->count; i++)
    {
        stop_using(group->entries[i]);
    }

    SDL_free(group->entries);
    SDL_free(group);
}

void pak_demand(int index)
{
    PakSlot* slot = &pak.slots[index];
    void* data = NULL;

    SDL_LockMutex(reader.lock);
    int is_taken = take_data(index, &data);
    slot->read = READ_NONE;
    SDL_UnlockMutex(reader.lock);

    if (is_taken)
    {
        pak_finish_entry(index, data);
    }
    else
    {
        pak_load_entries(&index, 1);
    }

    if (slot->users == 0)
    {
        slot->users++;
        slot->is_pinned = 1;
    }
}

void pak_unpin_all(void)
{
    for (int i = 0; i < pak.entry_count; i++)
    {
        if (pak.slots[i].is_pinned)
        {
            pak.slots[i].is_pinned = 0;
            stop_using(i);
        }
    }
}

void pak_release_unused(int all)
{
    uint64_t now = SDL_GetTicks();
    int kept = 0;
    int released = 0;

    for (int i = 0; i < unused_count; i++)
    {
        int index = unused[i];
        PakSlot* slot = &pak.slots[index];

        if (slot->users > 0)
        {
            slot->is_unused = 0;
        }
        else if (all || (released < RELEASED_AT_ONCE && now - slot->unused_since >= UNUSED_TIME))
        {
            slot->is_unused = 0;
            pak_empty_slot(index);
            released++;
        }
        else
        {
            unused[kept++] = index;
        }
    }

    unused_count = kept;
}

// --- A partitioned world ------------------------------------------------------------------------------

static WorldGrid grid;
static PakWorld* world;     // its entry
static PakGroup** cells;    // per cell of the grid ; NULL : not loaded, nor asked for
static int* cell_entries;   // the same : 0 : not looked for yet ; or its entry + 1
static SceneWorld scene_world;

static int cell_entry(int cell)
{
    if (!cell_entries[cell])
    {
        char name[SCENE_PATH_SIZE + 16];
        SDL_snprintf(name, sizeof(name), "%s@%d", pak.scene, cell);
        cell_entries[cell] = pak_find_entry(pak_key(PAK_CELL, name)) + 1;
    }

    return cell_entries[cell] - 1;
}

static int world_load(void* context, int cell, uint64_t deadline)
{
    (void)context;

    if (!cells[cell])
    {
        int entry = cell_entry(cell);
        cells[cell] = entry >= 0 ? pak_group_create(&entry, 1) : NULL;
    }

    if (!cells[cell])
    {
        return -1;
    }

    return !pak_group_load(cells[cell], deadline) ? 0 : pak.slots[cell_entry(cell)].value ? 1 : -1;
}

static const SceneObject* world_objects(void* context, int cell)
{
    (void)context;
    return pak.slots[cell_entry(cell)].value;
}

static void world_release(void* context, int cell)
{
    (void)context;
    pak_group_free(cells[cell]);
    cells[cell] = NULL;
}

typedef struct
{
    int entries[64];
    int count;
} Roots;

static void add_root(Roots* roots, PakKind kind, const char* name)
{
    int index = name[0] && roots->count < (int)SDL_arraysize(roots->entries) ? pak_find_entry(pak_key(kind, name)) : -1;

    if (index >= 0)
    {
        roots->entries[roots->count++] = index;
    }
}

// Its collision geometry included : its body may be anything, a script decides.
static void add_model(Roots* roots, const char* path)
{
    add_root(roots, PAK_MODEL, path);
    add_root(roots, PAK_COLLISION_MESH, path);
    add_root(roots, PAK_COLLISION_HULL, path);
}

static void add_surface(Roots* roots, const char* path)
{
    add_root(roots, material_is_asset(path) ? PAK_MATERIAL : PAK_TEXTURE_SRGB, path);
}

static void* world_hold(void* context, const SceneObject* object)
{
    Roots roots;
    char path[SCENE_PATH_SIZE + 16];
    roots.count = 0;
    (void)context;

    if (object->mesh)
    {
        SDL_snprintf(path, sizeof(path), "%s#%u", pak.scene, object->mesh);
        add_root(&roots, PAK_LEVEL_MESH, path);
        add_root(&roots, PAK_COLLISION_MESH, path);
        add_root(&roots, PAK_COLLISION_HULL, path);
    }

    add_model(&roots, object->model);
    add_root(&roots, PAK_SPRITE, object->sprite);
    add_root(&roots, PAK_TILEMAP, object->tilemap);
    add_root(&roots, PAK_TERRAIN, object->terrain);
    add_root(&roots, PAK_IMPOSTOR, object->impostor);
    add_root(&roots, PAK_AUDIO, object->audio);
    add_root(&roots, PAK_PHYSICS_MATERIAL, object->physics_material);

    if (object->override_material)
    {
        add_surface(&roots, object->material);
        add_root(&roots, PAK_TEXTURE_SRGB, object->albedo_texture);
        add_root(&roots, PAK_TEXTURE, object->normal_texture);
        add_root(&roots, PAK_TEXTURE, object->metallic_roughness_texture);
    }

    for (int s = 0; s < scene_object_script_count(object); s++)
    {
        int position = 0;

        for (const ScriptProperty* property; (property = script_next_asset(&object->scripts[s], &position, path)) != NULL; )
        {
            switch (property->asset)
            {
            case SCRIPT_ASSET_MODEL: add_model(&roots, path); break;
            case SCRIPT_ASSET_SPRITE: add_root(&roots, PAK_SPRITE, path); break;
            case SCRIPT_ASSET_TEXTURE: add_root(&roots, PAK_TEXTURE_SRGB, path); break;
            case SCRIPT_ASSET_AUDIO: add_root(&roots, PAK_AUDIO, path); break;
            case SCRIPT_ASSET_MATERIAL: add_surface(&roots, path); break;
            case SCRIPT_ASSET_TILEMAP: add_root(&roots, PAK_TILEMAP, path); break;
            case SCRIPT_ASSET_SKYBOX: add_root(&roots, PAK_ENVIRONMENT, path); break;
            default: break;
            }
        }
    }

    return roots.count > 0 ? pak_group_create(roots.entries, roots.count) : NULL;
}

static int world_held(void* context, void* hold, uint64_t deadline)
{
    (void)context;
    return pak_group_load(hold, deadline);
}

static void world_drop(void* context, void* hold)
{
    (void)context;
    pak_group_free(hold);
}

static void world_update(void* context)
{
    (void)context;
    pak_release_unused(0);
}

void pak_close_world(void)
{
    for (int i = 0; world && i < grid.cell_count; i++)
    {
        pak_group_free(cells[i]);
    }

    SDL_free(cells);
    SDL_free(cell_entries);
    SDL_free(world);
    world = NULL;
    cells = NULL;
    cell_entries = NULL;
    SDL_zero(grid);
}

void pak_open_world(void)
{
    world = pak_read_entry(pak_find_entry(pak_key(PAK_WORLD, pak.scene)));

    if (!world)
    {
        return;
    }

    grid.settings = world->settings;
    grid.cells = (const WorldCell*)((const uint8_t*)world + world->cells);
    grid.cell_count = world->cell_count;
    grid.object_count = world->object_count;
    cells = SDL_calloc((size_t)grid.cell_count + 1, sizeof(PakGroup*));
    cell_entries = SDL_calloc((size_t)grid.cell_count + 1, sizeof(int));

    SDL_zero(scene_world);
    scene_world.grid = &grid;
    scene_world.update = world_update;
    scene_world.load = world_load;
    scene_world.objects = world_objects;
    scene_world.release = world_release;
    scene_world.hold = world_hold;
    scene_world.held = world_held;
    scene_world.drop = world_drop;
    DEBUG_LOG("[pak] world of '%s' : %d cells, %u objects\n", pak.scene, grid.cell_count, grid.object_count);
}

const SceneWorld* pak_scene_world(void)
{
    return world ? &scene_world : NULL;
}
