// The "Tools" panel : snapping, what's shown, and the list of controls.

#include "editor.h"

#include "platforms/platforms_input.h"

void editor_draw_tools_panel(bool* open)
{
    ImGui::SetNextWindowPos(ImVec2(12, 50), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Tools", open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }

    // The objects mode's own snapping (the meshes modes snap to the grid, see the Level panel).
    bool shift_held = ImGui::GetIO().KeyShift && editor_selection_mode == SELECT_OBJECTS;

    if (editor_toggle_button(ICON_MAGNET " Snap objects", editor_snap_enabled || shift_held, "Objects mode : snap to these increments (or hold Shift)"))
    {
        editor_snap_enabled = !editor_snap_enabled;
    }

    if (editor_snap_enabled || shift_held)
    {
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("##snap_t", &editor_snap_translation, 0.05f, 0.05f, 10.0f, "%.2f m");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("##snap_r", &editor_snap_rotation, 1.0f, 1.0f, 90.0f, "%.0f deg");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("##snap_s", &editor_snap_scale, 0.05f, 0.05f, 2.0f, "x%.2f");
    }

    ImGui::Checkbox("Grid", &editor_show_grid);
    ImGui::SameLine();
    ImGui::Checkbox("2D view", &editor_view_2d);
    ImGui::SameLine();
    ImGui::Checkbox("2D panels", editor_panel_open(editor_draw_2d_views));

    if (ImGui::CollapsingHeader("Controls"))
    {
        // Positional keys, labeled as on the current layout (Z / Q / A... on AZERTY).
        ImGui::Text(
            "Left click        select (Ctrl : add / remove)\n"
            "Left drag         box selection (on nothing)\n"
            "Right drag        fly (noclip) :\n"
            "  %s %s %s %s         forward / left / back / right\n"
            "  %s / %s           down / up\n"
            "  Shift           faster\n"
            "Alt + left drag   orbit\n"
            "Middle drag       pan\n"
            "Wheel             zoom\n"
            "F                 focus selection\n"
            "%s %s %s %s %s         vertices / edges / faces / meshes / objects\n"
            "%s / %s / %s         move / rotate / scale\n"
            "Shift + drag      objects : snap ; meshes : clone ;\n"
            "                  faces : extrude ; edges : extend\n"
            "Shift+B, Shift+X  block tool, clipping tool\n"
            "Enter / Escape    apply / cancel a tool\n"
            "%s / %s             finer / coarser grid\n"
            "Arrows, PgUp/PgDn nudge by a grid step\n"
            "M, L, G           merge, edge loop, edge ring\n"
            "H, Shift+H, U     hide, hide others, show all\n"
            "Delete, Ctrl+D    delete / duplicate\n"
            "Ctrl+Z / Ctrl+Y   undo / redo\n"
            "Ctrl+S            save\n"
            "Ctrl+P            play / stop",
            input_key_label(SCANCODE_W), input_key_label(SCANCODE_A), input_key_label(SCANCODE_S), input_key_label(SCANCODE_D),
            input_key_label(SCANCODE_Q), input_key_label(SCANCODE_E),
            input_key_label(SCANCODE_1), input_key_label(SCANCODE_2), input_key_label(SCANCODE_3), input_key_label(SCANCODE_4), input_key_label(SCANCODE_5),
            input_key_label(SCANCODE_T), input_key_label(SCANCODE_R), input_key_label(SCANCODE_E),
            input_key_label(SCANCODE_LEFTBRACKET), input_key_label(SCANCODE_RIGHTBRACKET));
    }

    ImGui::End();
}
