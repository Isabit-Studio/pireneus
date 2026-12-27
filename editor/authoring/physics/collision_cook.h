#ifndef _COLLISION_COOK_H_
#define _COLLISION_COOK_H_

#include "assets/assets.h"
#include "meshedit/edit_mesh.h"
#include "model/model.h"

#ifdef __cplusplus
extern "C" {
#endif

// Collision geometry, cooked for Box3D (see CollisionKind) : a single block of memory, that can be stored and used as
// it is. NULL if there's nothing to collide with, or no hull can be made.
void* collision_cook_model(const ModelData* model, CollisionKind kind);
void* collision_cook_edit_mesh(const EditMesh* mesh, CollisionKind kind);
size_t collision_size(const void* data, CollisionKind kind);
void collision_free(void* data, CollisionKind kind);

#ifdef __cplusplus
}
#endif

#endif // _COLLISION_COOK_H_
