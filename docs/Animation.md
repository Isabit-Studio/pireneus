# Animation

Skeletal animation of 3D models (skinned meshes), in two steps that run on several threads, each on its own:

| Step | What it does | Where |
| --- | --- | --- |
| **Poses** | Samples the clips, blends them, computes the joints' matrices. | The CPU, every core. |
| **Skinning** | Moves the meshes' vertices to those joints. | The GPU (compute shader), or the CPU, every core. |

`--example skinned-animation` shows a crowd of up to 800 characters, and switches between them live.

## In the editor

A model whose file has clips gets an **Animation** section in the Inspector: the clip, its speed, where
it starts, whether it loops. Animations run in play mode; *Preview in the editor* runs them outside it too.
Changing an object's clip while it plays (`SceneObject.animation`) fades from one to the other.

- An animated object is left out of the [lighting bake](Baked-Lighting): the probe volume lights it.
- Picking and physics colliders use the pose the model was bound in, not the current one.

**Skinning** (Auto, CPU, GPU) is in the project's quality settings (`"skinning"`: 0, 1, 2). The profiler
shows what it costs.

## In code

```c
#include "animation/animation.h"

ModelData model;
model_load("character.glb", &model);                  // model.rig : its skeleton and clips, NULL if static
Mesh* mesh = create_mesh(model.vertices, model.vertex_count, model.indices, model.index_count);
GpuBuffer* skins = gpu_create_buffer(model.skins, sizeof(VertexSkin) * model.vertex_count);

Animator* animator = animator_create(model.rig);      // one per object
animator_play(animator, anim_rig_find_clip(model.rig, "Walk"), 1, 0.2f); // looping, 0.2 s fade

// Every frame :
animators_update(animators, count, delta_time);       // all of them at once

Render3DSkin skin = { model.vertices, model.skins, model.vertex_count, skins,
    animator_joint_matrices(animator), model.rig->joint_count };
SDL_memcpy(skin.bounds, animator_bounds(animator), sizeof(skin.bounds));
skin.revision = animator_revision(animator);
options.skin = &skin;                                 // Render3DDrawOptions, the same for each submesh
render3d_add(mesh, first_index, index_count, matrix, bounds, &material, &options);
```

- `skin` must stay as it is until `render3d_render()`.
- `animator_node_matrix()` gives a node's place in the current pose, to attach something to a hand.
- In a scene, `src/scene/scene_animation` does all of this.

## How it works

### Import (`editor/authoring/model/model_rig.c`)

- From **FBX** and **glTF**: skeletons, skins and every clip. Meshes with no skin of their own follow
  their node (a hat parented to the head's bone), so files that only move objects work too.
- Curves are resampled at a fixed rate: a pose takes no key search, only two neighboring rows of memory.
  Channels that never change are stored once, those equal to the rest pose not at all.
- 4 joints per vertex at most, the strongest ones.

### Poses (`src/animation/animation.c`)

`animators_update()` spreads the animators over the thread pool. One whose pose didn't change (paused, or
a finished clip) costs nothing. The bounds follow the pose: animated objects are culled like the others.

### Skinning (`render3d_skinning.c`, `skinning.slang`)

- Each object's vertices are deformed **once per frame**, whatever the number of submeshes and passes,
  into a buffer that all objects share. Its instance then says where they are, in place of the mesh's own:
  every pass of both pipelines, shadows and GPU-driven culling included, works unchanged.
- `Render3DQuality.skinning`: `RENDER3D_SKINNING_AUTO` picks the GPU where it has compute shaders, else the CPU
  (Metal for now). Both compute the same thing.
- On the CPU, jobs of 1024 vertices run across objects: big meshes are split, small ones share a job. The
  vertices are written straight into memory the GPU reads (`gpu_create_dynamic_buffer`).

### Threads (`src/jobs`)

`jobs_parallel_for()` is a small thread pool for work done every frame. `jobs_set_thread_limit()` caps
how many threads a call uses.

## Cost

800 characters of 6790 vertices and 21 joints (5.4 million vertices), Vulkan, Ryzen 7 7800X3D and Radeon RX 6900 XT:

| Threads | Poses | Skinning on the CPU |
| --- | --- | --- |
| 1 | 0.62 ms | 94 ms |
| 2 | 0.50 ms | 50 ms |
| 4 | 0.19 ms | 32 ms |
| 8 | 0.13 ms | 18 ms |
| 16 | 0.10 ms | 15 ms |

With skinning on the GPU, the CPU's part is 0.05 ms, and the whole GPU frame takes 6.6 ms, instead of 14 ms when
it reads vertices the CPU wrote. CPU skinning suits a few characters, or a GPU that has no time left.

## Limits

- Linear blend skinning: joints that twist a lot lose volume. No morph targets (blend shapes).
- Clips fade from one to the next; there are no blend trees, layers, inverse kinematics nor root motion.
- [Realtime GI](3D-Rendering) lights animated objects, but its rays don't see them: they cast no indirect shadow.
- TAA has no motion vectors: fast limbs may leave a faint trail, as any moving object does.
- 512 MB of deformed vertices per frame (8 million); objects beyond that stay in their bind pose.
