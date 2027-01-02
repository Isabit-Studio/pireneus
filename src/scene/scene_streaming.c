#include "scene/scene_streaming.h"

#include <SDL3/SDL.h>
#include <lz4.h>
#include <stdio.h>

#include "scene/scene_runtime_internal.h"
#include "debug.h"

#define BUDGET_MS 1.5             // per frame, on the main thread
#define UNLOAD_DISTANCE 1.1f      // in load distances : what's at the limit doesn't come and go
#define ROAMING_INTERVAL 0.25     // seconds between two looks at what moves by itself
#define MAX_WANTED 8192
#define MAX_LOADING 16            // cells read ahead
#define SPAWN_RESERVE 256         // places in the scene that cells leave to scripts

// --- State --------------------------------------------------------------------------------------------

typedef enum
{
    CELL_LOADING,
    CELL_ENTERING,
    CELL_IN,
    CELL_LEAVING,
    CELL_FAILED
} CellState;

// A cell that's in the scene, or on its way in or out.
typedef struct
{
    int cell;
    CellState state;
    const SceneObject* objects; // all of the cell's
    int count;
    int* members;               // their index in the scene ; -1 : not there, or no longer the cell's
    int next;                   // the one to go on with, entering or leaving
    int is_wanted;
} ActiveCell;

typedef enum
{
    TRACK_NONE,                 // always in the scene, or nothing
    TRACK_CELL,                 // static : it comes and goes with its cell
    TRACK_ROAMING               // it goes by where it is
} TrackKind;

// What the scene's objects are to the world.
typedef struct
{
    uint8_t kind;               // TrackKind
    uint8_t level;              // how far it's seen from, as a cell of that level
    uint8_t needs_hold;         // what it uses may have changed
    int cell;                   // where it's from, and its place there ; -1 : a script made it
    int item;
    void* hold;
} Track;

// What roams, and isn't in the scene.
typedef struct
{
    double position[3];
    uint32_t world_id;
    uint32_t group;
    int cell;
    int item;
    uint8_t level;
    uint8_t is_gone;            // back in the scene, or forgotten : the next sort of the list drops it
    uint8_t is_untouched;       // as its cell has it
    int packed_size;
    void* packed;               // NULL : it's its cell's, which is there
    void* hold;
} Away;

typedef struct
{
    ObjectId object;
    float distance;
} Source;

static struct
{
    int active;
    SceneWorld world;

    ActiveCell* cells;
    int cell_count;
    int cell_capacity;
    int* slots;                 // per cell of the grid : its place in `cells`, + 1 ; 0 : none
    uint8_t* detached;          // a bit per world_id : not its cell's anymore (it roams, or was destroyed)

    Track tracks[SCENE_MAX_OBJECTS];

    Away* away;
    int away_count;
    int away_capacity;
    int* returning;             // indices in `away`, nearest first
    int returning_count;
    int returning_capacity;
    ObjectId leaving[SCENE_MAX_OBJECTS];
    int leaving_count;

    Source sources[SCENE_MAX_SOURCES];
    int source_count;
    WorldSource places[SCENE_MAX_SOURCES]; // where they were when it last looked around them
    int place_count;
    int must_look;
    double looked_at;           // seconds

    WorldWantedCell wanted[MAX_WANTED];
    int wanted_count;

    uint32_t revision;
    int is_full;                // this frame : nothing more can come
    int is_full_told;
    int objects;
    int started;
    float update_ms;
    float worst_ms;
} stream;

static double now_seconds(void)
{
    return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
}

static int is_past(uint64_t deadline)
{
    return deadline != UINT64_MAX && SDL_GetPerformanceCounter() >= deadline;
}

static int is_detached(uint32_t world_id)
{
    return world_id && (stream.detached[world_id >> 3] >> (world_id & 7) & 1);
}

static void set_detached(uint32_t world_id, int detached)
{
    if (world_id && world_id <= stream.world.grid->object_count)
    {
        uint8_t bit = (uint8_t)(1 << (world_id & 7));
        stream.detached[world_id >> 3] = (uint8_t)(detached ? stream.detached[world_id >> 3] | bit : stream.detached[world_id >> 3] & ~bit);
    }
}

static ActiveCell* find_active(int cell)
{
    return cell >= 0 && stream.slots[cell] ? &stream.cells[stream.slots[cell] - 1] : NULL;
}

