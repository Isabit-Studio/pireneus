// The asset editor : the window where the assets made in the editor (materials, physics materials) are
// changed. What's changed shows in the scene at once, and is saved to the asset's file when the mouse or the
// keyboard lets go of it. The scene's undo doesn't cover it : Revert goes back to how the asset was opened.

#include "editor.h"

static char edited_path[ASSET_PATH_SIZE]; // "" : nothing open
static int edited_type;                   // AssetType
static bool unsaved;
static bool take_focus;

// By type : what's edited, and as it was when it was opened.
static MaterialAsset material;
static MaterialAsset opened_material;
static PhysicsMaterial physics_material;
static PhysicsMaterial opened_physics_material;

static void save(void)
{
    if (!unsaved)
    {
        return;
    }

    unsaved = false;

    int saved = edited_type == ASSET_MATERIAL ? asset_save_material(edited_path, &material) : asset_save_physics_material(edited_path, &physics_material);

    if (!saved)
    {
        // What was set stays in use, only the file is behind.
        editor_set_status("Could not save '%s'.", edited_path);
    }
    else if (edited_type == ASSET_MATERIAL)
    {
        editor_forget_asset(edited_path); // for its thumbnail
    }
}

void editor_open_asset_editor(const char* path)
{
    char copy[ASSET_PATH_SIZE]; // `path` may be the edited one
    SDL_snprintf(copy, sizeof(copy), "%s", path);
    save();
    edited_path[0] = '\0';

    AssetType type = asset_type_for_file(copy);
    const MaterialAsset* found_material = type == ASSET_MATERIAL ? asset_get_material(copy) : NULL;
    const PhysicsMaterial* found_physics = type == ASSET_PHYSICS_MATERIAL ? asset_get_physics_material(copy) : NULL;

    if (found_material)
    {
        material = opened_material = *found_material;
    }
    else if (found_physics)
    {
        physics_material = opened_physics_material = *found_physics;
    }
    else
    {
        editor_set_status("Could not read '%s'.", copy);
        return;
    }

    edited_type = type;
    SDL_snprintf(edited_path, sizeof(edited_path), "%s", copy);
    take_focus = true;
}

void editor_asset_editor_moved(const char* old_path, const char* new_path)
{
    if (SDL_strcmp(edited_path, old_path) == 0)
    {
        SDL_snprintf(edited_path, sizeof(edited_path), "%s", new_path ? new_path : "");
        unsaved = unsaved && new_path;
    }
}

void editor_asset_editor_close(void)
{
    save();
    edited_path[0] = '\0';
}

