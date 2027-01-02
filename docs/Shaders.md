# Shaders (Slang)

Shaders are written once, in [Slang](https://shader-slang.org/), in `src/renderer/shaders/`, and feed
both backends:

| File | Contents |
| --- | --- |
| `sprite.slang` | 2D (`draw_vertices`): one vertex and one fragment shader. |
| `render3d_common.slang` | Included by the 3D shaders: bindless tables, per-frame and per-object data, lights, shadows, sky and clouds, probes, materials and the whole lighting model. |
| `tonemap.slang` | Included: the tone mappers. |
| `debug_view.slang` | Included by both pipelines: what the debug views show of a surface. |
| `debug_overlay.slang` | The debug tools' probes and boxes, drawn over the image. |
| `render3d.slang` | The passes both 3D pipelines share: shadows, sky, AO, MSAA resolves, volumetrics, TAA, bloom, tone mapping, FXAA, sharpening. |
| `forward_plus.slang` | Forward+: the prepass and shading pass. |
| `deferred_plus.slang` | Deferred+: the visibility buffer, its shading, screen-space reflections. |
| `gpu_culling.slang` | GPU-driven rendering (compute): culling, indirect draw arguments, the depth pyramid. Not compiled for Metal. |
| `skinning.slang` | [Animated meshes](Animation) (compute): their vertices, deformed once per frame. Not compiled for Metal. |
| `realtime_gi.slang` | Realtime GI's probes, with ray queries (`ps_6_5`). |
| `lightmapper.slang` | The [lightmap baker](Baked-Lighting#what-bakes)'s rays (compute), ray tracing emulated. Stands alone. Not compiled for Metal. |
| `lightmapper_rt.slang` | The same file, its rays traced with ray queries (`cs_6_5`). |

## Compilation

`cmake/pireneus_shaders.cmake` compiles every entry point twice, once for the whole project, into
`<build>/shaders`:

- **SPIR-V (Vulkan)**: `slangc -target spirv`, directly.
- **DXIL (DX12, Windows only)**:
  1. `slangc -target hlsl -D PIRENEUS_HLSL` writes HLSL to `<build>/generated_shaders`;
  2. the Windows SDK's `dxc.exe` compiles that HLSL.

  Slang's own DXIL backend isn't used, because it needs `dxcompiler.dll`, which Slang's release
  archives don't ship.
- **Metal Shading Language (Metal, macOS only)**: `slangc -target metal -D PIRENEUS_METAL`, written as
  `<SPIR-V name without .spv>.metal`. The Metal backend compiles that source at runtime, so Xcode's
  optional Metal Toolchain (which the offline `metal` compiler needs) isn't required.

The result is copied to `bin/<config>/shaders`, next to the programs, on every build (a change to shaders alone
is deployed too). A [standalone game](Standalone-Games) has its platform's shaders in its pack instead. Every entry point depends on every `.slang` file, since they include
each other.

To add an entry point, add a line to `PIRENEUS_SHADER_ENTRY_POINTS`:

```
"<source>,<entry point>,<stage>,<SPIR-V name>,<dxc profile>,<.cso name>"
```

The backends load the files by those output names.

Slang is downloaded as a prebuilt binary, for Windows, Linux (x86_64 and arm64; the glibc 2.27/2.28
builds, which also run in the Steam Linux Runtime SDK) and macOS (arm64 and x86_64). Elsewhere,
configuring warns that no shader gets compiled.

## Conventions

- **Metal** (`PIRENEUS_METAL`): the bindless tables are argument buffers. Slang lays an array out in an
  argument buffer only inside a `ParameterBlock`, and the Metal compiler refuses unsized arrays there:
  so each table is a `ParameterBlock` of its own, holding a fixed-size array (`METAL_BINDLESS_CAPACITY`,
  65536), and `g_textures`, `g_buffers`, `g_textures_ms` and `g_tlas` are macros to them. Slang gives them
  buffer indices 0, 1, 2 and 4, the push constants 3; `metal_renderer.m` binds them there.
  `NonUniformResourceIndex()` doesn't exist on Metal and becomes nothing. Two Slang shortcomings are
  worked around: `Texture2DMS.Load()` passes signed coordinates to MSL's `read()`, which only takes
  unsigned ones (`texture_ms_load()` spells the call out), and a `RaytracingAccelerationStructure` array
  gets no binding outside a `ParameterBlock`.
- **No runtime index into an array of a loaded struct**: `frame.shadow_view_projection[cascade * 4]`
  made Metal's compiler copy the whole `Frame` to memory for every vertex or pixel (the Bistro's shadow
  passes went from 180 ms to 14 ms on an M1 without it). Read such rows straight from the buffer, as
  `frame_shadow_row()` does; constant indices are fine.

- **Which object is drawn**: vertex shaders take `SV_DrawInstance` and call `draw_index()`, then pass the
  index on to the pixel shader (`nointerpolation`). `ids.w` alone isn't enough: in an indirect draw, the
  index is the first instance. HLSL's `SV_InstanceID` leaves it out, so on DX12 `SV_DrawInstance` is an
  instance-rate vertex attribute.
- **Constants** go in a `cbuffer` marked `[vk::push_constant]`: push constants on Vulkan, root
  constants (register `b0`) on DX12.
- **Matrices** arrive as four **row** `float4`s, applied with explicit `dot()`s. Their memory layout
  is therefore unambiguous between SPIR-V and HLSL.
- **2D** uses one combined texture (`t0`/`s0`).
- **3D**: bindless textures, multisampled textures and buffers, plus four fixed samplers declared as
  separate variables (`g_sampler_point`, `g_sampler_linear`, `g_sampler_anisotropic`,
  `g_sampler_panorama`). A D3D12 static sampler can't back an array.
- **Shared structures**: the structs shared with C (`Frame`, `Instance`, `Light`... in
  `render3d_internal.h`) mirror them exactly.
