# Impostors

An impostor is what the engine draws in place of an object that's far away: a tree, a rock, a house, a whole floating
island or planet. The editor **bakes** it: it looks at the object from all around, and keeps what it sees, in a grid of small
images. From afar, a box of 12 triangles shows them, with the relief they hold.

It isn't a flat picture that turns to the camera. Each pixel finds where it meets the object, so an impostor:

- is lit by the sun, the sky, the point and spot lights, and the baked lighting, as the object is;
- casts shadows and receives them, and hides what's behind it;
- changes with the point of view, from every side, and from below if it was asked for.

Both pipelines draw them (Forward+, Deferred+), with the GPU-driven rendering or without.

- [Making one](#making-one)
- [Settings](#settings)
- [When it's used](#when-its-used)
- [With baked lighting](#with-baked-lighting)
- [With HLODs](#with-hlods)
- [In standalone games](#in-standalone-games)
- [How it works](#how-it-works)
- [Limits](#limits)

## Making one

Select one or several objects, then **Impostors > Bake for the selection**. It takes less than a second each, while the
editor goes on. Or, for one object: **Add Component > Impostor**, its settings, and **Bake**.

- It's saved in `Assets/Impostors`, as a `.impostor` file, and the object's *Impostor* component refers to it.
- **Objects that look the same share one**: the same model with the same material, whatever their position, rotation and
  scale. A forest of a thousand trees needs a single impostor per kind of tree.
- What can have one: models that aren't animated, editable meshes and [terrains](Terrain). Types of
  [vegetation](Terrain#vegetation) have theirs too, baked in the Terrain panel.
- To see what it looks like up close: **Show it up close**, in the component, while the object is selected.

**An object that changes is drawn as it is** until its impostor is baked again: another material, a mesh that's edited, a
terrain that's sculpted or dug by a script. Undoing gives the impostor back. The component tells when it's out of date, and
**Impostors > Bake those out of date** takes care of all of the scene's.

## Settings

| Setting | |
| --- | --- |
| **Views** | 8 x 8, 12 x 12 or 16 x 16 images. More of them: smoother when going around it |
| **View size** | 64, 128 or 256 pixels. Larger: it can be used from closer |
| **Seen from** | *Around and above*, for what stands on the ground; *Everywhere*, for what floats or flies. Islands and planets are everywhere by default |

Its size, under them, is that of the file, and of the video memory it takes:

| Views | View size | Size |
| --- | --- | --- |
| 8 x 8 | 128 | 4 MB |
| 12 x 12 | 128 | 9 MB |
| 16 x 16 | 128 | 16 MB |
| 16 x 16 | 256 | 64 MB |

A sixth more if the object emits light, and two thirds more if it has baked lighting.

## When it's used

**Distance: Automatic** is where its images become as sharp as the view: it follows the size of the object, the size of the
window and the field of view. A tree 7 m tall with 128 pixel views is replaced from about 60 m in a 900 pixel high
window; an island 100 m wide, from several hundred meters.

- Another distance can be set, in meters. Closer, it's blurrier, and its thinnest parts can look double.
- Around that distance, over a tenth of it, the object and its impostor are blended by a fine pattern of pixels. TAA hides it.
- It's never used from closer than about the object's own size.
- The [profiler](Editor#profiler) has how many are drawn.

What's gained depends on what's replaced. A thousand trees of 1900 triangles each, most of them replaced: 22,000 triangles
instead of 495,000, and a frame that takes about a third less time with Forward+, 15 to 20 % less with Deferred+ (Radeon
RX 6900 XT, DirectX 12). Heavier models gain more. A box of a few triangles gains nothing: what costs in an impostor is its
pixels.

## With baked lighting

An object with a lightmap has its light in its impostor too ([Baked lighting](Baked-Lighting)).

- Bake the lighting first, then the impostors. When the lighting is baked again, those that hold some are baked again on
  their own.
- **Objects that share an impostor don't have the same light**: theirs isn't in it. They're then lit by the probes, as
  what moves is.

## With HLODs

An [HLOD](HLOD) merges many objects into one, an impostor is one object's: they go well together. A
[static](HLOD#static) object is replaced by its impostor first, then, farther, by the proxy of its cell. Where the proxy
shows, the impostor doesn't: whichever comes first, an object is never drawn twice.

In a [partitioned world](World-Partition), the proxies also show what isn't loaded, which impostors can't do.

## In standalone games

The impostors that the game's scenes refer to are in its pack, as they are in the project. There's nothing to bake when
it runs.

## How it works

| | |
| --- | --- |
| `src/impostor/impostor.h` | The `.impostor` format, how the views are laid out, its textures on the GPU |
| `src/scene/scene_impostor` | What an object looks like (`scene_impostor_look()`), and from where its impostor is used |
| `src/renderer/shaders/impostor_common.slang` | Following a pixel's ray through the views, for every pass |
| `src/renderer/shaders/impostor.slang` | The box, the shadows, the capture |
| `editor/authoring/impostor/` | The baker: `impostor_capture.c` on the GPU, `impostor_build.c` on the CPU |
| `editor/app/impostors.cpp` | The menu, the component, what's waiting to be baked |

- **The views** are spread over an octahedron unfolded into a square (after Brucks' octahedral impostors). From above only,
  the whole grid is for the upper half: the views are closer to each other.
- **What's kept**, for each: color and coverage (BC3), normal (BC5), occlusion, roughness, metalness and depth (BC3), and if
  there's some, emitted light (BC1) and baked light (16-bit floats, half as large).
- **Drawing**: only the far sides of the box are rasterized, so the camera can't go through the near ones. Each pixel's ray
  is followed to the depth of the three closest views, which are blended. It writes the depth that it finds.
- **Normals aren't blended**: each pixel takes the one of a single texel of a single view, at random. Leaves face
  everywhere; their average would face the camera, and distant trees would be too bright with the sun behind it, too dark
  against it.
- **Coverage** is scaled in each mip level, for thin parts not to vanish with the distance.
- **Is it still the same object?** `scene_impostor_look()` is a hash of what it's made of: its mesh, its materials, its
  terrain's chunks. The file has that of the object it was made from. It's the same on every machine, and in the games.

`render3d_add_impostor()` draws one without a scene, `render3d_add_impostor_crowd()` tens of thousands.

## Limits

- Animated models can't have one.
- It's one object's: it doesn't merge several into one.
- What glows, or what's transparent, is as it was when it was baked. Water or glass isn't refracted.
- Ray traced [realtime GI](3D-Rendering#realtime-gi) lights them, but light doesn't bounce on them.
- [Reflection probes](Baked-Lighting) are captured with the objects themselves.
- They don't disappear farther still: each object is drawn, however small, unless an [HLOD](HLOD) replaces it with its
  neighbors.
