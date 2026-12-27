#ifndef _MODEL_RIG_H_
#define _MODEL_RIG_H_

// How model.c gets a file's rig (animation/animation.h) : its nodes, joints and clips. Not part of the
// public API, unlike model.h.

#include "animation/animation.h"
#include "renderer/renderer.h" // VertexSkin

#include "cgltf.h"
#include "ufbx.h"

// The rig being read, and where its importers find the file's own objects in it.
typedef struct
{
    AnimRig* rig;
    int* node_map;       // the file's node -> the rig's
    int* mesh_joints;    // per node of the file with a mesh : the joint that follows the node itself (what isn't
                         // skinned, and vertices no bone holds) ; -1 for the others
    int* skin_joints;    // the same : the first joint of its skin's, in the skin's order ; -1 : not skinned
    float (*mesh_to_model)[12]; // glTF, per node with a skin : takes its vertices to the model's space
} ModelRig;

// 0 if the file is a static model : no skin, and no clip that moves anything. Nothing to free then.
int model_rig_from_fbx(const ufbx_scene* scene, ModelRig* out);
int model_rig_from_gltf(const cgltf_data* data, ModelRig* out);

// Once every vertex is there : what each joint moves. The joints without vertices stay, with an empty box.
void model_rig_compute_bounds(AnimRig* rig, const MeshVertex* vertices, const VertexSkin* skins, int vertex_count);

void model_rig_free_maps(ModelRig* rig); // all but `rig` itself

// Keeps the strongest influences, normalized ; `fallback` alone if there's none.
void model_pack_skin(const int* joints, const float* weights, int count, int fallback, VertexSkin* out);

#endif // _MODEL_RIG_H_
