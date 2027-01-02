#include "hlod/hlod_scene.h"

#include <SDL3/SDL.h>

#include "assets/asset_database.h"

#define PATH_SIZE (PROJECT_PATH_SIZE + ASSET_PATH_SIZE)
// A partitioned scene's proxies take over before their cells leave, rather than when they do.
#define LOAD_DISTANCE_PART 0.8f

struct HlodScene
{
    ProxyScene* proxies;
    HlodSettings settings;
    ScenePartition partition;
    WorldCellCoord* cells;   // per object of the world ; level -1 : always loaded, it goes where it is
    char path[PATH_SIZE];
};

static void companion_path(const char* scene_path, const char* extension, char* out, size_t size)
{
    char relative[ASSET_PATH_SIZE];
    SDL_snprintf(relative, sizeof(relative), "%s", scene_path);
    char* dot = SDL_strrchr(relative, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SDL_strlcat(relative, extension, sizeof(relative));
    asset_absolute_path(relative, out, size);
}

void hlod_scene_path(const char* scene_path, char* out, size_t size)
{
    companion_path(scene_path, ".hlod", out, size);
}

HlodScene* hlod_scene_create(const WorldBuild* world, const Scene* scene, const char* scene_path)
{
    const WorldGrid* grid = world_build_grid(world);
    int is_partitioned = grid->settings.grid != SCENE_GRID_NONE;
    int count = world_build_count(world);
    HlodScene* hlod = SDL_calloc(1, sizeof(HlodScene));
    SceneObject* object = SDL_malloc(sizeof(SceneObject)); // thousands of bytes
    char bake_path[PATH_SIZE];

    hlod->settings = scene->hlod;
    hlod->partition = grid->settings;
    hlod->cells = SDL_malloc(sizeof(WorldCellCoord) * (size_t)SDL_max(1, count));
    hlod_scene_path(scene_path, hlod->path, sizeof(hlod->path));
    companion_path(scene_path, ".bake", bake_path, sizeof(bake_path));
    hlod->proxies = proxy_scene_create(bake_path);

    for (int i = 0; i < count; i++)
    {
        hlod->cells[i].level = -1;
    }

    for (int c = 0; c < grid->cell_count; c++)
    {
        const int* objects;
        int object_count = world_build_cell(world, c, &objects);

        for (int i = 0; i < object_count; i++)
        {
            hlod->cells[objects[i]] = grid->cells[c].coord;
        }
    }

    for (int i = 0; i < count; i++)
    {
        world_build_object(world, i, object);

        // What's followed on its own, rather than with its cell, may be there or not whatever its proxy shows.
        int follows_cell = !is_partitioned || hlod->cells[i].level < 0 || scene_object_is_static_for(object, SCENE_STATIC_FOR_WORLD);

        if (follows_cell && scene_object_is_static_for(object, SCENE_STATIC_FOR_HLOD))
        {
            proxy_scene_add(hlod->proxies, object, i);
        }
    }

    SDL_free(object);
    return hlod;
}

void hlod_scene_free(HlodScene* hlod)
{
    if (hlod)
    {
        proxy_scene_free(hlod->proxies);
        SDL_free(hlod->cells);
        SDL_free(hlod);
    }
}

// The world's, or for what's always there, the one it would be in.
static void find_cell(const void* context, int object, const double bounds[6], int32_t out[4])
{
    const HlodScene* hlod = context;
    WorldCellCoord coord = hlod->cells[object];

    if (coord.level < 0)
    {
        float size = (float)SDL_max(bounds[3] - bounds[0], SDL_max(bounds[4] - bounds[1], bounds[5] - bounds[2]));
        WorldPos center = world_pos((bounds[0] + bounds[3]) * 0.5, (bounds[1] + bounds[4]) * 0.5, (bounds[2] + bounds[5]) * 0.5);
        int level = SDL_min(world_cell_level(&hlod->partition, size), HLOD_MAX_LEVELS - 1);
        coord = world_cell_at(&hlod->partition, center, level);
    }

    out[0] = coord.x;
    out[1] = coord.y;
    out[2] = coord.z;
    out[3] = coord.level;
}

HlodBuildResult hlod_scene_build(HlodScene* hlod, HlodProgress* progress)
{
    HlodGrid grid;
    SDL_zero(grid);

    if (hlod->partition.grid == SCENE_GRID_NONE)
    {
        return hlod_build(hlod->proxies, &hlod->settings, NULL, hlod->path, progress);
    }

    grid.divided[0] = 1;
    grid.divided[1] = hlod->partition.grid != SCENE_GRID_XZ;
    grid.divided[2] = hlod->partition.grid != SCENE_GRID_XY;
    grid.cell_size = hlod->partition.cell_size;
    grid.cell = find_cell;
    grid.context = hlod;
    grid.streamed = 1;
    hlod->settings.distance = SDL_min(hlod->settings.distance, hlod->partition.load_distance * LOAD_DISTANCE_PART);
    return hlod_build(hlod->proxies, &hlod->settings, &grid, hlod->path, progress);
}
