#include "world/world_partition.h"

#include <SDL3/SDL.h>

#define MAX_SOURCES_DISTANCE 1.0e30

// Which axes a grid divides.
static const int divided[4][3] = {
    { 0, 0, 0 }, // SCENE_GRID_NONE
    { 1, 0, 1 }, // SCENE_GRID_XZ
    { 1, 1, 0 }, // SCENE_GRID_XY
    { 1, 1, 1 }  // SCENE_GRID_XYZ
};

static const int* divided_axes(const ScenePartition* settings)
{
    return divided[settings->grid > 0 && settings->grid < 4 ? settings->grid : 0];
}

float world_cell_size(const ScenePartition* settings, int level)
{
    return SDL_max(1.0f, settings->cell_size) * (float)(1 << level);
}

float world_load_distance(const ScenePartition* settings, int level)
{
    return SDL_max(settings->load_distance, 2.0f * SDL_max(1.0f, settings->cell_size)) * (float)(1 << level);
}

static int32_t cell_index(double position, double size)
{
    return (int32_t)SDL_clamp(SDL_floor(position / size), -2.0e9, 2.0e9);
}

WorldCellCoord world_cell_at(const ScenePartition* settings, WorldPos position, int level)
{
    const int* axes = divided_axes(settings);
    double size = world_cell_size(settings, level);
    WorldCellCoord coord = {
        axes[0] ? cell_index(position.x, size) : 0,
        axes[1] ? cell_index(position.y, size) : 0,
        axes[2] ? cell_index(position.z, size) : 0,
        level
    };

    return coord;
}

WorldPos world_cell_corner(const ScenePartition* settings, WorldCellCoord coord)
{
    double size = world_cell_size(settings, coord.level);
    return world_pos(coord.x * size, coord.y * size, coord.z * size);
}

int world_cell_level(const ScenePartition* settings, float size)
{
    int level = 0;

    while (level < WORLD_MAX_LEVELS && size > world_cell_size(settings, level))
    {
        level++;
    }

    return level;
}

// By level, then by rows along X : what's around a source is found a row at a time.
int world_cell_compare(const WorldCellCoord* a, const WorldCellCoord* b)
{
    if (a->level != b->level)
    {
        return a->level < b->level ? -1 : 1;
    }

    if (a->y != b->y)
    {
        return a->y < b->y ? -1 : 1;
    }

    if (a->z != b->z)
    {
        return a->z < b->z ? -1 : 1;
    }

    return a->x < b->x ? -1 : a->x > b->x;
}

// The first cell that isn't before `coord`.
static int lower_bound(const WorldGrid* grid, const WorldCellCoord* coord)
{
    int low = 0;
    int high = grid->cell_count;

    while (low < high)
    {
        int middle = low + (high - low) / 2;

        if (world_cell_compare(&grid->cells[middle].coord, coord) < 0)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }

    return low;
}

int world_find_cell(const WorldGrid* grid, WorldCellCoord coord)
{
    int cell = lower_bound(grid, &coord);
    return cell < grid->cell_count && world_cell_compare(&grid->cells[cell].coord, &coord) == 0 ? cell : -1;
}

static double squared_distance(const int axes[3], const double bounds[6], const double position[3])
{
    double squared = 0.0;

    for (int axis = 0; axis < 3; axis++)
    {
        if (axes[axis])
        {
            double outside = SDL_max(SDL_max(bounds[axis] - position[axis], position[axis] - bounds[axis + 3]), 0.0);
            squared += outside * outside;
        }
    }

    return squared;
}

// Squared, in load distances.
static double source_distance(const WorldGrid* grid, const double bounds[6], int level, const WorldSource* source)
{
    double position[3];
    double reach = source->distance > 0.0f ? (double)source->distance * (1 << level) : world_load_distance(&grid->settings, level);
    world_to_array(source->position, position);
    return squared_distance(divided_axes(&grid->settings), bounds, position) / (reach * reach);
}

float world_box_distance(const WorldGrid* grid, const double bounds[6], int level, const WorldSource* sources, int source_count)
{
    double nearest = MAX_SOURCES_DISTANCE;

    for (int s = 0; s < source_count; s++)
    {
        double squared = source_distance(grid, bounds, level, &sources[s]);
        nearest = SDL_min(nearest, squared);
    }

    return (float)SDL_sqrt(nearest);
}

