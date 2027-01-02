// The "Hierarchy" panel : every object of the scene.

#include "editor.h"

static const char* object_icon(const SceneObject* object)
{
    if (scene_object_script_count(object) > 0)
    {
        return SDL_strcmp(object->scripts[0].name, "Character Controller") == 0 ? ICON_USER : ICON_CODE;
    }

    if (object->mesh)
    {
        return ICON_BRICK;
    }

    if (object->terrain[0])
    {
        return ICON_MOUNTAIN;
    }

    if (object->tilemap[0])
    {
        return ICON_LAYERS;
    }

    if (object->sprite[0])
    {
        return ICON_IMAGE;
    }

    if (object->model[0])
    {
        return ICON_BOX;
    }

    if (object->light_type != SCENE_LIGHT_NONE)
    {
        return object->light_type == SCENE_LIGHT_SPOT ? ICON_FLASHLIGHT : ICON_LIGHTBULB;
    }

    if (object->reflection_probe)
    {
        return ICON_GLOBE;
    }

    if (object->probe_volume)
    {
        return ICON_GRID;
    }

    return object->audio[0] ? ICON_VOLUME : object->scene[0] ? ICON_SHAPES : ICON_CIRCLE;
}

void editor_draw_hierarchy(bool* open)
{
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 312, 40), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(300, 300), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Hierarchy", open))
    {
        ImGui::End();
        return;
    }

    ImGui::BeginDisabled(editor_scene.selected < 0 || editor_is_playing());

    if (ImGui::Button(ICON_COPY " Duplicate"))
    {
        editor_duplicate_selected();
    }

    ImGui::SameLine();

    if (ImGui::Button(ICON_TRASH " Delete"))
    {
        editor_delete_selected();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    ImGui::BeginDisabled(editor_scene.selected < 0);

    if (ImGui::Button(ICON_CROSSHAIR " Focus"))
    {
        editor_focus_selected();
    }

    ImGui::EndDisabled();
    ImGui::Separator();

    ImGui::BeginChild("objects");

    for (int i = 0; i < editor_scene.count; i++)
    {
        SceneObject* object = &editor_scene.objects[i];

        if (object->state == SCENE_OBJECT_DESTROYED)
        {
            continue;
        }

        ImGui::PushID(i);

        // Visibility (the editor's only : the game shows everything).
        bool hidden = object->hidden != 0;

        if (ImGui::SmallButton(hidden ? ICON_EYE_OFF : ICON_EYE))
        {
            editor_begin_edit();
            object->hidden = !hidden;

            if (object->hidden && object->selected)
            {
                editor_select_object(i, SELECT_TOGGLE);
            }
        }

        ImGui::SameLine();

        char label[96];
        SDL_snprintf(label, sizeof(label), "%s  %s", object_icon(object), object->name);

        bool dimmed = hidden || object->state == SCENE_OBJECT_INACTIVE;

        if (dimmed)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        }

        if (ImGui::Selectable(label, object->selected != 0))
        {
            editor_select_object(i, ImGui::GetIO().KeyCtrl ? SELECT_TOGGLE : SELECT_REPLACE);
        }

        if (dimmed)
        {
            ImGui::PopStyleColor();
        }

        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        {
            editor_focus_selected();
        }

        ImGui::PopID();
    }

    ImGui::EndChild();
    ImGui::End();
}