static int is_there(const ActiveCell* cell)
{
    return cell && (cell->state == CELL_IN || cell->state == CELL_FAILED);
}

// --- What objects use ---------------------------------------------------------------------------------

static void* hold(const SceneObject* object)
{
    return stream.world.hold ? stream.world.hold(stream.world.context, object) : NULL;
}

static void drop(void* held)
{
    if (held)
    {
        stream.world.drop(stream.world.context, held);
    }
}

static int is_held(void* held, uint64_t deadline)
{
    return !held || stream.world.held(stream.world.context, held, deadline) != 0;
}

static void refresh_holds(void)
{
    for (int i = 0; i < play.scene->count; i++)
    {
        Track* track = &stream.tracks[i];

        if (track->needs_hold)
        {
            void* previous = track->hold;
            track->needs_hold = 0;
            track->hold = play.scene->objects[i].state != SCENE_OBJECT_DESTROYED ? hold(&play.scene->objects[i]) : NULL;
            is_held(track->hold, UINT64_MAX); // it's in the scene : it's needed now
            drop(previous);
        }
    }
}

// --- What's away --------------------------------------------------------------------------------------

static Away* add_away(const SceneObject* object, int cell, int item, int level)
{
    if (stream.away_count == stream.away_capacity)
    {
        int capacity = SDL_max(256, stream.away_capacity * 2);
        Away* grown = SDL_realloc(stream.away, sizeof(Away) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        stream.away = grown;
        stream.away_capacity = capacity;
    }

    Away* away = &stream.away[stream.away_count++];
    SDL_zerop(away);
    SDL_memcpy(away->position, object->position, sizeof(away->position));
    away->world_id = object->world_id;
    away->group = object->group;
    away->cell = cell;
    away->item = item;
    away->level = (uint8_t)level;
    return away;
}

// Mostly zeros : a hundred times smaller.
static int pack_away(Away* away, const SceneObject* object)
{
    char packed[LZ4_COMPRESSBOUND(sizeof(SceneObject))];
    int size = LZ4_compress_default((const char*)object, packed, (int)sizeof(SceneObject), (int)sizeof(packed));
    away->packed = size > 0 ? SDL_malloc((size_t)size) : NULL;

    if (!away->packed)
    {
        return 0;
    }

    SDL_memcpy(away->packed, packed, (size_t)size);
    away->packed_size = size;
    return 1;
}

// The object as it left. `storage` : where to put it, if it has to be. NULL : its cell is no longer there.
static const SceneObject* away_object(const Away* away, SceneObject* storage)
{
    if (away->packed)
    {
        int size = LZ4_decompress_safe(away->packed, (char*)storage, away->packed_size, (int)sizeof(SceneObject));
        return size == (int)sizeof(SceneObject) ? storage : NULL;
    }

    const ActiveCell* cell = find_active(away->cell);
    return cell && cell->objects ? &cell->objects[away->item] : NULL;
}

static void free_away(Away* away)
{
    SDL_free(away->packed);
    drop(away->hold);
    away->packed = NULL;
    away->hold = NULL;
    away->is_gone = 1;
}

static void sweep_away(void)
{
    int kept = 0;

    for (int i = 0; i < stream.away_count; i++)
    {
        if (!stream.away[i].is_gone)
        {
            stream.away[kept++] = stream.away[i];
        }
    }

    stream.away_count = kept;
}

// --- Objects in and out of the scene ------------------------------------------------------------------

// -1 : there's no room left.
static int place(const SceneObject* object, TrackKind kind, int cell, int item, int level)
{
    int index = play.used < SCENE_MAX_OBJECTS - SPAWN_RESERVE ? runtime_place(object) : -1;

    if (index < 0)
    {
        if (!stream.is_full_told)
        {
            printf("The scene is full : the world has too much within its load distance. At most %d objects are there at once.\n",
                SCENE_MAX_OBJECTS - SPAWN_RESERVE);
        }

        stream.is_full = stream.is_full_told = 1;
        return -1;
    }

    Track* track = &stream.tracks[index];
    SDL_zerop(track);
    track->kind = (uint8_t)kind;
    track->level = (uint8_t)level;
    track->cell = cell;
    track->item = item;
    stream.objects++;
    return index;
}

static void take_out(int index)
{
    Track* track = &stream.tracks[index];
    void* held = track->hold;
    SDL_zerop(track); // first : what comes next isn't something that happened to it
    track->cell = -1;
    stream.objects--;
    runtime_take_out(index);
    drop(held);
}

// Something that roams, too far from everything : it's remembered as it is.
static void send_away(int index)
{
    static SceneObject original;
    const SceneObject* object = &play.scene->objects[index];
    const Track* track = &stream.tracks[index];
    const ActiveCell* home = find_active(track->cell);
    Away* away = add_away(object, track->cell, track->item, track->level);

    if (!away || !pack_away(away, object))
    {
        return; // out of memory : it stays
    }

    away->group = 0; // that's only for the first time

    if (home && home->objects)
    {
        original = home->objects[track->item];
        away->is_untouched = SDL_memcmp(&original, object, sizeof(original)) == 0;
    }

    take_out(index);
}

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

// --- Where to look ------------------------------------------------------------------------------------

static int find_places(WorldSource out_places[SCENE_MAX_SOURCES])
{
    int count = 0;

    for (int i = 0; i < stream.source_count; i++)
    {
        int index = runtime_object_index(stream.sources[i].object);

        if (index < 0)
        {
            stream.sources[i--] = stream.sources[--stream.source_count];
            continue;
        }

        out_places[count].position = world_from_array(play.scene->objects[index].position);
        out_places[count++].distance = stream.sources[i].distance;
    }

    // Nobody says : what's seen.
    if (count == 0)
    {
        out_places[0].position = play.has_camera ? play.camera.eye : play.has_view ? world_add(play.view.origin, play.view.eye) :
            world_from_array(play.scene->view_target);
        out_places[0].distance = 0.0f;
        count = 1;
    }

    return count;
}

static int have_moved(const WorldSource* places, int count)
{
    double step = world_cell_size(&stream.world.grid->settings, 0) / 16.0;

    if (count != stream.place_count)
    {
        return 1;
    }

    for (int i = 0; i < count; i++)
    {
        if (places[i].distance != stream.places[i].distance || world_distance(places[i].position, stream.places[i].position) > step)
        {
            return 1;
        }
    }

    return 0;
}

static float point_distance(const double position[3], int level)
{
    const double box[6] = { position[0], position[1], position[2], position[0], position[1], position[2] };
    return world_box_distance(stream.world.grid, box, level, stream.places, stream.place_count);
}

static void set_state(ActiveCell* cell, CellState state)
{
    cell->state = state;
    cell->next = 0;
    stream.revision++;
}

static ActiveCell* add_active(int cell)
{
    if (stream.cell_count == stream.cell_capacity)
    {
        int capacity = SDL_max(64, stream.cell_capacity * 2);
        ActiveCell* grown = SDL_realloc(stream.cells, sizeof(ActiveCell) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        stream.cells = grown;
        stream.cell_capacity = capacity;
    }

    ActiveCell* added = &stream.cells[stream.cell_count++];
    SDL_zerop(added);
    added->cell = cell;
    added->state = CELL_LOADING;
    stream.slots[cell] = stream.cell_count;
    return added;
}

// None of its objects are in the scene anymore, but for those that roam.
static void remove_active(ActiveCell* cell)
{
    for (int i = 0; i < stream.away_count; i++)
    {
        Away* away = &stream.away[i];

        if (!away->is_gone && away->cell == cell->cell && (away->is_untouched || !away->packed))
        {
            set_detached(away->world_id, 0); // it will be there again with it
            free_away(away);
        }
    }

    stream.world.release(stream.world.context, cell->cell);
    SDL_free(cell->members);
    stream.slots[cell->cell] = 0;
    stream.cell_count--;
    stream.revision++;

    if (cell != &stream.cells[stream.cell_count])
    {
        *cell = stream.cells[stream.cell_count];
        stream.slots[cell->cell] = (int)(cell - stream.cells) + 1;
    }
}

static float away_distance_of(int index)
{
    return point_distance(stream.away[index].position, stream.away[index].level);
}

static int SDLCALL compare_returning(const void* a, const void* b)
{
    float x = away_distance_of(*(const int*)a);
    float y = away_distance_of(*(const int*)b);
    return x < y ? -1 : x > y;
}

// Decides what should be there : nothing comes or goes yet.
static void look_around(const WorldSource* places, int place_count)
{
    SDL_memcpy(stream.places, places, sizeof(WorldSource) * (size_t)place_count);
    stream.place_count = place_count;
    stream.must_look = 0;
    stream.looked_at = now_seconds();
    stream.wanted_count = world_wanted_cells(stream.world.grid, places, place_count, stream.wanted, MAX_WANTED);

    for (int i = 0; i < stream.cell_count; i++)
    {
        stream.cells[i].is_wanted = 0;
    }

    for (int i = 0; i < stream.wanted_count; i++)
    {
        ActiveCell* cell = find_active(stream.wanted[i].cell);
        cell = cell ? cell : add_active(stream.wanted[i].cell);

        if (cell)
        {
            cell->is_wanted = 1;

            if (cell->state == CELL_LEAVING)
            {
                set_state(cell, CELL_ENTERING);
            }
        }
    }

    for (int i = stream.cell_count - 1; i >= 0; i--)
    {
        ActiveCell* cell = &stream.cells[i];

        if (cell->is_wanted || cell->state == CELL_LEAVING || world_cell_distance(stream.world.grid, cell->cell, places, place_count) <= UNLOAD_DISTANCE)
        {
            continue;
        }

        if (cell->state == CELL_LOADING || cell->state == CELL_FAILED)
        {
            remove_active(cell); // the last one, already looked at, takes its place
        }
        else
        {
            set_state(cell, CELL_LEAVING);
        }
    }

    stream.leaving_count = 0;

    for (int i = 0; i < play.scene->count; i++)
    {
        if (stream.tracks[i].kind == TRACK_ROAMING && play.scene->objects[i].state != SCENE_OBJECT_DESTROYED &&
            point_distance(play.scene->objects[i].position, stream.tracks[i].level) > UNLOAD_DISTANCE)
        {
            stream.leaving[stream.leaving_count++] = runtime_object_id(i);
        }
    }

    sweep_away();
    stream.returning_count = 0;

    if (!grow(&stream.returning, &stream.returning_capacity, stream.away_count))
    {
        return;
    }

    for (int i = 0; i < stream.away_count; i++)
    {
        if (away_distance_of(i) < 1.0f)
        {
            stream.returning[stream.returning_count++] = i;
        }
    }

    SDL_qsort(stream.returning, (size_t)stream.returning_count, sizeof(int), compare_returning);
}

// --- Cells in and out ---------------------------------------------------------------------------------

// Its static objects. What moves only joins what's away : it comes once the ground is there.
// 0 : there's no time, or no room, left.
static int enter(ActiveCell* cell, uint64_t deadline)
{
    int level = stream.world.grid->cells[cell->cell].coord.level;

    while (cell->next < cell->count)
    {
        int item = cell->next;
        const SceneObject* object = &cell->objects[item];

        if (cell->members[item] < 0 && !is_detached(object->world_id))
        {
            if (!scene_object_is_static_for(object, SCENE_STATIC_FOR_WORLD))
            {
                if (!add_away(object, cell->cell, item, level))
                {
                    return 0;
                }

                set_detached(object->world_id, 1);
                stream.must_look = 1;
            }
            else
            {
                int index = place(object, TRACK_CELL, cell->cell, item, level);

                if (index < 0)
                {
                    return 0;
                }

                cell->members[item] = index;
                runtime_begin(index);
            }
        }

        cell->next++;

        if (is_past(deadline))
        {
            break;
        }
    }

    if (cell->next < cell->count)
    {
        return 0;
    }

    set_state(cell, CELL_IN);
    return 1;
}

static void load_cells(int complete, uint64_t deadline)
{
    int loading = 0;
    int entered = 0;

    for (int i = 0; i < stream.wanted_count && loading < MAX_LOADING; i++)
    {
        ActiveCell* cell = find_active(stream.wanted[i].cell);

        // A source is in it : whatever it takes.
        uint64_t limit = complete || stream.wanted[i].distance <= 0.0f ? UINT64_MAX : deadline;

        if (!cell || is_there(cell))
        {
            continue;
        }

        if (cell->state == CELL_LOADING)
        {
            int loaded = stream.world.load(stream.world.context, cell->cell, limit);

            if (loaded == 0)
            {
                loading++;
                continue;
            }

            cell->objects = loaded > 0 ? stream.world.objects(stream.world.context, cell->cell) : NULL;
            cell->count = stream.world.grid->cells[cell->cell].object_count;
            cell->members = cell->objects ? SDL_malloc(sizeof(int) * (size_t)SDL_max(1, cell->count)) : NULL;

            if (!cell->members)
            {
                set_state(cell, CELL_FAILED);
                continue;
            }

            SDL_memset(cell->members, 0xFF, sizeof(int) * (size_t)cell->count);
            set_state(cell, CELL_ENTERING);
        }

        // At least one object a frame, or it would never end.
        if (cell->state == CELL_ENTERING && ((entered && is_past(limit)) || !enter(cell, limit)))
        {
            loading++;
        }

        entered = 1;

        if (stream.is_full)
        {
            break;
        }
    }
}

// Whether what's under something is there : all the cells it's in that are wanted.
static int is_ground_there(const double position[3])
{
    const WorldGrid* grid = stream.world.grid;
    const WorldSource here = { world_from_array(position), world_cell_size(&grid->settings, 0) / 8.0f };

    for (int i = 0; i < stream.wanted_count; i++)
    {
        int cell = stream.wanted[i].cell;

        if (!is_there(find_active(cell)) && world_box_distance(grid, grid->cells[cell].bounds, 0, &here, 1) < 1.0f)
        {
            return 0;
        }
    }

    return 1;
}

static int is_ready_to_return(Away* away, uint64_t deadline)
{
    static SceneObject storage;

    if (away_distance_of((int)(away - stream.away)) >= 1.0f || !is_ground_there(away->position))
    {
        return 0;
    }

    if (!away->hold && stream.world.hold)
    {
        const SceneObject* object = away_object(away, &storage);
        away->hold = object ? hold(object) : NULL;
    }

    return is_held(away->hold, deadline);
}

// 0 : there's no room left.
static int come_back(Away* away, int* out_index)
{
    static SceneObject storage;
    const SceneObject* object = away_object(away, &storage);

    if (!object)
    {
        free_away(away);
        return 1;
    }

    int index = place(object, TRACK_ROAMING, away->cell, away->item, away->level);

    if (index < 0)
    {
        return 0;
    }

    stream.tracks[index].hold = away->hold;
    away->hold = NULL;
    free_away(away);
    *out_index = index;
    return 1;
}

static void return_objects(uint64_t deadline)
{
    static int placed[SCENE_MAX_OBJECTS];

    for (int i = 0; i < stream.returning_count; i++)
    {
        Away* away = &stream.away[stream.returning[i]];
        int placed_count = 0;

        if (away->is_gone || !is_ready_to_return(away, deadline))
        {
            continue;
        }

        if (!away->group)
        {
            int index = -1;

            if (!come_back(away, &index))
            {
                return;
            }

            placed[placed_count] = index;
            placed_count += index >= 0;
        }
        else
        {
            // All those that are still there to come : their scripts look for each other as they start.
            uint32_t group = away->group;
            int is_ready = 1;

            for (int k = 0; k < stream.away_count && is_ready; k++)
            {
                is_ready = stream.away[k].is_gone || stream.away[k].group != group || is_ready_to_return(&stream.away[k], deadline);
            }

            for (int k = 0; k < stream.away_count && is_ready; k++)
            {
                int index = -1;

                if (!stream.away[k].is_gone && stream.away[k].group == group && !come_back(&stream.away[k], &index))
                {
                    break;
                }

                placed[placed_count] = index;
                placed_count += index >= 0;
            }
        }

        for (int k = 0; k < placed_count; k++)
        {
            runtime_begin(placed[k]);
        }

        if (is_past(deadline))
        {
            return;
        }
    }
}

// What roams first, then the ground under it.
static void leave(uint64_t deadline)
{
    while (stream.leaving_count > 0)
    {
        int index = runtime_object_index(stream.leaving[--stream.leaving_count]);

        if (index >= 0 && stream.tracks[index].kind == TRACK_ROAMING)
        {
            send_away(index);
        }

        if (is_past(deadline))
        {
            return;
        }
    }

    for (int i = stream.cell_count - 1; i >= 0; i--)
    {
        ActiveCell* cell = &stream.cells[i];

        if (cell->state != CELL_LEAVING)
        {
            continue;
        }

        while (cell->next < cell->count)
        {
            int index = cell->members[cell->next];
            cell->members[cell->next++] = -1;

            if (index >= 0)
            {
                take_out(index);

                if (is_past(deadline))
                {
                    return;
                }
            }
        }

        remove_active(cell);
    }
}

// --- For the runtime ----------------------------------------------------------------------------------

int streaming_start(const SceneWorld* world)
{
    SDL_zero(stream.tracks);

    for (int i = 0; i < SCENE_MAX_OBJECTS; i++)
    {
        stream.tracks[i].cell = -1;
    }

    stream.source_count = stream.place_count = stream.wanted_count = stream.leaving_count = stream.returning_count = 0;
    stream.objects = stream.is_full = stream.is_full_told = stream.started = 0;
    stream.update_ms = stream.worst_ms = 0.0f;
    stream.must_look = 1;

    if (!world || !world->grid || world->grid->settings.grid == SCENE_GRID_NONE)
    {
        return 1;
    }

    stream.world = *world;
    stream.slots = SDL_calloc((size_t)world->grid->cell_count + 1, sizeof(int));
    stream.detached = SDL_calloc((size_t)world->grid->object_count / 8 + 1, 1);
    stream.active = stream.slots && stream.detached;
    DEBUG_LOG("[streaming] started : %d cells, %u objects\n", world->grid->cell_count, world->grid->object_count);
    return stream.active;
}

void streaming_stop(void)
{
    if (!stream.active)
    {
        return;
    }

    for (int i = 0; i < SCENE_MAX_OBJECTS; i++)
    {
        drop(stream.tracks[i].hold);
        SDL_zero(stream.tracks[i]);
    }

    for (int i = 0; i < stream.away_count; i++)
    {
        free_away(&stream.away[i]);
    }

    for (int i = 0; i < stream.cell_count; i++)
    {
        stream.world.release(stream.world.context, stream.cells[i].cell);
        SDL_free(stream.cells[i].members);
    }

    SDL_free(stream.cells);
    SDL_free(stream.slots);
    SDL_free(stream.detached);
    SDL_free(stream.away);
    SDL_free(stream.returning);
    stream.cells = NULL;
    stream.slots = NULL;
    stream.detached = NULL;
    stream.away = NULL;
    stream.returning = NULL;
    stream.cell_count = stream.cell_capacity = stream.away_count = stream.away_capacity = stream.returning_count = stream.returning_capacity = 0;
    SDL_zero(stream.world);
    stream.active = 0;
    stream.revision++;
    DEBUG_LOG("[streaming] stopped\n");
}

void streaming_update(int complete)
{
    WorldSource places[SCENE_MAX_SOURCES];

    if (!stream.active)
    {
        return;
    }

    Uint64 start = SDL_GetPerformanceCounter();
    uint64_t deadline = complete ? UINT64_MAX : start + (uint64_t)((double)SDL_GetPerformanceFrequency() * BUDGET_MS / 1000.0);
    stream.is_full = 0;
    refresh_holds();

    // What moves in a cell only comes once the cells are there : a second look.
    for (int pass = 0; pass < (complete ? 3 : 1); pass++)
    {
        int count = find_places(places);

        if (stream.must_look || have_moved(places, count) || now_seconds() - stream.looked_at > ROAMING_INTERVAL)
        {
            look_around(places, count);
        }

        // Out first : it makes room. Both have a share of the time.
        leave(complete ? deadline : start + (deadline - start) / 2);
        load_cells(complete, deadline);
        return_objects(deadline);
    }

    if (stream.world.update)
    {
        stream.world.update(stream.world.context);
    }

    stream.update_ms = (float)((double)(SDL_GetPerformanceCounter() - start) * 1000.0 / (double)SDL_GetPerformanceFrequency());

    if (stream.started)
    {
        stream.worst_ms = SDL_max(stream.worst_ms, stream.update_ms);
    }

    stream.started = 1;
}

void streaming_add(int index)
{
    Track* track = &stream.tracks[index];
    float half[3];
    float center[3];

    if (!stream.active)
    {
        return;
    }

    const SceneObject* object = &play.scene->objects[index];
    SDL_zerop(track);
    track->cell = -1;
    track->needs_hold = 1;

    if (!object->always_loaded)
    {
        physics_object_extent(object, half, center);
        track->kind = TRACK_ROAMING;
        track->level = (uint8_t)SDL_min(world_cell_level(&stream.world.grid->settings, 2.0f * SDL_max(half[0], SDL_max(half[1], half[2]))), WORLD_MAX_LEVELS - 1);
        stream.objects++;
    }
}

void streaming_touch(int index)
{
    Track* track = &stream.tracks[index];

    if (!stream.active)
    {
        return;
    }

    track->needs_hold = 1;

    // No longer as its cell has it : from now on, it goes by where it is, and is remembered.
    if (track->kind == TRACK_CELL)
    {
        ActiveCell* cell = find_active(track->cell);

        if (cell)
        {
            cell->members[track->item] = -1;
        }

        set_detached(play.scene->objects[index].world_id, 1);
        track->kind = TRACK_ROAMING;
    }
}

void streaming_forget(int index)
{
    Track* track = &stream.tracks[index];

    if (!stream.active)
    {
        return;
    }

    if (track->kind == TRACK_CELL)
    {
        streaming_touch(index); // it won't be back with its cell
    }

    stream.objects -= track->kind != TRACK_NONE;
    drop(track->hold);
    SDL_zerop(track);
    track->cell = -1;
}

void streaming_set_source(ObjectId object, float distance)
{
    for (int i = 0; i < stream.source_count; i++)
    {
        if (stream.sources[i].object == object)
        {
            stream.sources[i].distance = distance;
            return;
        }
    }

    if (stream.source_count == SCENE_MAX_SOURCES)
    {
        printf("The world can't be loaded around more than %d objects.\n", SCENE_MAX_SOURCES);
        return;
    }

    Source source = { object, SDL_max(0.0f, distance) };
    stream.sources[stream.source_count++] = source;
}

void streaming_remove_source(ObjectId object)
{
    for (int i = 0; i < stream.source_count; i++)
    {
        if (stream.sources[i].object == object)
        {
            stream.sources[i] = stream.sources[--stream.source_count];
            return;
        }
    }
}

// --- For everyone -------------------------------------------------------------------------------------

int scene_streaming_active(void)
{
    return stream.active;
}

const WorldGrid* scene_streaming_grid(void)
{
    return stream.active ? stream.world.grid : NULL;
}

SceneCellState scene_streaming_cell(int cell)
{
    const ActiveCell* found = stream.active ? find_active(cell) : NULL;

    if (!found || found->state == CELL_LOADING || found->state == CELL_FAILED)
    {
        return SCENE_CELL_OUT;
    }

    return found->state == CELL_IN ? SCENE_CELL_IN : SCENE_CELL_ENTERING;
}

uint32_t scene_streaming_revision(void)
{
    return stream.revision;
}

int scene_streaming_is_loaded(WorldPos position)
{
    if (!stream.active)
    {
        return 1;
    }

    const WorldGrid* grid = stream.world.grid;
    const WorldSource here = { position, 0.0f };

    for (int level = 0; level < WORLD_MAX_LEVELS; level++)
    {
        WorldCellCoord center = world_cell_at(&grid->settings, position, level);

        // What's in a cell may go out of it, by half of it at most.
        for (int i = 0; i < 27; i++)
        {
            WorldCellCoord coord = { center.x + i % 3 - 1, center.y + i / 3 % 3 - 1, center.z + i / 9 - 1, level };
            int cell = world_find_cell(grid, coord);

            if (cell >= 0 && world_cell_distance(grid, cell, &here, 1) <= 0.0f && !is_there(find_active(cell)))
            {
                return 0;
            }
        }
    }

    return 1;
}

void scene_streaming_stats(SceneStreamingStats* out_stats)
{
    SDL_zerop(out_stats);

    if (!stream.active)
    {
        return;
    }

    for (int i = 0; i < stream.cell_count; i++)
    {
        out_stats->cells_in += stream.cells[i].state == CELL_IN;
        out_stats->cells_loading += stream.cells[i].state == CELL_LOADING || stream.cells[i].state == CELL_ENTERING;
    }

    for (int i = 0; i < stream.away_count; i++)
    {
        out_stats->remembered += !stream.away[i].is_gone && !stream.away[i].is_untouched && stream.away[i].packed;
    }

    out_stats->objects = stream.objects;
    out_stats->update_ms = stream.update_ms;
    out_stats->worst_ms = stream.worst_ms;
}
