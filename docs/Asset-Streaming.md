# Asset streaming

A game has more textures and meshes than a graphics card has memory, and shows little of them at once: a wall across the
street needs a sixteenth of its texture's texels, or less. **Streaming** keeps in video memory the mips of textures and
the levels of detail of meshes that show, reads the others from the [pack](Standalone-Games) as the camera comes near,
and lets them go when something else needs the room.

There's nothing to prepare: no size to pick, no level to make, no group to fill. It's on by default, in the built game.

## Settings

**Project Settings > Quality > Asset streaming** (`"streaming"` in `project.pireneus`):

| Setting | Default | Effect |
| --- | --- | --- |
| Load textures and meshes as they're needed | On | Off: everything a scene uses is loaded in full |
| Memory budget | Automatic | Video memory for all that's streamed. Automatic: 85% of what the system grants the game, less what the rest of it takes |
| Texture detail | 0 mips | 0: about a texel per pixel. -1: one for two pixels, four times less memory |
| Mesh error | 1 pixel | How far a simplified mesh may be from the real one, in the image. 0: never simplified |

The quality presets change the last two, and leave the others alone.

**When what shows doesn't fit in the budget**, everything gets blurrier together: half a level, one, two... whatever it
takes, and twice as much for what's out of sight. Nothing is then much worse than what's next to it, and the budget is
never exceeded, except by what's always there (below).

## What is streamed

| | |
| --- | --- |
| Textures of materials | Mip by mip. Their last 64 KB or so are always there: nothing is ever missing, only blurry for a moment |
| Models | By pieces of about 3 MB, and by level of detail. Pieces under 192 KB are always there |
| Models with a skeleton or parts that move, on an object that isn't [static](HLOD#static) | Their textures are; their meshes are loaded in full, and still drawn with fewer triangles from afar |
| Level meshes, terrains, [HLODs](HLOD), [impostors](Impostors), lightmaps, skies, sprites | No: they're small, or come and go on their own |
| Sounds | Long ones are decoded as they play (see [Audio](Audio)) |

Simplified levels are made when the game is built, by merging vertices along edges. They only use vertices the model
already has, so levels share them, and a level costs little more than what it adds. Seams of textures and the charts of a
[lightmap](Baked-Lighting) stay in place.

A scene starts once all that shows is there. After that nothing is waited for: a camera that jumps to another place sees it
blurry for a few frames.

In a [partitioned world](World-Partition), textures and models come with the cells that use them, with only their
coarsest levels, and the rest follows by distance.

## Seeing what it does

- **View > Debug View > Texel density**, in the editor: the base color's texels per pixel. Red: finer than what shows,
  which a game leaves out of memory. Green: about one. Blue: blurred, even in full.
- `--frames <n>`, in a built game, ends with a line such as:

  ```
  Streaming : 224 textures and 97 meshes, 374.4 MB out of 1154.7, budget 13160 MB, 0 on their way ; it took 3.227 ms at worst.
  ```

- `asset_streaming_get_stats()`, in code.

**The editor always loads everything in full**, play mode included: it works from the source files, which have no levels.
How a game streams can only be seen in the built one.

## How it works

| File | Role |
| --- | --- |
| `editor/authoring/detail/mesh_simplify.c` | Takes triangles away from a mesh, and measures how far that moves its surface |
| `editor/authoring/detail/mesh_detail_build.c` | Cuts a model into pieces, levels and clusters |
| `src/streaming/mesh_detail.h` | What comes out of it, as the pack stores it |
| `src/scene/scene_detail.c` | How closely the camera sees each object: which levels to want, which one to draw |
| `src/streaming/stream_plan.c` | Which levels fit in the budget. Only arithmetic |
| `src/streaming/asset_streaming.c` | Reads them, and puts them on the GPU |

**What's wanted** is worked out 20 times a second, for every object the scene draws:

- A model is known by clusters of 16 to 512 neighboring triangles: a box, and how dense its texture coordinates are there.
  The distance to the box, the density and the field of view give how many pixels the whole texture would cover.
  Shaders report nothing, so it works the same everywhere, and before the first image.
- A mesh's level is the coarsest whose error is under *Mesh error* pixels at that distance.

**Levels are entries of the pack** (`PAK_STREAMED`), read and decompressed by its background thread, the coarsest first.
At most 48 MB are on their way at once, for their order to follow the camera.

**Nobody sees assets change.** A `Texture*` or a `Mesh*` stays the same while a larger copy is filled, 256 KB at a time, for
1 ms per frame at most. Then their contents are swapped (`gpu_resize_texture()`, `gpu_write_texture()`,
`gpu_swap_textures()`, and the same for meshes: see [Rendering](Rendering#bindless-gpu-layer-gpuh)). Going back to fewer
levels is a copy on the GPU.

**What's no longer needed stays** for as long as there's room: who turns around finds it still there. What went the
longest without being wanted leaves first.

### Adding another kind of asset

`asset_streaming_add_texture()` and `asset_streaming_add_mesh()` take an `AssetStreamingSource`: three functions that
start a read, take its result and cancel it. The pack is one; a download, or textures made on the fly, would be others.

Every frame says what it wants (`asset_streaming_want_texture()`, `asset_streaming_want_level()`) when
`asset_streaming_is_due()`, then calls `asset_streaming_update()`.

## Measurements

The [Bistro](Demo-Scenes), 224 streamed textures and 2.8 million triangles, in 1280 x 720 on a Radeon RX 6900 XT, Release
build:

| | In full | Streamed |
| --- | --- | --- |
| Textures and meshes | 1155 MB | 374 MB |
| Video memory, in all (DirectX 12) | 2042 MB | 1146 MB |
| Video memory, in all (Vulkan) | 2002 MB | 1234 MB |
| Difference between the two images | | 0.2 to 0.4 out of 255 on average |

- With a budget of 300 MB, the image is 0.9 out of 255 away. With 150 MB, it's visibly blurrier.
- The main thread spends 0.2 to 0.3 ms per frame on it while levels come in, and next to nothing once they're there. Its
  longest frame took 3 to 4 ms.
- While a whole street loads at once, DirectX 12 misses a few vertical blanks (frames of 20 to 25 ms): that's Windows giving
  the game new memory.
- 256 statues of 180 000 triangles: 2.4 million triangles are drawn instead of 13.6, in 3.3 ms instead of 7.0.
- The pack takes 764 MB instead of 724, and 19 seconds to make instead of 14.

`pireneus-streaming-test` (`-DPIRENEUS_BUILD_TESTS=ON`) checks the plan, the simplifier and the loading, with no window.

## Limits

- Textures that aren't made of whole blocks all the way down (a width like 1000) keep the levels from there on in memory.
- A model whose file has a skeleton or an animation is loaded in full as soon as one of its objects isn't static. Make it
  **Always** static where it never moves.
- Metal has the functions it takes, which haven't been run on a Mac yet.