static bool draw_material(void)
{
    bool changed = false;

    if (ImGui::CollapsingHeader("Surface", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= ImGui::ColorEdit4("Base color", material.base_color, ImGuiColorEditFlags_Float);
        changed |= editor_asset_slot("Albedo", material.albedo_texture, sizeof(material.albedo_texture), ASSET_TEXTURE);
        ImGui::SetItemTooltip("Drop a texture from the Assets panel ; the base color multiplies it");
        changed |= ImGui::SliderFloat("Metallic", &material.metallic, 0.0f, 1.0f);
        changed |= ImGui::SliderFloat("Roughness", &material.roughness, 0.0f, 1.0f);
        changed |= editor_asset_slot("Metal/Rough", material.metallic_roughness_texture, sizeof(material.metallic_roughness_texture), ASSET_TEXTURE);
        ImGui::SetItemTooltip("Green : roughness, blue : metallic ; the two values above multiply them");
    }

    if (ImGui::CollapsingHeader("Relief", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= editor_asset_slot("Normal", material.normal_texture, sizeof(material.normal_texture), ASSET_TEXTURE);
        changed |= ImGui::SliderFloat("Normal strength", &material.normal_scale, 0.0f, 2.0f);

        bool y_down = material.normal_y_down != 0;

        if (ImGui::Checkbox("Green points down", &y_down))
        {
            material.normal_y_down = y_down;
            changed = true;
        }

        ImGui::SetItemTooltip("For normal maps made for DirectX ; off for OpenGL ones");
        changed |= editor_asset_slot("Occlusion", material.occlusion_texture, sizeof(material.occlusion_texture), ASSET_TEXTURE);
        changed |= ImGui::SliderFloat("Occlusion strength", &material.occlusion_strength, 0.0f, 1.0f);
    }

    if (ImGui::CollapsingHeader("Emission", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= ImGui::ColorEdit3("Emissive", material.emissive, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        changed |= editor_asset_slot("Emissive map", material.emissive_texture, sizeof(material.emissive_texture), ASSET_TEXTURE);
        ImGui::SetItemTooltip("Multiplied by the emissive color : black shows nothing");
    }

    if (ImGui::CollapsingHeader("Mapping", ImGuiTreeNodeFlags_DefaultOpen))
    {
        changed |= ImGui::DragFloat2("UV scale", material.uv_scale, 0.05f, 0.01f, 1000.0f, "%.2f");
        changed |= ImGui::DragFloat2("UV offset", material.uv_offset, 0.01f, 0.0f, 0.0f, "%.2f");
        changed |= ImGui::SliderFloat("Alpha cutoff", &material.alpha_cutoff, 0.0f, 1.0f);
        ImGui::SetItemTooltip("What's more transparent than this is cut out ; 0 : opaque");
    }

    return changed;
}

static bool draw_physics_material(void)
{
    bool changed = false;

    changed |= ImGui::SliderFloat("Friction", &physics_material.friction, 0.0f, 2.0f);
    changed |= ImGui::SliderFloat("Restitution", &physics_material.restitution, 0.0f, 1.0f);
    ImGui::SetItemTooltip("How much it bounces : 0 not at all, 1 as high as it fell");
    changed |= ImGui::DragFloat("Density", &physics_material.density, 0.05f, 0.001f, 1000.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);

    if (editor_is_playing())
    {
        ImGui::TextDisabled("Taken into account at the next Play.");
    }

    return changed;
}

void editor_draw_asset_editor(void)
{
    if (!edited_path[0])
    {
        return;
    }

    // On the left : what's edited stays in sight in the middle of the view.
    ImGui::SetNextWindowPos(ImVec2(335, 40), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(320, 550), ImGuiCond_FirstUseEver);

    if (take_focus)
    {
        ImGui::SetNextWindowFocus();
        take_focus = false;
    }

    bool open = true;

    if (ImGui::Begin(ICON_PAINT " Asset Editor", &open))
    {
        const char* name = SDL_strrchr(edited_path, '/');
        ImGui::TextUnformatted(name ? name + 1 : edited_path);
        ImGui::SetItemTooltip("%s", edited_path);

        bool is_material = edited_type == ASSET_MATERIAL;
        bool differs = is_material ? SDL_memcmp(&material, &opened_material, sizeof(material)) != 0 :
            SDL_memcmp(&physics_material, &opened_physics_material, sizeof(physics_material)) != 0;
        bool changed = false;

        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 60.0f);
        ImGui::BeginDisabled(!differs);

        if (ImGui::Button(ICON_UNDO " Revert"))
        {
            material = opened_material;
            physics_material = opened_physics_material;
            changed = true;
        }

        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Back to how it was when it was opened here");
        ImGui::Separator();

        ImGui::PushItemWidth(170);
        changed |= is_material ? draw_material() : draw_physics_material();
        ImGui::PopItemWidth();

        if (changed)
        {
            unsaved = true;

            if (is_material)
            {
                asset_set_material(edited_path, &material);
            }
            else
            {
                asset_set_physics_material(edited_path, &physics_material);
            }
        }
    }

    ImGui::End();

    // Not at every step of a drag.
    if (unsaved && !ImGui::IsAnyItemActive())
    {
        save();
    }

    if (!open)
    {
        editor_asset_editor_close();
    }
}
