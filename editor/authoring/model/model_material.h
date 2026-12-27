#ifndef _MODEL_MATERIAL_H_
#define _MODEL_MATERIAL_H_

#include "model/model.h"
#include "render/pbr_texture.h"
#include "renderer/render3d/render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

// The materials of an imported model, for the 3D renderer. Shared by the editor, which loads their textures, and the
// asset compiler, which only refers to them.

typedef enum
{
    MODEL_SLOT_BASE_COLOR,
    MODEL_SLOT_EMISSIVE,
    MODEL_SLOT_NORMAL,
    MODEL_SLOT_METALLIC_ROUGHNESS,
    MODEL_SLOT_OCCLUSION,
    MODEL_SLOT_COUNT
} ModelTextureSlot;

// How each of the model's textures is used : MODEL_TEXTURE_UNUSED, or by its first slot (a ModelTextureSlot).
#define MODEL_TEXTURE_UNUSED (-1)
void model_texture_slots(const ModelData* model, int* out_slots);
int model_slot_is_srgb(int slot);

// `infos` : what loading each of the model's textures found. The material's textures are left NULL ; `out_textures`
// gets their indices, or MODEL_NO_TEXTURE, per slot.
void model_material_convert(const ModelMaterial* source, const PbrTextureInfo* infos, PbrMaterial* out_material, int out_textures[MODEL_SLOT_COUNT]);

#ifdef __cplusplus
}
#endif

#endif // _MODEL_MATERIAL_H_
