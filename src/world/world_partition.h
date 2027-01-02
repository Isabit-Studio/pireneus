#ifndef _WORLD_PARTITION_H_
#define _WORLD_PARTITION_H_

#include <stdint.h>

#include "math/world_position.h"
#include "scene/scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// World partition : a world's objects sorted into the cells of a grid, of which only those near a streaming source (a
// player, a camera) are in the scene. This part knows where cells are and which ones are wanted ; loading them, and
// putting their objects in the scene being played, is scene/scene_streaming.h's.
//
// The grid has levels, each one's cells twice as wide as the previous one's, and seen from twice as far : an object goes
// to the finest level whose cells are larger than it. Small things come close to the player, mountains from afar.
//
// A cell is loaded for what's in it (its bounds), not for its square of the grid.

#define WORLD_MAX_LEVELS 8

typedef struct
{
    int32_t x, y, z;         // 0 along an axis the grid doesn't divide (SceneGrid)
    int32_t level;
} WorldCellCoord;

typedef struct
{
    WorldCellCoord coord;
    int32_t object_count;
    int32_t reserved;
    double bounds[6];        // around its objects : min xyz, max xyz
} WorldCell;

// A partitioned world, as it's compiled : it doesn't change while it's played.
typedef struct
{
    ScenePartition settings;
    const WorldCell* cells;  // sorted by world_cell_compare()
    int cell_count;
    uint32_t object_count;   // in the whole world : SceneObject::world_id goes from 1 to that
} WorldGrid;

// What the world is loaded around. A server has one per player, a client only its own.
typedef struct
{
    WorldPos position;
    float distance;          // meters : in place of the partition's load_distance ; 0 : that one
} WorldSource;

typedef struct
{
    int cell;
    float distance;          // from the nearest source to what's in it, in load distances : 1 is the limit
} WorldWantedCell;

float world_cell_size(const ScenePartition* settings, int level); // meters
float world_load_distance(const ScenePartition* settings, int level); // meters ; twice the size of a cell, at least
WorldCellCoord world_cell_at(const ScenePartition* settings, WorldPos position, int level);
WorldPos world_cell_corner(const ScenePartition* settings, WorldCellCoord coord); // its lowest one
// The finest level whose cells hold something of that size (its largest side) ; WORLD_MAX_LEVELS : none does.
int world_cell_level(const ScenePartition* settings, float size);

int world_cell_compare(const WorldCellCoord* a, const WorldCellCoord* b); // as for qsort()
int world_find_cell(const WorldGrid* grid, WorldCellCoord coord); // -1 : there's nothing there

// How far a cell is from the nearest source, in load distances (WorldWantedCell::distance). Without a source : infinite.
float world_cell_distance(const WorldGrid* grid, int cell, const WorldSource* sources, int source_count);

// The same for a box that isn't a cell's : min xyz, max xyz.
float world_box_distance(const WorldGrid* grid, const double bounds[6], int level, const WorldSource* sources, int source_count);

// The cells at less than one load distance, nearest first. Only looks around the sources, whatever the world's size.
// Returns how many, up to `max`.
int world_wanted_cells(const WorldGrid* grid, const WorldSource* sources, int source_count, WorldWantedCell* out_cells, int max);

#ifdef __cplusplus
}
#endif

#endif // _WORLD_PARTITION_H_
