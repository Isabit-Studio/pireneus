#ifndef _EDIT_MESH_GPU_H_
#define _EDIT_MESH_GPU_H_

#include <stdint.h>

#include "assets/assets.h"
#include "meshedit/edit_mesh_geometry.h"

#ifdef __cplusplus
extern "C" {
#endif

// Editable meshes (edit_mesh.h) as GPU meshes. Built on first use and rebuilt whenever the mesh changes ; call
// edit_mesh_gpu_end_frame() once per frame, so that what's no longer drawn is released, a few frames later, once the
// GPU can't be using it any more.
typedef struct
{
    LevelMesh level;           // what the engine draws (assets/assets.h)
    EditMeshGeometry geometry; // the same on the CPU, for baking (bake/bake.h)
} EditMeshGpu;

const EditMeshGpu* edit_mesh_gpu_get(uint32_t handle); // NULL if the handle is unknown
void edit_mesh_gpu_end_frame(void);
void edit_mesh_gpu_clear(void); // the GPU must be idle

#ifdef __cplusplus
}
#endif

#endif // _EDIT_MESH_GPU_H_
