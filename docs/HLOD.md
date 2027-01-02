# HLOD and mesh baking

From afar, a city is thousands of objects that are a few pixels wide each. **HLODs** (hierarchical levels of detail) draw
it as a few ones: the static objects, level meshes and terrains of each part of the scene are baked into a **proxy**, a
single mesh with a single set of textures, that stands for them all.

The same baker merges [objects picked by hand](#baking-objects-into-one-model) into one model.

## Making them

1. Open the **HLOD** panel (**Window > HLOD**), and check **Replace static objects from afar**.
2. Save the scene, or press **Build**. It's done in the background, on every core: go on working.
3. Play. Proxies show from afar; **While editing too** shows them in the editor's view.

There's nothing to sort, group or name: cells are made from where objects are, and only those where something changed are
baked again.

| HLOD panel | Default | Effect |
| --- | --- | --- |
| Cells | 32 m | The finest ones; each level after that has cells twice as wide. In a [partitioned world](#with-a-partitioned-world), the world's |
| Distance | 96 m | About how far the finest proxies replace the objects; twice as far for each level after that |
| Error | 1 pixel | How much a proxy may differ from what it replaces, on a 1080p screen. More: lighter proxies |
| Textures | 1024 | A proxy's, at most |
| Thin foliage out | On | Fewer leaves, as large as it takes for a tree to cover as much |
| When the scene is saved | On | Build then, and after the lighting is baked. Until the editor is closed |
| While editing too | Off | Show the proxies in the view. Play mode always does |
| Shown | From afar | Or the objects only, or one level everywhere: to compare them |
| A color per level | Off | Tints the proxies |

They're saved next to the scene (`Town.scene`, `Town.hlod`). `pireneus-build` brings them up to date before it puts them
in the [pack](Standalone-Games): the file can be left out of version control.

## Static

Only what never moves can be baked. **Static**, at the top of the inspector, tells which objects are:

| Static | |
| --- | --- |
| Automatic | Yes, unless something may move it: a dynamic or kinematic body, a character controller, an animation, a script |
| Always | Yes, even with scripts: they never move it |
| Never | No: something else moves it, such as another object's script |

What has a moving body or an animation is never static, whatever was picked: the inspector says why.

A static object can be left out of some of what uses it, with the boxes below:

| | What it's for |
| --- | --- |
| Lightmaps | The [baked lighting](Baked-Lighting): it receives it, and casts baked shadows |
| HLOD | It's merged in the proxies. Without it, it's drawn itself, however far |
| World cells | In a [partitioned world](World-Partition), it comes and goes with its cell, rather than being followed |

In code, `scene_object_is_static_for()` (`scene/scene.h`) is the only thing to ask. Tools that bake objects must not
decide on their own.

## Baking objects into one model

**Object > Bake Into One Model...** makes a new model out of the selected objects, with a single material (a second one
for what's cut out, if there is any): a prop made of twenty pieces becomes one draw, seen from close too.

| | |
| --- | --- |
| Error | How far its surface may be from theirs: the more, the fewer triangles. 0: the same triangles, only the materials are merged |
| Textures | Their size. They're used in full, however small the object |
| Without what's shut in | Leaves out what can't be seen from outside. To uncheck for a building that players go into |
| Deactivate the objects | The model takes their place. They stay in the scene, hidden, to be baked again after a change |

It's a `.glb` file, in `Assets/Baked`, with its textures in it: an asset like any other, that other programs open too.
In a scene whose lighting is baked, bake it again afterwards: until then, the new model has no lightmap, and only gets the
light of the probes.

## With the rest of the engine

### With a partitioned world

The proxies are those of the [world's cells](World-Partition), and they're there before the cells are: what isn't loaded
yet shows from afar, up to the view distance. Placed scenes are in them. A proxy only leaves once all that it stands for
is in the scene, so nothing is ever missing in between.

Only static objects that go with their cell are merged: what's followed on its own could be anywhere.

### With baked lighting

Proxies take the light of the [lightmaps](Baked-Lighting) of what they replace, static sun shadows included, so nothing
changes when one shows. Bake the lighting first; the HLODs follow on their own.

### With terrains

A [terrain](Terrain) goes in chunk by chunk, from its full detail, with its layers baked. Where cells meet, a *skirt* going
down along the border hides the cracks. Sculpting a chunk draws it itself again, until the next build.

### With impostors

An object that has an [impostor](Impostors) is merged in the proxies as any other is. Its impostor only shows where no proxy
replaces the object.

## How it works

| | |
| --- | --- |
| `editor/authoring/proxy/proxy_bake.h` | The baker: meshes and materials in, one mesh and its textures out. No GPU, no file |
| `editor/authoring/proxy/proxy_simplify.h`, `proxy_unwrap.h`, `proxy_bvh.h`, `proxy_texture.h` | Its steps |
| `editor/authoring/proxy/proxy_terrain.h` | A terrain's surface, for the baker |
| `editor/authoring/proxy/proxy_scene.h` | What a scene's objects are made of, for the baker |
| `editor/authoring/proxy/proxy_object.h`, `proxy_export.h` | Objects into one model; `.glb` files |
| `editor/authoring/hlod/` | The cells, what has to be built again, `.hlod` files |
| `src/hlod/hlod_data.h` | The cells' tree and their meshes, as they're stored |
| `src/scene/scene_hlod.h` | Which ones to draw, reading them in the background |
| `editor/app/hlod.cpp`, `bake_selection.cpp` | The panel, and the window of *Bake Into One Model* |

**A proxy** is baked in four steps:

1. Triangles are gathered, and what can't be seen goes away: what's too small from there, and what no ray from outside
   reaches.
2. What's left is simplified as a single surface (quadric error metrics), as far as the error allows.
3. It's unwrapped, in charts packed into one square.
4. Each texel looks for the source it stands for with a ray, and takes its look: base color, normal, roughness,
   metalness, occlusion, emission, baked light.

What's cut out by its alpha (leaves, fences) has no surface to simplify. It keeps its triangles, fewer and larger from
afar, and its textures become tiles in the proxy's.

**The coarser levels** are baked from the proxies of the finer ones, not from the objects: a level costs about as much as
the previous one, however large the scene.

**Each frame**, the tree is gone down from the coarsest cells, and stops where the error, seen from there, is less than
what's allowed. There's a margin before going back, so walking along a limit doesn't change anything twice. Proxies
are read on a thread of their own, those needed soon first. What they replace is drawn until they're there.

**An object that isn't as it was** when its proxy was baked (`hlod_object_key()`) is drawn itself, and so is what shares
its cell. So a proxy never shows something that's no longer there, without having to build again at once.

`tests/hlod_test.c` checks all of it without a window nor a GPU ([how to run the
tests](World-Partition#how-its-built)).

## Measurements

Release build, DirectX 12, on a Radeon RX 6900 XT with a 16-thread CPU. GPU time of a whole frame, and how long building
takes from nothing with `pireneus-build`, the rest of the game included:

| | Without | With | Drawn | Building the game |
| --- | --- | --- | --- | --- |
| Amazon Lumberyard Bistro, seen from 290 m | 4.5 ms | 2.4 ms | 14 proxies for 981 parts of objects | 32 s |
| A terrain with 700 objects, from 330 m | 2.5 ms | 2.1 ms | 68 proxies for 833 parts | 26 s |
| A partitioned world, seen up to 2 km | 2.3 ms, but it ends at 192 m | 2.5 ms | 84 proxies, most of them for what isn't loaded | 90 s |

Once built, an object that moved takes its cell, and those above it, to be baked again: a second or two.

## Limits

- 3D only: sprites and tilemaps aren't merged.
- Details thinner than a proxy's texels disappear: railings, cables. Leave such an object out with its **HLOD** box if it
  has to be seen from afar.
- Around an object with no lightmap, in a cell where the others have one, the proxy takes the light of its neighbors.
- The ones of a large world take much of its pack. Smaller **Textures**, or a larger **Error**, make them lighter.
- Objects that scripts move, hide or recolor while playing must not be static.
