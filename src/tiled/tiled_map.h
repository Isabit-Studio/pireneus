// Tilemaps, as the Tiled editor makes them : tile layers and a single tileset. Independent of any rendering (see
// tiled_map_render.h and scene/scene_tilemap.h to draw them) and of any file format : a game gets them from its pack,
// the editor and the examples from Tiled's JSON files (editor/authoring/tiled/tiled_map_file.h).

#ifndef _TILED_MAP_H_
#define _TILED_MAP_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TiledMap TiledMap;

void tiled_map_destroy(TiledMap*);

int tiled_map_width(const TiledMap*);       // in tiles
int tiled_map_height(const TiledMap*);      // in tiles
int tiled_map_tile_width(const TiledMap*);  // in pixels
int tiled_map_tile_height(const TiledMap*); // in pixels

int tiled_map_layer_count(const TiledMap*);

// Tile GIDs for `layer_index` (row-major, tiled_map_width() * tiled_map_height() entries).
// A GID of 0 means "no tile"; otherwise, subtract 1 to get a zero-based tileset tile index
// (this loader only supports a single tileset per map, so no firstgid lookup is needed).
const uint32_t* tiled_map_layer_tiles(const TiledMap*, int layer_index);
const char* tiled_map_layer_name(const TiledMap*, int layer_index); // "" if out of range

// Sets one tile GID (0 = no tile). Out-of-range layer/coordinates are ignored.
void tiled_map_set_tile(TiledMap*, int layer_index, int x, int y, uint32_t gid);

const char* tiled_map_tileset_image(const TiledMap*); // path to the tileset PNG, relative to the map file
int tiled_map_tileset_columns(const TiledMap*);
int tiled_map_tileset_margin(const TiledMap*);
int tiled_map_tileset_spacing(const TiledMap*);
int tiled_map_tileset_tile_count(const TiledMap*);

#ifdef __cplusplus
}
#endif

#endif // _TILED_MAP_H_
