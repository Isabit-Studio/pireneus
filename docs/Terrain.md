# Terrain

A terrain is an asset (`Assets/Terrains/*.terrain`) that scene objects show: a *Terrain* component. There are three kinds,
made and edited with the same tools:

| Kind | Up is | What it is |
| --- | --- | --- |
| **Flat terrain** | +Y | A plain, with or without hills, as deep as it can be dug |
| **Planet** | Away from its center | A whole ball, that can have its own gravity |
| **Floating island** | +Y | Ground on top, rock hanging below |

It is a **volume, not a height map**: caves, arches and overhangs are possible everywhere. The volume is cut into
**chunks in all three directions** (32 x 32 x 32 voxels), each stored, meshed, drawn, lit and collided with on its own.
Digging a hole costs the same in a small terrain and in a large one.

- [Making one](#making-one)
- [Sculpting and painting](#sculpting-and-painting)
- [Layers](#layers)
- [Vegetation](#vegetation)
- [Planets](#planets)
- [In scripts](#in-scripts)
- [Baked lighting](#baked-lighting)
- [From afar](#from-afar)
- [How it works](#how-it-works)
- [Limits](#limits)

## Making one

The **Terrain** menu has an item per kind. Each opens a window with what it's generated from: size, relief, size of the
hills, mountains, caves... and the size of a voxel, the smallest detail it can have. The window tells how many chunks
that takes. The same settings always give the same terrain; another **seed**, another terrain of the same style.

- It's saved in `Assets/Terrains`, and added to the scene as a static collider.
- **Terrain > Add to the Scene** lists the project's. Dropping one from the Assets panel in the view works too.
- Several objects can show the same terrain, and all change with it. **Make a copy**, in the inspector, gives an object
  its own.
- **Generate again**, in the Terrain panel, starts over with other settings, in place of everything sculpted and painted
  (Ctrl+Z brings it back). Layers and other settings stay.

## Sculpting and painting

**Terrain > Edit Terrain** edits the selected object's (also: *Edit* in the inspector). The view's mouse then works on
the ground it points at:

| Brush | What it does | With Shift |
| --- | --- | --- |
| **Raise** | Pushes the ground out | In |
| **Add** | Adds ground where it points: overhangs, arches | Digs |
| **Dig** | Digs where it points: caves, tunnels | Adds |
| **Smooth** | Evens out the bumps | |
| **Flatten** | Brings the ground to the height where the stroke starts, or to its slope (*Along the slope*: roads, ramps) | |
| **Noise** | Makes it rough | The other way around |
| **Paint** | Paints the selected layer | Back to Ground |
| **Sow** | Sows the [vegetation](#vegetation) that's ticked | Erases it |
| **Erase** | Erases it | Sows it |

| Action | Control |
| --- | --- |
| Use the brush | Left click, drag |
| Smooth, whatever the brush (except Paint, Sow and Erase) | Ctrl + left click |
| Radius | Ctrl + wheel |
| Strength | Shift + wheel |
| Undo, redo (a step per stroke) | Ctrl+Z, Ctrl+Y |
| Done | Escape |

**Changed terrains are saved with the scene** (Ctrl+S). While one is being edited, undo only covers terrains; the scene's
own steps come back once it's done.

## Layers

The ground is made of four layers, blended as they're painted: **Ground**, **Cliff**, **Low** (shores, valleys) and
**High** (summits). The generator paints the last two, by height.

- Each has a material of the project (or only a color), how many meters it covers before repeating, and *stains*: large
  light and dark areas that hide the repetition.
- Textures are projected along the three axes: nothing stretches on a cliff, under an island or around a planet.
- **Cliffs > On every slope**: steep ground shows the Cliff layer, whatever is painted there. It follows the sculpting.

## Vegetation

Trees, rocks, grass: a terrain can hold hundreds of thousands of them. They aren't objects of the scene, and don't count in
its limit: they belong to the terrain, and are saved in its file.

1. In the Terrain panel, **Vegetation > Add a type...** takes a model of the project. Its density and its trunk are guessed
   from its size.
2. **Bake its impostor**: images of it that replace it from afar ([Impostors](Impostors)). Without one, its whole model is
   drawn up to the horizon.
3. Paint with the **Sow** brush. The ticked types are sown together. **Sow all** covers the whole terrain with the selected
   type, **Erase all** takes it away.

The brush fills up to the type's density, then stops: going over the same place again doesn't pile anything up.
*Strength* is how fast it gets there. Every stroke and every button can be undone.

| Setting | |
| --- | --- |
| **Material** | In place of all of the model's own |
| **Density** | For 100 m2, at most. It's also how close to each other they can be |
| **Scale** | At random between the two |
| **Tilt** | Away from upright, at random, at most. They're always turned at random around themselves |
| **Follow slope** | 0: upright, as trees; 1: flat on the ground, as rocks and grass |
| **Slopes**, and the four layers | Where it grows |
| **Into the ground** | How deep it's sunk, for the roots of a tree on a slope |
| **Casts shadows** | Better without, for grass |
| **Lightmaps** | Each plant gets a small one of its own when the lighting is baked. Off: the probes light them |
| **Gone from** | Farther, it isn't drawn at all: for grass |
| **Impostor from** | *Automatic*: as soon as the images are as sharp as the view |
| **Collision** | None, a trunk (a capsule), or the model's convex hull, for rocks |

- **Up is the terrain's**: on a planet, trees grow away from its center.
- **Plants follow the ground** when it's sculpted, by a brush or by a script. Those whose ground is dug away disappear; undoing
  brings them back.
- Changing how a type is sown leaves what's already there as it is. Its model, its sinking and how it's drawn change
  everywhere at once.
- Distances are for a scale of 1: a tree twice as large is seen twice as far.
- Games have the plants, their models and their impostors in their pack. There's nothing else to do.

On a Radeon RX 6900 XT at 1920 x 1080, with 40,000 trees (2,760 triangles each), 5,000 rocks and 350,000 tufts of grass on
1 km2, shadows included, a whole frame takes the GPU:

| View | Deferred+, Vulkan | Deferred+, DirectX 12 | Forward+ (4x MSAA), Vulkan | Forward+ (4x MSAA), DirectX 12 |
| --- | --- | --- | --- | --- |
| Among the trees | 5.4 ms | 5.4 ms | 5.8 ms | 6.5 ms |
| From above, 34,000 in view | 6.2 ms | 6.1 ms | 10.9 ms | 12.2 ms |

Choosing what to draw takes the CPU less than 1 ms.

## Planets

**Gravity**, in the Terrain panel, pulls dynamic bodies to the planet's center, in place of the project's gravity, up to its
**Reach**. Where several planets overlap, a body belongs to the one it's the deepest in. 0: no gravity of its own.

The [character controller](Physics-and-Play-Mode#character-controller) stands, walks and jumps on any side of a planet, its
camera with it. Other scripts get what pulls a point with `engine->physics.gravity_at()`.

## In scripts

`engine->terrain` (see [Scripting](Scripting)) reads and changes the ground while the scene is played:

```c
ScriptHit hit;

if (engine->terrain.raycast(ground, eye, target, &hit))   // this terrain alone
{
    TerrainBrush brush = { .mode = TERRAIN_BRUSH_DIG, .center = hit.point, .radius = 3.0f };
    engine->terrain.sculpt(ground, &brush);               // what's drawn and what collides follow
}

int layer = engine->terrain.layer(ground, feet, NULL);    // TERRAIN_LAYER_GROUND, ... : the sound of a footstep
```

There's also `distance()` (to the ground, negative inside) and `up()`. Points are in the world. **Changes last as long as
the scene is played**: on stop, or the next time it's loaded, the terrain is as it was made.

## Baked lighting

Terrains are baked with the rest of the scene ([Baked lighting](Baked-Lighting)): lightmaps, static sun shadows, light
bounced on other objects, occlusion culling.

- **Each chunk is baked as a mesh of its own.** Sculpting one after a bake only takes the baked lighting away from the
  chunks it changes, which are lit in realtime until the next bake. Undoing gives it back.
- Painting doesn't: the light stays, but what it bounces is the old color's.
- **Only the full detail is baked.** The other levels of detail take their light from it.
- **Large terrains need fewer texels per meter.** A chunk of 1 m voxels is 32 m wide: at 8 texels per meter, 256 x 256
  texels when it's flat. A bake is limited to 256 pages: lower the texels per meter, or make the pages larger (**Project
  Settings > Lighting**).

### Vegetation

Plants are baked too: they shadow the ground, light bounces on them, and each one has its own small lightmap, grass included.

- They're as dense as the other lightmaps, as far as **Project Settings > Lighting > Vegetation** allows (128 MB by
  default): past it, all of them are made coarser together. What would still not fit, or a type without **Lightmaps**, is lit
  by the probes. 0 MB: all of them are.
- **Impostors** have their plant's light, averaged: what comes from above, what comes from below, and how much of the sun.
- **Sowing, erasing or sculpting** after a bake only takes their baked light from the plants of that type in the chunks it
  changes: the probes light them until the next bake. Undoing gives it back. The ground keeps the shadows of erased plants
  until then.
- **Opaque plants** leave the sun's shadow maps once baked. Leaves cut out by their texture stay in them, with sharp shadows:
  the baker can't see their holes, and lets half of the light through instead.

A forest of 1 km x 1 km (40,000 trees, 5,000 rocks, 350,000 tufts of grass) bakes in 22 s at 1 texel per meter and 64
samples, on a Radeon RX 6900 XT. Drawing it then takes about 3.4 ms of the card's time instead of 6.3 ms, nearly all of it
saved on shadow maps.

### For another baker

The terrains only rely on what `bake/bake.h` promises, not on how the light is computed.
`editor/authoring/terrain/terrain_bake` is all there is between them:

- `terrain_bake_add()` turns a terrain into `BakeMesh`es, one per chunk, with their charts (`vertex_charts`), and the
  layers' colors as vertex colors, which the baker takes as an albedo;
- a chunk's key (`terrain_chunk_bake_key()`) is made of the object's name, the chunk, and a hash of its mesh. The mesh is
  computed with integers: the same on every machine, in Debug and in Release;
- `terrain_bake_finish()` fills the texels of the charts' rectangles that no triangle covers. Lower levels of detail read
  some of them, when a chart isn't convex.

The lower levels' UVs are interpolated from the baked ones when the lightmap is loaded (`extend_uvs()` in
`src/scene/scene_lighting.c`, from `TerrainMesh::lightmap_sources`). **Anything else a baker stores per vertex has to be
extended there too.** The three sources of a vertex are always in the same chart: what's constant over a chart can be
copied from any of them.

## From afar

A whole terrain can be replaced by an [impostor](Impostors) when it's far away: an island on the horizon, a planet in the
sky. Select its object, then **Impostors > Bake for the selection**. Once it's sculpted again, or dug by a script, it's drawn
with its chunks until it's baked again.

It's the whole terrain or nothing: what the player stands on is always drawn with its chunks and their levels of detail.

## How it works

| | |
| --- | --- |
| `src/terrain/terrain.h` | The volume: samples, rays, brushes, undo patches. No GPU, no file |
| `src/terrain/terrain_mesh.h` | A chunk's triangles, for the renderer, the collisions and the baker |
| `src/terrain/terrain_plants.h` | The vegetation: sowing, erasing, following the ground |
| `src/scene/scene_terrain` | The chunks on the GPU, their level of detail |
| `src/scene/scene_vegetation` | The plants on the GPU, their levels of detail and their impostors |
| `src/renderer/render3d/render3d_crowd.c` | Crowds: the same mesh, tens of thousands of times |
| `src/physics/physics_terrain` | Their collision shapes, and the plants' |
| `src/renderer/shaders/render3d_common.slang` | The layers (`terrain_evaluate()`) |
| `editor/authoring/terrain/` | The generator, `.terrain` files, the bake |
| `editor/app/terrain_editor.cpp` | The menu, the panel, the brushes |

- **Samples**: each voxel's corner has its distance to the ground, on 16 bits, and a weight per layer. Chunks that are
  all air or all ground store a single value.
- **Meshes** (surface nets): one vertex per cell the ground goes through. Neighbors share their border, and meet
  exactly.
- **Levels of detail**: four per chunk, with cells of 1, 2, 4 and 8 voxels. **Detail > Full up to** is how far the first
  one goes, in chunks; each one after goes twice as far. Between two levels, *skirts* (strips going into the ground along
  the borders) hide the cracks.
- **After a change**, only the chunks it touches are meshed again, on every core, before the next frame is drawn. A chunk's
  collision is made again by the next physics step.
- **Chunks are culled one by one**, as any mesh is. `scene_terrain_set_filter()` leaves some out, for what would stand for
  them from afar.
- **Plants** are stored by the chunk they stand in, 28 bytes each: a position, a scale, an upright, a turn, a type.
- **They're drawn as crowds** (`render3d_add_crowd()`). A crowd's members stay in a buffer on the GPU. Each frame, the CPU finds
  those that each view sees, a chunk at a time then one by one, shadow cascades included. Each list is a single instanced
  draw, for both pipelines.
- **Where a level of detail, or the impostor, takes over** is decided plant by plant, with the same pattern of pixels as for
  objects.
- **Standalone games** have the same volume in their pack, compressed, and make the meshes when it's loaded.

## Limits

- 8192 chunks at most, empty ones included, and 64 along an axis: with 1 m voxels, 2 km wide. Larger voxels go further.
- On the graphics card, a chunk the ground goes through takes two entries of the
  [table of GPU resources](Rendering#bindless-gpu-layer-gpuh), four with baked lightmaps, and up to six while it's made
  again. The table's 65536 entries are enough for the largest terrain.
- A terrain is entirely in memory: up to 192 KB per chunk the ground goes through. There's no streaming.
- Details smaller than a voxel can't be sculpted, and a thin wall needs at least two voxels.
- 16 types of vegetation, and 1,048,576 plants, all types together.
- Plants aren't part of the baked occlusion culling: they never hide anything in it.
- With lightmaps, a terrain of more than about 1,000 chunks can fill the graphics card's table of resources (8192 entries):
  a message says so, and DirectX 12 may stop there. Use larger voxels, or turn off its **Lightmaps**.
- Plants don't move in the wind, and scripts can't sow them nor find which one they hit: a hit is the terrain's.
- [HLODs](HLOD) and the terrain's own impostor don't include its plants, which are still drawn over them.
- A terrain's body is static: it can't be dynamic, kinematic, nor a 2D one.
- Terrains aren't drawn by the 2D render path.
- Ray traced [realtime GI](3D-Rendering#realtime-gi) sees them with their layers' average colors.