float world_cell_distance(const WorldGrid* grid, int cell, const WorldSource* sources, int source_count)
{
    return world_box_distance(grid, grid->cells[cell].bounds, grid->cells[cell].coord.level, sources, source_count);
}

typedef struct
{
    const WorldGrid* grid;
    const WorldSource* sources;
    int source_count;
    WorldWantedCell* cells;
    int count;
    int max;
    int farthest; // once it's full : the one to replace
} Search;

static void find_farthest(Search* search)
{
    search->farthest = 0;

    for (int i = 1; i < search->count; i++)
    {
        search->farthest = search->cells[i].distance > search->cells[search->farthest].distance ? i : search->farthest;
    }
}

// Cells near several sources are only added by the nearest one.
static void test_cell(Search* search, int cell, int source)
{
    const WorldCell* tested = &search->grid->cells[cell];
    double squared = source_distance(search->grid, tested->bounds, tested->coord.level, &search->sources[source]);

    if (squared >= 1.0)
    {
        return;
    }

    for (int s = 0; s < search->source_count; s++)
    {
        double other = s != source ? source_distance(search->grid, tested->bounds, tested->coord.level, &search->sources[s]) : 1.0;

        if (other < squared || (other == squared && s < source))
        {
            return;
        }
    }

    WorldWantedCell wanted = { cell, (float)SDL_sqrt(squared) };

    if (search->count < search->max)
    {
        search->cells[search->count++] = wanted;

        if (search->count == search->max)
        {
            find_farthest(search);
        }
    }
    else if (search->max > 0 && wanted.distance < search->cells[search->farthest].distance)
    {
        search->cells[search->farthest] = wanted;
        find_farthest(search);
    }
}

static int SDLCALL compare_wanted(const void* a, const void* b)
{
    const WorldWantedCell* x = a;
    const WorldWantedCell* y = b;

    if (x->distance != y->distance)
    {
        return x->distance < y->distance ? -1 : 1;
    }

    return x->cell - y->cell;
}

int world_wanted_cells(const WorldGrid* grid, const WorldSource* sources, int source_count, WorldWantedCell* out_cells, int max)
{
    const ScenePartition* settings = &grid->settings;
    Search search = { grid, sources, source_count, out_cells, 0, max, 0 };
    int begin = 0;

    for (int level = 0; level < WORLD_MAX_LEVELS && begin < grid->cell_count; level++)
    {
        const WorldCellCoord next_level = { INT32_MIN, INT32_MIN, INT32_MIN, level + 1 };
        int end = lower_bound(grid, &next_level);

        for (int s = 0; s < source_count && begin < end; s++)
        {
            // What's in a cell goes out of it by half its size at most : it isn't larger than it.
            double reach = sources[s].distance > 0.0f ? (double)sources[s].distance * (1 << level) : world_load_distance(settings, level);
            double margin = reach + world_cell_size(settings, level);
            WorldPos position = sources[s].position;
            WorldCellCoord low = world_cell_at(settings, world_pos(position.x - margin, position.y - margin, position.z - margin), level);
            WorldCellCoord high = world_cell_at(settings, world_pos(position.x + margin, position.y + margin, position.z + margin), level);
            double rows = ((double)high.y - low.y + 1.0) * ((double)high.z - low.z + 1.0);

            // Each row takes a search : past that, going through all of them is faster.
            if (rows * 16.0 > (double)(end - begin))
            {
                for (int cell = begin; cell < end; cell++)
                {
                    test_cell(&search, cell, s);
                }

                continue;
            }

            for (int32_t y = low.y; y <= high.y; y++)
            {
                for (int32_t z = low.z; z <= high.z; z++)
                {
                    const WorldCellCoord row = { low.x, y, z, level };

                    for (int cell = lower_bound(grid, &row); cell < end; cell++)
                    {
                        const WorldCellCoord* coord = &grid->cells[cell].coord;

                        if (coord->y != y || coord->z != z || coord->x > high.x)
                        {
                            break;
                        }

                        test_cell(&search, cell, s);
                    }
                }
            }
        }

        begin = end;
    }

    SDL_qsort(out_cells, (size_t)search.count, sizeof(WorldWantedCell), compare_wanted);
    return search.count;
}
