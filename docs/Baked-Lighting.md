# Baked lighting

- Code: `editor/authoring/bake/` (the baker, `.bake` files), `editor/app/lighting.cpp` (the editor's side), `src/bake/`
  and `src/scene/scene_lighting` (using the result, in the editor and in games).
- Used by both [3D pipelines](3D-Rendering), and what Forward+ is meant to rely on.

The baker path traces the static geometry, on the graphics card or on the CPU: see [What bakes](#what-bakes).
Path vertices sample one light each, picked in proportion to what it would give: a scene's dozens of lamps
cost one shadow ray, not dozens.

| What | For | How |
| --- | --- | --- |
| **Lightmaps** | Static editable meshes, models and [terrains](Terrain) | Charts packed into pages: an editable mesh's faces, a model's flat surfaces. Every texel gathers the direct light of the baked lights, and the indirect light of all the lights and of the sky (path tracing, several bounces). |
| **Static sun shadows** | Everything static | How much of the sun's disk each texel and each probe sees past the static geometry, in the lightmaps' alpha and in the probes. The sun's shadow maps then only draw what moves. |
| **Probe volume** | Everything without a lightmap: anything moving, or the whole scene | [Adaptive](#adaptive-probe-volume): bricks of 4 x 4 x 4 probes, denser where there's geometry. Each probe holds L1 spherical harmonics of irradiance, and the share of the sky that reaches it. |
| **Occlusion culling** | Every static object | The space is cut into cells. For each cell, rays sample which static objects are potentially visible from it. |
| **Reflection probes** | Reflections | Captured by the renderer itself, after the rest: six faces, read back, turned into a prefiltered panorama. |

Everything is stored as irradiance / PI, the convention of the shaders' environment lighting.

## What bakes

After VRAD3, Valve's lightmapper for Source 2, which only runs on GPUs with ray tracing. Here the same bake
runs on any computer, with the first of these that works (**Project Settings > Lighting > Bake with** asks for one):

| `BakeDevice` | Rays | Needs |
| --- | --- | --- |
| `BAKE_DEVICE_RAYTRACING` | By the graphics card's ray tracing hardware, through inline ray queries (`lightmapper_rt.slang`) | DXR 1.1 or `VK_KHR_ray_query` |
| `BAKE_DEVICE_COMPUTE` | The hardware's work, emulated by compute shaders: a stack going down the CPU's own BVH to its triangles (`lightmapper.slang`, the same source) | DirectX 12 or Vulkan, with the GPU-driven renderer's features |
| `BAKE_DEVICE_CPU` | On every core, through a BVH (binned surface area heuristic) | Nothing: no renderer, any backend (Metal for now) |

- The algorithm is the same for all three, function by function (`bake.c`, `lightmapper.slang`): the same charts,
  the same sampling points. Their lightmaps only differ by a little noise.
- What fails on the way (a shader, memory, a lost GPU) is done again with the next one down, with a message in the log.
- The graphics card works in slices of about 30 ms between two frames (`bake_update()`), sized from how long
  the last ones took: the editor stays usable, and no slice comes near the two seconds after which systems reset a GPU.
- The first bake after a driver update waits for the driver to compile the shaders: a few seconds, of which up to
  two freeze the editor.
- The charts, denoising, sharpening, and occlusion culling stay on the CPU.

The Bistro's interior (1 million triangles, 8 texels per meter, 256 samples, Ryzen 7 7800X3D and Radeon RX 6900 XT):

| | Lightmaps | Whole bake |
| --- | --- | --- |
| Ray tracing hardware | 1.3 s | 4 s |
| Emulated | 3.3 s | 6 s |
| CPU | 63 s | 66 s |

## In the editor

- **Lighting > Bake lighting** bakes the open scene, in the background, with its progress shown. The
  reflection probes are captured right after.
- Right under it, **Crispness** and **Grain**: two optional effects of the [lightmaps' look](#the-look-smooth-crisp-a-little-dirty),
  each with its strength, for the next bake. Both on by default. The same as in the project's settings.
- **Lighting > Capture reflection probes** captures them alone.
- **Lighting > Use baked lighting** and **Occlusion culling** turn each off, to compare.
- The result is saved next to the scene, `Assets/Scenes/<scene>.bake`, and loaded with it.
- Settings: **Project Settings > Lighting**: what bakes, texels per meter, page size, samples, anti-aliasing
  samples, crispness, grain, bounces, static sun shadows, probe spacing (min and max), rays per probe, culling
  cell size, and how much memory the lightmaps of the vegetation may take. **Bake lightmaps** off lights the static geometry with the probes too.
- **Object > Adaptive Probe Volume** chooses where the probes go: see [Volumes](#volumes).
- **Lighting > Show probes** draws the probes, in the color of their light. Red: buried in geometry.
- To check a bake (texel density, pages, what the probes give, where they are buried): the
  [rendering debug tools](Editor#rendering-debug).

What gets baked:

- Editable meshes and models that are [static](HLOD#static), unless hidden, 2D, or left out with their **Lightmaps** box.
- [Terrains](Terrain#baked-lighting), a mesh per chunk, and their [vegetation](Terrain#baked-lighting), a lightmap per plant.
- [Impostors](Impostors#with-baked-lighting) hold their object's light: they're baked again after the lighting.
- Tool materials (nodraw, clip) neither block nor bounce light.
- Material assets bounce their base color; bake again after changing one. On a mesh's faces, what they emit isn't
  baked, and their cutouts block light as if they were solid: put the material on the whole object for both.
- Alpha-tested materials (foliage) are lit but don't block light: the baker can't see their holes. Their
  shadows stay realtime, in the sun's shadow maps. A terrain's plants let half of it through instead.

## Adaptive probe volume

After [Unity's adaptive probe volumes](https://docs.unity.com/en-us/engine/6000.3/manual/lighting-overview/lighting/probevolumes/concept).
It only needs buffer reads in the shaders: global illumination for GPUs **without ray tracing** (where
[realtime GI](3D-Rendering#realtime-gi) isn't available), on every backend and in both pipelines.

- **Bricks**: 4 x 4 x 4 probes. Where a brick comes near geometry, it's split into 27 bricks three times
  denser, down to the min spacing. With 1 m and three densities: 1, 3 and 9 m between probes. A scene that
  would take more than 131,072 bricks is baked with a wider spacing.
- **Per pixel**: each pixel finds the finest brick at its position (one read per density), and
  interpolates its eight probes.
- **No seams**: where two densities meet, the finer side's extra probes take the coarser side's
  interpolated light, so that both agree along the whole face. Unity hides those seams with noise instead.

### Volumes

**Object > Adaptive Probe Volume** adds a volume to the scene: where the bake puts probes, and how dense. It
is a component (**Add Component** works too), saved with the scene; the bake reads it.

| Mode | Probes |
| --- | --- |
| **Local** | In a box: a building, a room. Its size is in the Inspector; it moves, turns and scales with the object. **Fit to scene** and **Fit to selection** set it once. |
| **Scene** | Around all of the static geometry, whatever its size at the time of the bake. |
| **World** | Around everything in the scene: moving objects, lights and local volumes too. For what moves far from the static geometry. |

- **A scene without any volume** (or with only hidden ones) is baked as with one Scene volume.
- **Override spacing** gives a volume some of the project's densities: its min spacing where there's
  geometry, its max spacing elsewhere. The same value for both: as dense everywhere. A density finer than
  the project's min spacing isn't possible: lower that one, and override it where it's too much.
- **Overlaps**: Local wins over Scene, Scene over World, then the smallest volume. So a small Local volume
  can be denser than the Scene one around it, or coarser (a backdrop).
- Volumes are filled with whole bricks: probes go a little past a volume's walls, up to the size of its
  coarsest bricks (three times its max spacing). Where two overlap, a brick on the border takes the denser.
- **Outside the volumes** there are no probes: what has no lightmap gets the sky's light there. If some static
  geometry is outside, the static objects go back into the sun's shadow maps, so that what moves out there
  is still in their shade.

After Unity's, whose modes are Local, Scene and Global. A project's scenes are baked one by one here: World
stays within its scene.

Against light leaks:

- lookups move a little along the normal and toward the eye;
- probes behind the surface count little;
- probes buried in geometry are left out. Near a surface, they're baked from just outside it (a virtual
  offset), with a low weight: they may have come out on the wrong side of a wall. Deeper, they take their
  neighbors' light (dilation), as a last resort;
- walls thinner than the min spacing can still leak: make them thicker, or the spacing smaller.

### Probes instead of lightmaps

With **Bake lightmaps** off, the probes light everything. The Bistro, 2 m between probes and 64 rays each:
12 seconds with the scene's loading, and an 8 MB file. Indirect light is less detailed, and the sun's
shadows stay in the shadow maps (probes are too coarse for them).

### What can change without baking again

- **The sky** (its colors, its intensity). Each probe knows how much of the sky reaches it, bounces
  included, and only the *difference* with the baked sky goes through it: exact while the sky doesn't
  change, approximate after. Objects with a lightmap get it too. Bounces of the sky's light don't take the
  surfaces' colors in that difference.
- Not **the sun's bounces**, nor the lamps', nor moved static geometry: bake again.

### Not there (yet), from Unity's

Lighting scenarios (blending between several bakes), streaming, adjustment volumes, rendering layers.

## Lightmaps on models

- A model's triangles are grouped into **charts** when it's loaded (`model.c`): connected surfaces, across
  the file's hard edges and texture seams, whose normals stay within 37 degrees of their first
  triangle's. A plane projects such a chart without folding it. A vertex shared by two charts is
  duplicated: a model has a few more vertices than its file (a third more for the Bistro).
- The baker turns each chart the way that takes the smallest rectangle, along one of its edges, then packs it. No
  padding: UVs run from the center of a chart's first texel to that of its last, and bicubic filtering is kept within
  the chart's rectangle, known for each vertex (`bake_object_lightmap_rects()`). Texels are baked up to three
  texels from the triangles. A chart narrower than a texel one way is one texel that way (a molding is a row, a
  bolt a single texel).
- Each **submesh** gets its lightmap on one page (it's drawn with one texture). Parts are gathered onto
  pages first, then each page's charts are packed together, tallest first.
- The Bistro (2.8 million triangles, 137,000 m²) at 4 texels per meter: about 500,000 charts, 5.5 million
  texels on three 2048 x 2048 pages. Detail costs texels: double the density, three times the pages.

- That bake takes a minute and a half on a 16-thread CPU with 16 samples and probes every 2 m. Time grows
  with the samples and with the square of the density: start low, and raise them for the final bake.

## The look: smooth, crisp, a little dirty

Baked shadows with no trace of the texels' grid, contacts that stay sharp, and surfaces that aren't too clean:

1. **Stochastic anti-aliasing**, when baking. Each sample starts from another random point of the texel
   (an Owen-scrambled Sobol sequence), 1.5 texels wide: a shadow's edge is an average, not a staircase.
   **Anti-aliasing samples** says how many of them look at the baked lights and the sun.
2. **Bicubic filtering**, when rendering (**Quality > Lightmaps**, `Render3DQuality::lightmap_bicubic`), as
   Half-Life 2 got in 2024. Bilinear filtering is creased along the texels, which draws a grid over soft shadows. A cubic B-spline isn't:
   16 texels, in four bilinear reads.
3. **Crispness** (optional: `BakeSettings::sharpness_enabled`, `sharpness`), in the lightmaps themselves. A B-spline blurs: 1 makes up for it, more
   makes shadows and contacts crisper. The halo it gives is limited. 1.25 by default.
4. **Grain** (optional: `BakeSettings::grain_enabled`, `grain`): a light noise left on purpose, partly each texel's own, partly a few texels
   wide. It multiplies the light, so it shows in the shade as in the light, and it roughens the sun's penumbras.
   5 % by default; 0 for none.

Worked out on slanted shadow edges: they stray from a straight line by 0.01 texel, against 0.05 to 0.06 with
one-texel-wide samples and bilinear filtering.

- Crispness and grain are baked in: bake again after turning them on or off, or changing them. Bicubic filtering isn't.
- Without crispness, bicubic filtering leaves shadows softer than they were gathered.
- The sun's shadows, in the pages' alpha, go a little below 0 and above 1 along their edges: that's what keeps those
  straight. Clamp them after filtering, not before.

## Noise

- The lightmaps' indirect light is **denoised** (an edge-avoiding a-trous filter, guided by each texel's
  variance, normal and position): on the CPU, 16 to 32 samples are often enough. The baked lights' own shadows aren't
  filtered, and stay sharp.
- A sample that starts inside other geometry (the floor under a wall) doesn't count, and a texel that only has such
  ones takes its neighbors' light: no dark lines along the walls.
- A single ray that makes most of a texel's light (a firefly) is limited: a very low sample count is a
  little darker than a high one.

## Lights inside their lamp

A light shut in by geometry nearer than 30 cm all around (a bulb in its lantern) isn't shadowed by what's
that close: glass is opaque to the bake, and would keep all of its light in. A light merely near a wall is
still shadowed by it.

## Static sun shadows

With **Static sun shadows** on (the default), the bake also stores how much of the sun's disk (its
softness, from the look) each texel and probe sees past the static geometry:

- objects with a lightmap read it from their lightmap's alpha;
- everything else (moving objects, foliage, parts without a lightmap) from the probes;
- static objects are left out of the sun's shadow maps: those only hold what moves and alpha-tested
  foliage. Without either, no shadow map is drawn or read at all;
- a pixel takes the darker of the baked and the realtime shadow, so moving objects still cast and receive.

Only right while the sun stays where it was baked: the editor stops using them as soon as it moves, until
the next bake. Volumetric fog is shadowed by the probes too.

## Light modes

The Light component has a mode:

| Mode | Direct light | Bounces | Cost at runtime |
| --- | --- | --- | --- |
| **Realtime** | Every frame | None baked | Full |
| **Mixed** (default) | Every frame, shadows included | Baked | Direct light only |
| **Baked** | Baked into lightmaps and probes | Baked | None: the light isn't drawn at all once baked |

The sun is always mixed: its direct light stays realtime, and its bounces are baked. Its shadows from the
static geometry are baked too (see above).

To simplify a scene's rendering, set every light that doesn't move to **Baked**: once baked, they cost
nothing, neither shading nor shadow maps. Static geometry gets their light from its lightmap, sharp
shadows included; what moves gets it from the probes.

## Objects and their data

- An object's baked data is found by its name's hash (`bake_key()`).
- A lightmap only applies if the mesh still has the same vertex count. After editing a mesh, bake again.
- Files from before model lightmaps (`PIRBAKE1`) are still read: their lightmaps, without sun shadows.
- Files from before the bicubic filtering (`PIRBAKE1` to `PIRBAKE3`) don't have the charts' rectangles: it may bleed from a
  chart to the next one, until the next bake.
- Files from before the vegetation's lightmaps (`PIRBAKE1` to `PIRBAKE4`) are still read: the probes light it.
- Files from before the adaptive probe volume (`PIRBAKE1`, `PIRBAKE2`) lose their probes, and with them the
  use of the sun's baked shadows, until the next bake. Their lightmaps still work.
- Occlusion culling only hides objects from the camera: their shadows are still drawn. It adds to the
  [GPU's own](3D-Rendering#gpu-driven-rendering-and-occlusion-culling), which needs no bake.

## API

```c
BakeJob* job = bake_start(meshes, mesh_count, crowds, crowd_count, lights, light_count, volumes, volume_count, &settings); // copies its inputs
bake_update(job);                             // every frame, before begin_frame() : the graphics card's work
float progress = bake_progress(job, &stage);  // and bake_device(job) : what it runs on
BakeResult* result = bake_finish(job);        // when bake_done(job) ; NULL if cancelled
bake_save(result, path);                      // and bake_load(path)

bake_object_lightmap(result, bake_find_object(result, key), vertex_count, &uvs, &part_pages, &part_count); // + bake_page_pixels()
bake_object_lightmap_rects(result, object);   // what bicubic filtering may read, for Render3DLightmap::rects
bake_sun_shadows(result, direction);          // whether the sun's static shadows are in, and where it was
bake_probe_volume(result, &volume);           // the GPU buffer's contents and layout
bake_probe_layout(result, probes, &probe_count, bricks, &brick_count); // where they are, to show them
bake_probes_cover_scene(result);              // 0 : the volumes leave some static geometry out
bake_object_visible(result, key, point);

const BakeCrowdGroup* group = bake_find_crowd_group(result, key); // which crowd, and where its places start
const BakeCrowdLightmaps* crowd = bake_crowd(result, group->crowd); // its vertices' UVs, and each place's corner in a page
```

`BakeMesh` gives a static object's triangles, in its GPU mesh's vertex order (lightmap UVs are per
vertex), the chart of each vertex, and its parts (`BakePart`: a submesh's range, whether it gets a
lightmap, whether it blocks light). `EditMeshGpu` and `ModelData::vertex_charts` keep those on the CPU for
this. The sun's `BakeLight` asks for its static shadows with `static_shadows`.

`BakeCrowd`: one mesh in thousands of places (vegetation). It's traced as an instance: its triangles are there once,
whatever the device. It's unwrapped once too, and each of its places gets a rectangle of its own in pages that only crowds
have, which are filled one at a time (`bake_crowd.c`). Its places go by groups, each with a key: one that isn't found any more
at runtime, as its places changed, is lit by the probes alone. `render3d` takes it as `Render3DDrawOptions::crowd_lightmap`.

`BakeVolume`: a volume's type, box and levels of density. None: the whole scene.

In `render3d`, `Render3DProbeVolume::sun_shadows` says the probes and lightmaps hold the sun's static
shadows, and `Render3DDrawOptions::static_shadows` marks the objects they cover.
