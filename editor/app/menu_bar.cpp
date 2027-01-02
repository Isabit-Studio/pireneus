// The main menu, and the play buttons in the middle of it.

#include "editor.h"

bool editor_toggle_button(const char* label, bool active, const char* tooltip)
{
    if (active)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    }

    bool pressed = ImGui::Button(label);

    if (active)
    {
        ImGui::PopStyleColor();
    }

    if (tooltip && ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("%s", tooltip);
    }

    return pressed;
}

// A submenu adding the built-in primitives, `suffix` choosing their shading (SCENE_BUILTIN_SMOOTH, or none).
static void draw_primitives_menu(const char* title, const char* suffix)
{
    if (!ImGui::BeginMenu(title))
    {
        return;
    }

    for (int kind = 0; kind < PRIMITIVE_COUNT; kind++)
    {
        char label[64];
        SDL_snprintf(label, sizeof(label), "%s  %s", primitive_infos[kind].icon, primitive_infos[kind].label);

        if (ImGui::MenuItem(label))
        {
            char path[64];
            SDL_snprintf(path, sizeof(path), SCENE_BUILTIN_PREFIX "%s%s", primitive_infos[kind].id, suffix);
            editor_add_model(path, primitive_infos[kind].label);
        }
    }

    ImGui::EndMenu();
}

