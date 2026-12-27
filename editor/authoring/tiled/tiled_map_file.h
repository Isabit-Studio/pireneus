#ifndef _TILED_MAP_FILE_H_
#define _TILED_MAP_FILE_H_

#include "tiled/tiled_map.h"

#ifdef __cplusplus
extern "C" {
#endif

// Tiled's JSON maps (tiled/tiled_map.h), read, written and edited : for the editor, the tools and the examples. Paths
// are absolute.

#define TILED_MAX_SIZE 1024 // tiles, per side

TiledMap* tiled_map_load(const char* path); // NULL on failure

// Writes the map back as a Tiled JSON map (layers zlib-compressed + base64-encoded, like the files the loader reads),
// openable by Tiled itself. Only what the loader keeps is written : map size/tile size, every tile layer (name, id,
// tiles) and the single tileset ; anything else the source file had (object layers, custom properties, ...) is not
// preserved. 0 on failure.
int tiled_map_save(const TiledMap* map, const char* path);

// A new map, of one empty layer. `tileset_image` : relative to the map's file.
TiledMap* tiled_map_create(int width, int height, int tile_width, int tile_height, const char* tileset_image, int image_width, int image_height);
TiledMap* tiled_map_copy(const TiledMap* map);

// How many tiles the image holds follows from its size, and the map's tiles'.
void tiled_map_set_tileset(TiledMap* map, const char* image, int image_width, int image_height, int margin, int spacing);
int tiled_map_add_layer(TiledMap* map, const char* name); // its index, -1 : no room for another
void tiled_map_remove_layer(TiledMap* map, int layer);
int tiled_map_move_layer(TiledMap* map, int layer, int step); // step : -1 further back, 1 closer. Returns where it is now
void tiled_map_rename_layer(TiledMap* map, int layer, const char* name);
void tiled_map_resize(TiledMap* map, int width, int height); // keeps the tiles that still fit, from the top left

#ifdef __cplusplus
}
#endif

#endif // _TILED_MAP_FILE_H_
