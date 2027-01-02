#ifndef _SCENE_TILEMAP_H_
#define _SCENE_TILEMAP_H_

#include "renderer/renderer.h"
#include "scene/scene.h"
#include "scene/scene_view.h"
#include "tiled/tiled_map.h"

#ifdef __cplusplus
extern "C" {
#endif

// The tilemaps of a scene (SceneObject::tilemap), in the XY plane of their object, centered on it.

// The path of its tileset's image, an asset's : the map's own is relative to it.
void scene_tilemap_tileset_path(const char* map_path, const TiledMap* map, char* out, int out_size);

void scene_tilemap_size(const SceneObject* object, const TiledMap* map, float out_size[2]); // in the object's space, meters

// Gives render2d.h the tiles `view` sees, layer after layer, back to front. `layer_mask` : a bit per layer to draw.
void scene_tilemap_add(const SceneObject* object, const TiledMap* map, Texture* tileset, int tileset_width, int tileset_height,
    const SceneView* view, uint32_t layer_mask);

// Where a ray meets the map's plane, in tiles from its top left corner (it may be out of the map). 0 : it doesn't.
int scene_tilemap_raycast(const SceneObject* object, const TiledMap* map, WorldPos origin, Vec3 direction, float out_tile[2]);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_TILEMAP_H_
