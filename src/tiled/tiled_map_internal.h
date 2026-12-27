#ifndef _TILED_MAP_INTERNAL_H_
#define _TILED_MAP_INTERNAL_H_

// What a TiledMap is : for tiled_map.c, and for what makes one (the editor's files, the asset compiler, a game's pack).

#include "tiled/tiled_map.h"

#define TILED_MAX_LAYERS 16

typedef struct
{
    uint32_t* tiles;
    char name[128];
    int id;
} TiledLayer;

struct TiledMap
{
    int width, height;
    int tile_width, tile_height;

    int layer_count;
    int next_layer_id;
    TiledLayer layers[TILED_MAX_LAYERS];
    char background_color[32]; // "" if the map has none

    // The single tileset.
    char tileset_name[128];
    char tileset_image[256];
    int tileset_first_gid;
    int tileset_columns;
    int tileset_margin;
    int tileset_spacing;
    int tileset_tile_count;
    int tileset_image_width;
    int tileset_image_height;

    void* storage; // a compiled game's : what the layers' tiles are in, rather than each its own memory
};

#endif // _TILED_MAP_INTERNAL_H_
