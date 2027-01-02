# macOS

On macOS, the engine runs on SDL3 and **Metal**, its own backend (`src/renderer/metal`). Vulkan is
compiled too, for MoltenVK, but Metal is the default.

Tested on a MacBook Pro M1 (Apple silicon, arm64), macOS 27, with Apple clang 21 (Xcode).

## Build

Requirements:

- **macOS 13** or later on the machine running the build (Metal 3).
- **Xcode** or its **Command Line Tools** (`xcode-select --install`): Apple clang and the macOS SDK.
  Xcode's optional *Metal Toolchain* is **not** needed: shaders are compiled at runtime (below).
- **CMake 3.25** or later, and **Git** (`FetchContent`).
- **Ninja** (optional): `brew install ninja`. Without it, use CMake's default Makefiles.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build -j
```

```bash
build/bin/Release/pireneus-editor
```

The build targets the host's processor: arm64 on Apple silicon, x86_64 on an Intel Mac (Slang is
downloaded for both; Intel Macs haven't been tested). `CMAKE_OSX_DEPLOYMENT_TARGET` defaults to 13.0.

There is no backend dialog on macOS: Metal is picked unless `PIRENEUS_RENDERER=vulkan` says otherwise
(the environment variable, or the CMake option for the compiled-in default).

## The Metal backend (`src/renderer/metal/metal_renderer.m`)

Objective-C **without ARC**: Metal objects live in plain C structs, retained and released explicitly,
the way the other backends hold their handles. Every entry point that creates Objective-C objects runs
in an `@autoreleasepool`, since the engine's main loop has none. It implements all of `renderer.h` and
`gpu.h`:

- **Window**: SDL's Metal view and its `CAMetalLayer` (`BGRA8Unorm`, not sRGB, like the other
  backends' swapchains). The window's pass starts with the first `draw_vertices()` of the frame, after
  the frame's GPU passes; it clears the drawable the first time, and keeps it if a GPU pass comes in
  between.
- **Frames**: two in flight. `begin_frame()` waits for the command buffer last committed from the same
  slot. The GPU time is that command buffer's `GPUEndTime - GPUStartTime`.
- **Bindless tables**: argument buffers written by the CPU (Metal 3): a texture is its
  `gpuResourceID`, a buffer its `gpuAddress`. One table per kind (textures, multisampled textures,
  buffers, the two ray tracing scenes), of a fixed capacity (65536), bound at buffer indices 0 to 4 (see
  [Shaders](Shaders)). A texture or buffer has a single index, valid in the table of its kind.
- **Residency**: what is only reached through those tables must be made resident by hand: a
  `MTLResidencySet` attached to the queue on macOS 15 and later, else `useResources:` on every render
  encoder.
- **Ordering between passes**: Metal doesn't order passes that only read each other's results through
  argument buffers. Every encoder waits on a fence for the previous one's fragment stage, which plays
  the part of D3D12's transition barriers.
- **Deferred destruction**: a destroyed texture, buffer or mesh (and its table index) is released once
  every frame committed before, and the one being recorded, has completed.
- **Clip space**: +Y up and depth in [0, 1], like D3D12: no flip. Front faces are counter-clockwise.
- **Uploads and readbacks** go through a staging buffer, on a command buffer of their own that is
  waited for, like `begin_render_target_pass()`/`end_render_target_pass()`.
- **Compressed textures**: BC1, BC3, BC5 when `supportsBCTextureCompression` (every Apple silicon Mac).
- **Ray tracing**: Metal acceleration structures, when the GPU can trace from render pipelines
  (`supportsRaytracingFromRender`, which the M1 has). A bottom-level structure per (mesh, index range),
  built the first time it's used; a top-level one per frame in flight, with the draw's index as the
  instance's user ID (`InstanceID()` in the shaders).
- `gpu_supported()`: Metal 3 and argument buffers tier 2.

### Shaders

The Slang sources are compiled to **Metal Shading Language** at build time (`-target metal`, with
`PIRENEUS_METAL` defined), and the MSL is compiled by the driver the first time a pipeline needs it,
then kept for the run. All 34 entry points take about two
seconds to compile on an M1. Math is IEEE (`MTLMathModeSafe`), as with dxc and SPIR-V: Metal's default
fast math assumes there are no NaNs nor infinities. See [Shaders](Shaders) for what `PIRENEUS_METAL`
changes.

## Performance

Arrays inside a loaded struct must not be indexed with a value only known at run time: Metal's
compiler then copies the whole struct to memory first, for every vertex or pixel. That was the case of
`Frame.shadow_view_projection[cascade * 4]`, read in the shadow passes and the shading: on the Bistro,
the sun's four shadow cascades took 180 ms a frame on the M1. Reading the rows straight from the
buffer (`frame_shadow_row()`) brought them to 14 ms.

Measured on the [Bistro demo](Demo-Scenes) (Release, 1600 x 900, MacBook Pro M1, 8-core GPU), on its
own Custom quality settings (four 2048 shadow cascades, volumetrics, TAA): about **34 ms** a frame
with Deferred+, and 55 ms with Forward+ (MSAA 4x).

## macOS specifics

- **`SDL_GetBasePath()`**: for an executable outside an `.app` bundle, Foundation takes the
  `resources/` folder next to it (macOS file systems ignore case) for a bundle's `Resources` folder,
  and SDL returned that instead of the executable's folder. An `Info.plist` is embedded in the
  executable (its `__TEXT,__info_plist` section, `cmake/macos/Info.plist`) with
  `SDL_FILESYSTEM_BASE_DIR_TYPE = bundle`, which makes SDL return the executable's folder.
- **Trash**: `platform_move_to_trash()` uses `NSFileManager trashItemAtURL:`
  (`src/platforms/apple/apple_platform.m`), so the Finder's "Put Back" works.
- **Keyboard shortcuts**: Dear ImGui swaps Cmd and Ctrl on macOS, so the editor's Ctrl+Z, Ctrl+S...
  are Cmd+Z, Cmd+S. Positional keys are scancodes as everywhere.
- **Images** are decoded by stb_image, like on the other platforms, not by macOS's ImageIO.

## Vulkan through MoltenVK

The Vulkan backend still compiles on macOS. With MoltenVK installed (the LunarG SDK, or
`brew install molten-vk vulkan-loader`), `PIRENEUS_RENDERER=vulkan` uses it: the window is then
created for Vulkan, the instance enables `VK_KHR_portability_enumeration` and the device
`VK_KHR_portability_subset`. **Not tested**: MoltenVK wasn't installed on the test machine.

## Limitations

- **No `.app` bundle**: the build is a plain executable with its `resources/` and `shaders/` folders
  next to it, as on the other platforms. It isn't signed or notarized.
- **No Retina resolution**: the window isn't created with `SDL_WINDOW_HIGH_PIXEL_DENSITY`, so macOS
  scales it up on Retina screens. The engine works in window pixels throughout, while SDL's mouse
  coordinates are in points: supporting both needs a pass over the editor's input handling.
- **Trackpads**: the editor's middle-click pan has no trackpad equivalent yet.
- Not tested yet: baking (reflection probe captures read textures back), the profiler's process
  statistics, Intel Macs, macOS 13 and 14 (the `useResources:` path).