void editor_draw_main_menu(void)
{
    bool playing = editor_is_playing();

    // A tint while playing : the unmistakable sign that changes won't be kept.
    if (playing)
    {
        ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4(0.45f, 0.20f, 0.10f, 1.0f));
    }

    if (ImGui::BeginMainMenuBar())
    {
        if (ImGui::BeginMenu("File"))
        {
            if (ImGui::MenuItem("New Scene", NULL, false, !playing))
            {
                editor_new_scene();
            }

            if (ImGui::MenuItem("Save Scene", "Ctrl+S", false, !playing))
            {
                editor_save_scene();
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Project Settings..."))
            {
                *editor_panel_open(editor_draw_project_settings) = true;
            }

#ifndef PIRENEUS_UWP
            if (ImGui::MenuItem(ICON_ROCKET "  Build Game..."))
            {
                *editor_panel_open(editor_draw_build_panel) = true;
            }
#endif

            ImGui::Separator();

            if (ImGui::MenuItem("Close Project"))
            {
                editor_request_project("");
            }

            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Edit"))
        {
            if (ImGui::MenuItem("Undo", "Ctrl+Z", false, editor_can_undo()))
            {
                editor_undo();
            }

            if (ImGui::MenuItem("Redo", "Ctrl+Y", false, editor_can_redo()))
            {
                editor_redo();
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Duplicate", "Ctrl+D", false, editor_scene.selected >= 0 && !playing))
            {
                editor_duplicate_selected();
            }

            if (ImGui::MenuItem("Delete", "Del", false, editor_scene.selected >= 0 && !playing))
            {
                editor_delete_selected();
            }

            if (ImGui::MenuItem("Select All", "Ctrl+A", false, !playing))
            {
                level_mesh_operation(MESH_OP_SELECT_ALL, 0.0f);
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Hide Selection", "H", false, !playing))
            {
                level_hide_selected(false);
            }

            if (ImGui::MenuItem("Hide Others", "Shift+H", false, !playing))
            {
                level_hide_selected(true);
            }

            if (ImGui::MenuItem("Show All", "U", false, !playing))
            {
                level_unhide_all();
            }

            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("View"))
        {
            ImGui::MenuItem("2D Views (top, front, side)", NULL, editor_panel_open(editor_draw_2d_views));
            ImGui::MenuItem("Grid", NULL, &editor_show_grid);

            if (ImGui::BeginMenu("Debug View"))
            {
                render_debug_draw_menu();
                ImGui::EndMenu();
            }

            ImGui::Separator();

            for (int mode = 0; mode < SELECTION_MODE_COUNT; mode++)
            {
                char shortcut[8];
                SDL_snprintf(shortcut, sizeof(shortcut), "%d", mode + 1);

                if (ImGui::MenuItem(level_selection_mode_name(mode), shortcut, editor_selection_mode == mode))
                {
                    level_set_selection_mode(mode);
                }
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Block Tool", "Shift+B", editor_tool == TOOL_BLOCK, !playing))
            {
                level_set_tool(editor_tool == TOOL_BLOCK ? TOOL_SELECT : TOOL_BLOCK);
            }

            if (ImGui::MenuItem("Clipping Tool", "Shift+X", editor_tool == TOOL_CLIP, !playing))
            {
                level_set_tool(editor_tool == TOOL_CLIP ? TOOL_SELECT : TOOL_CLIP);
            }

            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Assets"))
        {
            if (ImGui::BeginMenu("Create"))
            {
                editor_draw_new_asset_menu(NULL);
                ImGui::EndMenu();
            }

            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Object", !playing))
        {
            if (ImGui::MenuItem("Empty"))
            {
                editor_add_object("Empty");
            }

            if (ImGui::MenuItem(ICON_LIGHTBULB "  Point Light"))
            {
                editor_add_light(SCENE_LIGHT_POINT);
            }

            if (ImGui::MenuItem(ICON_FLASHLIGHT "  Spot Light"))
            {
                editor_add_light(SCENE_LIGHT_SPOT);
            }

            if (ImGui::MenuItem(ICON_GLOBE "  Reflection Probe"))
            {
                editor_add_reflection_probe();
            }

            if (ImGui::BeginMenu(ICON_GRID "  Adaptive Probe Volume"))
            {
                for (int type = SCENE_PROBE_VOLUME_LOCAL; type <= SCENE_PROBE_VOLUME_WORLD; type++)
                {
                    if (ImGui::MenuItem(probe_volume_names[type]))
                    {
                        editor_add_probe_volume(type);
                    }

                    ImGui::SetItemTooltip("%s", probe_volume_help[type]);
                }

                ImGui::EndMenu();
            }

            ImGui::Separator();

            if (ImGui::BeginMenu(ICON_SHAPES "  Placed Scene"))
            {
                editor_draw_place_scene_menu();
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu(ICON_BRICK "  Mesh (level geometry)"))
            {
                for (int shape = 0; shape < EDIT_SHAPE_COUNT; shape++)
                {
                    if (ImGui::MenuItem(edit_mesh_shape_name(shape)))
                    {
                        level_add_block(shape);
                    }
                }

                ImGui::EndMenu();
            }

            ImGui::Separator();

            draw_primitives_menu(ICON_SHAPES "  Flat Primitives", "");
            draw_primitives_menu(ICON_SHAPES "  Smooth Primitives", SCENE_BUILTIN_SMOOTH);

            ImGui::Separator();

            if (ImGui::MenuItem("Bake Into One Model...", NULL, false, bake_selection_possible()))
            {
                bake_selection_open();
            }

            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Tilemap", !playing))
        {
            tilemap_draw_menu();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Terrain", !playing))
        {
            terrain_draw_menu();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Impostors", !playing))
        {
            impostors_draw_menu();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Scripts"))
        {
            scripts_draw_menu();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Lighting"))
        {
            lighting_draw_menu();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Window"))
        {
            for (int i = 0; i < editor_panel_count; i++)
            {
                ImGui::MenuItem(editor_panels[i].name, NULL, &editor_panels[i].open);
            }

            ImGui::Separator();

            if (ImGui::BeginMenu("Profiler"))
            {
                profiler_draw_menu();
                ImGui::EndMenu();
            }

            render_debug_draw_window_menu();

            ImGui::EndMenu();
        }

        // Play controls, centered in the bar.
        float buttons_width = 150.0f;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - buttons_width) * 0.5f);

        if (editor_toggle_button(playing ? ICON_SQUARE "##play" : ICON_PLAY "##play", playing, playing ? "Stop (Ctrl+P)" : "Play (Ctrl+P)"))
        {
            if (playing)
            {
                editor_stop();
            }
            else
            {
                editor_play();
            }
        }

        ImGui::BeginDisabled(!playing);

        if (editor_toggle_button(ICON_PAUSE "##pause", editor_is_paused(), "Pause"))
        {
            editor_toggle_pause();
        }

        ImGui::BeginDisabled(!editor_is_paused());

        if (editor_toggle_button(ICON_STEP_FORWARD "##step", false, "One step"))
        {
            editor_step_once();
        }

        ImGui::EndDisabled();
        ImGui::EndDisabled();

        // Status, on the right.
        char right[320];
        SDL_snprintf(right, sizeof(right), "%s%s   %s", editor_status(), editor_dirty ? " (modified)" : "", editor_project.name);
        float width = ImGui::CalcTextSize(right).x;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - width - 12.0f);
        ImGui::TextDisabled("%s", right);

        ImGui::EndMainMenuBar();
    }

    if (playing)
    {
        ImGui::PopStyleColor();
    }
}
