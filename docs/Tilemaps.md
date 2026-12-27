# Tilemaps

A tilemap is an asset, a [Tiled](https://www.mapeditor.org/) map (JSON), that scene objects show: a *Tilemap*
component, with the size of a tile in meters and the depth between layers. Several objects can show the same map. It
works in the 2D render path and in the 3D ones.

The code is in `editor/app/tilemap_editor.cpp` (editing), `editor/authoring/tiled/` (files) and `src/tiled/`,
`src/scene/scene_tilemap` (drawing).

## Editing

Maps are painted where they are, in the scene, from the **Tilemap** menu:

- **New Tilemap** makes a map from an image of the project (a tileset, whose tiles all have the same size), saves it in
  `Assets/Tilemaps`, adds it to the scene, and starts editing it.
- **Edit Tilemap** edits the selected object's map (also: *Edit* in the inspector).
- **Add to the Scene** lists the project's maps. Dropping one from the Assets panel in the view works too.

While a map is edited, the view's mouse paints:

| Action | Control |
| --- | --- |
| Paint the selected tile on the current layer | Left click, drag |
| Erase | Right click, drag |
| Pick the tile under the mouse | Shift + left click |
| Pan, zoom | Middle drag, wheel |
| Undo, redo (a step per stroke) | Ctrl+Z, Ctrl+Y |
| Done | Escape |

The **Tilemap** panel has:

- the layers: add, remove, rename, move forward or backward, hide while editing, *Only this layer*;
- the tileset, to select a tile;
- the map's size: resizing keeps the tiles that still fit, from the top left corner.

**Changed maps are saved with the scene** (Ctrl+S). While a map is being edited, undo only covers maps; the scene's own
steps come back once it's done.

## Format

Tiled's JSON, orthogonal, with one tileset, its layers in base64, compressed with zlib (Tiled's *Tile Layer Format*, in the map's
properties). Maps made in Tiled
open, and maps saved here open in Tiled. The tileset's path is relative to the map's folder.

A tile is an index in the tileset, plus one; 0 is empty. Flipped tiles aren't supported.
