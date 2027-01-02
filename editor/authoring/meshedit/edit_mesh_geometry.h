#ifndef _EDIT_MESH_GEOMETRY_H_
#define _EDIT_MESH_GEOMETRY_H_

#include <stdint.h>

#include "assets/assets.h"
#include "meshedit/edit_mesh.h"
#include "renderer/renderer.h" // MeshVertex only : this module never calls the renderer

#ifdef __cplusplus
extern "C" {
#endif

// An editable mesh as triangles : flat-shaded (hard edges, the whitebox look), grouped into one part per material.
// For the editor's GPU meshes (edit_mesh_gpu.h), the baker and the asset compiler.
//
// Vertex colors are the materials' flat colors (asset_material_color()) : the baker's albedo. The 3D renderer ignores
// them (PbrMaterial::ignore_vertex_color) and samples the materials' textures.
typedef struct
{
    LevelMeshPart* parts;   // their materials' paths are the EditMesh's
    int part_count;
    MeshVertex* vertices;
    int vertex_count;
    uint32_t* indices;
    int index_count;
    int* vertex_faces;      // the face each vertex belongs to : a face is a lightmap chart
    float bounds[6];
} EditMeshGeometry;

void edit_mesh_geometry_create(const EditMesh* mesh, EditMeshGeometry* out_geometry);
void edit_mesh_geometry_free(EditMeshGeometry* geometry);

// What tells its shape from another (LevelMesh::shape) : the same once it was saved and read again.
uint32_t edit_mesh_geometry_shape(const EditMeshGeometry* geometry);

#ifdef __cplusplus
}
#endif

#endif // _EDIT_MESH_GEOMETRY_H_
