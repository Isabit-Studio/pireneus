#include "tiled/tiled_map.h"

#include <SDL3/SDL.h>

#include "tiled/tiled_map_internal.h"
#include "debug.h"

void tiled_map_destroy(TiledMap* map)
{
    if (!map)
    {
        return;
    }

    for (int i = 0; i < map->layer_count && !map->storage; i++)
    {
        SDL_free(map->layers[i].tiles);
    }

    SDL_free(map->storage);
    SDL_free(map);

    DEBUG_LOG("[tiled] map destroyed\n");
}

int tiled_map_width(const TiledMap* map) { return map->width; }
int tiled_map_height(const TiledMap* map) { return map->height; }
int tiled_map_tile_width(const TiledMap* map) { return map->tile_width; }
int tiled_map_tile_height(const TiledMap* map) { return map->tile_height; }
int tiled_map_layer_count(const TiledMap* map) { return map->layer_count; }

const uint32_t* tiled_map_layer_tiles(const TiledMap* map, int layer_index)
{
    if (layer_index < 0 || layer_index >= map->layer_count)
    {
        return NULL;
    }

    return map->layers[layer_index].tiles;
}

const char* tiled_map_layer_name(const TiledMap* map, int layer_index)
{
    if (layer_index < 0 || layer_index >= map->layer_count)
    {
        return "";
    }

    return map->layers[layer_index].name;
}

void tiled_map_set_tile(TiledMap* map, int layer_index, int x, int y, uint32_t gid)
{
    if (layer_index < 0 || layer_index >= map->layer_count || x < 0 || y < 0 || x >= map->width || y >= map->height)
    {
        return;
    }

    map->layers[layer_index].tiles[y * map->width + x] = gid;
}

const char* tiled_map_tileset_image(const TiledMap* map) { return map->tileset_image; }
int tiled_map_tileset_columns(const TiledMap* map) { return map->tileset_columns; }
int tiled_map_tileset_margin(const TiledMap* map) { return map->tileset_margin; }
int tiled_map_tileset_spacing(const TiledMap* map) { return map->tileset_spacing; }
int tiled_map_tileset_tile_count(const TiledMap* map) { return map->tileset_tile_count; }
