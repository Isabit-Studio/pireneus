#include "model/model_material.h"

#include <SDL3/SDL.h>

static void slots_of(const ModelMaterial* material, int out[MODEL_SLOT_COUNT])
{
    out[MODEL_SLOT_BASE_COLOR] = material->base_color_texture;
    out[MODEL_SLOT_EMISSIVE] = material->emissive_texture;
    out[MODEL_SLOT_NORMAL] = material->normal_texture;
    out[MODEL_SLOT_METALLIC_ROUGHNESS] = material->metallic_roughness_texture;
    out[MODEL_SLOT_OCCLUSION] = material->occlusion_texture;
}

int model_slot_is_srgb(int slot)
{
    return slot == MODEL_SLOT_BASE_COLOR || slot == MODEL_SLOT_EMISSIVE;
}

void model_texture_slots(const ModelData* model, int* out_slots)
{
    for (int t = 0; t < model->texture_count; t++)
    {
        out_slots[t] = MODEL_TEXTURE_UNUSED;
    }

    for (int m = 0; m < model->material_count; m++)
    {
        int textures[MODEL_SLOT_COUNT];
        slots_of(&model->materials[m], textures);

        for (int slot = 0; slot < MODEL_SLOT_COUNT; slot++)
        {
            if (textures[slot] != MODEL_NO_TEXTURE && out_slots[textures[slot]] == MODEL_TEXTURE_UNUSED)
            {
                out_slots[textures[slot]] = slot;
            }
        }
    }
}

void model_material_convert(const ModelMaterial* source, const PbrTextureInfo* infos, PbrMaterial* out, int out_textures[MODEL_SLOT_COUNT])
{
    render3d_default_material(out);
    out->metallic = source->metallic;
    out->roughness = source->roughness;
    out->normal_scale = source->normal_scale;
    out->occlusion_strength = source->occlusion_strength;
    out->alpha_cutoff = source->alpha_cutoff;
    SDL_memcpy(out->emissive, source->emissive, sizeof(out->emissive));

    // The base color factor is already in the vertices' colors.
    slots_of(source, out_textures);

    if (source->normal_texture != MODEL_NO_TEXTURE)
    {
        out->normal_y_down = infos[source->normal_texture].normal_y_down;
    }

    // A packed map without occlusion (the Bistro's) : read as is, it would block all the indirect light,
    // baked or not.
    if (source->occlusion_texture != MODEL_NO_TEXTURE && infos[source->occlusion_texture].red_empty)
    {
        out_textures[MODEL_SLOT_OCCLUSION] = MODEL_NO_TEXTURE;
    }

    // Foliage and the like : a cutout, when the file can't say and the base color's alpha does.
    if (source->alpha_from_texture && out->alpha_cutoff <= 0.0f && source->base_color_texture != MODEL_NO_TEXTURE &&
        infos[source->base_color_texture].alpha_mask)
    {
        out->alpha_cutoff = 0.5f;
    }
}
