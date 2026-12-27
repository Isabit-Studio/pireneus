#ifndef _MATERIAL_FILE_H_
#define _MATERIAL_FILE_H_

#include "assets/material.h"

#ifdef __cplusplus
extern "C" {
#endif

// The files of the materials and physics materials made in the editor (assets/material.h) : JSON. Paths are absolute.

void material_default(MaterialAsset* out_material);
int material_load(MaterialAsset* out_material, const char* path); // 0 on failure ; what the file leaves out is the default
int material_save(const MaterialAsset* material, const char* path); // 0 on failure

void physics_material_default(PhysicsMaterial* out_material);
int physics_material_load(PhysicsMaterial* out_material, const char* path);
int physics_material_save(const PhysicsMaterial* material, const char* path);

#ifdef __cplusplus
}
#endif

#endif // _MATERIAL_FILE_H_
