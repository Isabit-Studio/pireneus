// The "Sky & Sun" panel : what lights the scene from outside, and its clouds.

#include "editor.h"

void editor_draw_environment_panel(bool* open)
{
    ImGui::SetNextWindowPos(ImVec2(12, 180), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowCollapsed(true, ImGuiCond_FirstUseEver); // the Level panel is right below

    if (!ImGui::Begin(ICON_SUN " Sky & Sun", open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }

    Scene* scene = &editor_scene;
    bool edited = false;

    char label[SCENE_PATH_SIZE + 32];
    SDL_snprintf(label, sizeof(label), "%s", scene->skybox[0] ? scene->skybox : "(procedural sky)");
    ImGui::Button(label, ImVec2(240, 0));

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Drop a skybox from the asset browser here");
    }

    const char* dropped = editor_accept_asset(ASSET_SKYBOX);

    if (dropped)
    {
        editor_begin_edit();
        SDL_snprintf(scene->skybox, sizeof(scene->skybox), "%s", dropped);
    }

    if (scene->skybox[0])
    {
        ImGui::SameLine();

        if (ImGui::Button(ICON_TRASH "##no_sky"))
        {
            editor_begin_edit();
            scene->skybox[0] = '\0';
        }

        bool from_environment = scene->use_environment_sun != 0;

        if (ImGui::Checkbox("Sun from the skybox", &from_environment))
        {
            editor_begin_edit();
            scene->use_environment_sun = from_environment;
        }
    }

    ImGui::SliderAngle("Sun yaw", &scene->sun_yaw, -180.0f, 180.0f);
    edited |= ImGui::IsItemActivated();
    ImGui::SliderAngle("Sun elevation", &scene->sun_pitch, -5.0f, 89.0f);
    edited |= ImGui::IsItemActivated();
    ImGui::SliderFloat("Sun intensity", &scene->sun_intensity, 0.0f, 3.0f, "%.2f");
    edited |= ImGui::IsItemActivated();

    ImGui::SeparatorText("Clouds");
    SceneClouds* clouds = &scene->clouds;
    ImGui::SliderFloat("Coverage", &clouds->coverage, 0.0f, 1.0f, "%.2f");
    edited |= ImGui::IsItemActivated();
    ImGui::BeginDisabled(clouds->coverage <= 0.0f);
    ImGui::SliderFloat("Density", &clouds->density, 0.05f, 2.0f, "%.2f");
    edited |= ImGui::IsItemActivated();
    ImGui::DragFloat("Altitude", &clouds->altitude, 10.0f, 50.0f, 10000.0f, "%.0f m");
    edited |= ImGui::IsItemActivated();
    ImGui::DragFloat("Scale", &clouds->scale, 5.0f, 20.0f, 20000.0f, "%.0f m");
    edited |= ImGui::IsItemActivated();
    ImGui::DragFloat2("Wind", clouds->wind, 0.1f, -100.0f, 100.0f, "%.1f m/s");
    edited |= ImGui::IsItemActivated();
    ImGui::SliderFloat("Shadows", &clouds->shadows, 0.0f, 1.0f, "%.2f");
    edited |= ImGui::IsItemActivated();
    ImGui::EndDisabled();

    if (edited)
    {
        editor_begin_edit();
    }

    ImGui::End();
}
