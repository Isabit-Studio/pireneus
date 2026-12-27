// An object's scripts, in the inspector : a section each, with the properties its class declares
// (script/pireneus_script.h). While the scene is played, changing one changes the running script too.

#include "editor.h"

#include "script/script_project.h"
#include "script/script_registry.h"
#include "script/script_runtime.h"

static int index_of(const SceneObject* object)
{
    return (int)(object - editor_scene.objects);
}

bool editor_script_makes_body(const SceneObject* object)
{
    int count = scene_object_script_count(object);

    for (int i = 0; i < count; i++)
    {
        const ScriptClass* type = script_find_class(object->scripts[i].name);

        if (type && (type->flags & SCRIPT_MAKES_BODY))
        {
            return true;
        }
    }

    return false;
}

bool editor_add_script(SceneObject* object, const char* name)
{
    const ScriptClass* type = script_find_class(name);

    if (scene_object_find_script(object, name))
    {
        editor_set_status("'%s' already has this script.", object->name);
        return false;
    }

    if (scene_object_script_count(object) == SCENE_MAX_SCRIPTS)
    {
        editor_set_status("'%s' already has %d scripts.", object->name, SCENE_MAX_SCRIPTS);
        return false;
    }

    editor_begin_edit();

    if (type && (type->flags & SCRIPT_MAKES_BODY))
    {
        object->body_type = SCENE_BODY_NONE; // one or the other
    }

    if (editor_is_playing())
    {
        script_runtime_add(index_of(object), name);
    }
    else
    {
        scene_object_add_script(object, name);
    }

    return true;
}

void editor_draw_add_script_items(SceneObject* object)
{
    if (!ImGui::BeginMenu("Script"))
    {
        return;
    }

    int count = script_class_count();
    bool any = false;

    for (int i = 0; i < count; i++)
    {
        const ScriptClass* type = script_class(i);

        if (!script_is_from_project(type))
        {
            continue;
        }

        if (ImGui::MenuItem(type->name, NULL, false, !scene_object_find_script(object, type->name)))
        {
            editor_add_script(object, type->name);
        }

        if (type->help)
        {
            ImGui::SetItemTooltip("%s", type->help);
        }

        any = true;
    }

    if (!any)
    {
        ImGui::TextDisabled("The project has none yet");
    }

    ImGui::Separator();

    if (ImGui::MenuItem(ICON_PLUS "  New Script..."))
    {
        scripts_open_new();
    }

    ImGui::EndMenu();
}

// "jump_speed" : "Jump speed".
static void make_label(const char* name, char* out, size_t size)
{
    SDL_snprintf(out, size, "%s", name);

    for (char* c = out; *c; c++)
    {
        *c = *c == '_' ? ' ' : *c;
    }

    out[0] = (char)SDL_toupper((unsigned char)out[0]);
}

// The clips of the object's model, or the scene's objects : whichever `count` and `get` say.
static bool draw_choices(const char* label, char* text, size_t size, int count, const char* (*get)(const SceneObject* object, int index), const SceneObject* object)
{
    bool changed = false;

    if (ImGui::BeginCombo(label, text[0] ? text : "None"))
    {
        if (ImGui::Selectable("None", !text[0]))
        {
            text[0] = '\0';
            changed = true;
        }

        for (int i = 0; i < count; i++)
        {
            const char* choice = get(object, i);
            ImGui::PushID(i);

            if (choice && ImGui::Selectable(choice, SDL_strcmp(choice, text) == 0))
            {
                SDL_snprintf(text, size, "%s", choice);
                changed = true;
            }

            ImGui::PopID();
        }

        ImGui::EndCombo();
    }

    return changed;
}

static const char* clip_name(const SceneObject* object, int index)
{
    return asset_get_model(object->model)->data.rig->clips[index].name;
}

static const char* object_name(const SceneObject* object, int index)
{
    (void)object;
    const SceneObject* other = &editor_scene.objects[index];
    return other->state == SCENE_OBJECT_DESTROYED ? NULL : other->name;
}

// `edit_started` : a gesture that goes on over several frames. Returns whether the value changed.
static bool draw_value(const ScriptProperty* property, const SceneObject* object, ScriptValue* value, const char* label, bool* edit_started)
{
    float* n = value->number;
    bool limited = property->minimum != property->maximum;
    float minimum = limited ? property->minimum : 0.0f;
    float maximum = limited ? property->maximum : 0.0f;
    float speed = limited ? SDL_max((property->maximum - property->minimum) / 500.0f, 0.001f) : 0.05f;
    bool changed = false;

    switch (property->type)
    {
    case SCRIPT_PROPERTY_FLOAT:
        changed = ImGui::DragFloat(label, n, speed, minimum, maximum, "%.3g", limited ? ImGuiSliderFlags_AlwaysClamp : 0);
        break;

    case SCRIPT_PROPERTY_INT:
    {
        int number = (int)SDL_lroundf(n[0]);
        changed = ImGui::DragInt(label, &number, SDL_max(speed, 0.05f), (int)minimum, (int)maximum, "%d", limited ? ImGuiSliderFlags_AlwaysClamp : 0);
        n[0] = (float)number;
        break;
    }

    case SCRIPT_PROPERTY_BOOL:
    {
        bool on = n[0] != 0.0f;
        changed = ImGui::Checkbox(label, &on);
        n[0] = on ? 1.0f : 0.0f;
        break;
    }

    case SCRIPT_PROPERTY_ENUM:
    {
        // Dear ImGui wants them one after the other, each with its end.
        char choices[512];
        int choice = (int)n[0];
        SDL_snprintf(choices, sizeof(choices) - 1, "%s", property->text ? property->text : "");
        choices[SDL_strlen(choices) + 1] = '\0';

        for (char* c = choices; *c; c++)
        {
            *c = *c == '|' ? '\0' : *c;
        }

        changed = ImGui::Combo(label, &choice, choices);
        n[0] = (float)choice;
        break;
    }

    case SCRIPT_PROPERTY_VEC2:
        changed = ImGui::DragFloat2(label, n, speed, 0.0f, 0.0f, "%.3g");
        break;

    case SCRIPT_PROPERTY_VEC3:
        changed = ImGui::DragFloat3(label, n, speed, 0.0f, 0.0f, "%.3g");
        break;

    case SCRIPT_PROPERTY_COLOR:
        changed = ImGui::ColorEdit4(label, n, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        break;

    case SCRIPT_PROPERTY_STRING:
        changed = ImGui::InputText(label, value->text, SDL_min(sizeof(value->text), property->size));
        break;

    case SCRIPT_PROPERTY_ASSET:
        changed = editor_asset_slot(label, value->text, SCENE_PATH_SIZE, script_asset_type(property->asset));
        break;

    case SCRIPT_PROPERTY_CLIP:
    {
        const LoadedModel* model = object->model[0] && !object->mesh ? asset_get_model(object->model) : NULL;
        changed = draw_choices(label, value->text, sizeof(value->text), model && model->data.rig ? model->data.rig->clip_count : 0, clip_name, object);
        break;
    }

    case SCRIPT_PROPERTY_OBJECT:
        changed = draw_choices(label, value->text, sizeof(value->text), editor_scene.count, object_name, object);
        break;

    default:
        break;
    }

    *edit_started |= ImGui::IsItemActivated();
    return changed;
}

static bool draw_properties(SceneObject* object, SceneScript* script, const ScriptClass* type)
{
    bool edit_started = false;

    for (const ScriptProperty* property = type->properties; property && property->type != SCRIPT_PROPERTY_END; property++)
    {
        char label[SCENE_SCRIPT_NAME_SIZE];
        ScriptValue value;
        bool has_own = script_get_value(script, property, &value) != 0;
        make_label(property->name, label, sizeof(label));
        ImGui::PushID(property->name);

        if (!has_own)
        {
            script_default_value(property, &editor_project.settings, &value);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        }

        bool changed = draw_value(property, object, &value, label, &edit_started);

        if (!has_own)
        {
            ImGui::PopStyleColor();
        }

        if (property->help)
        {
            ImGui::SetItemTooltip("%s", property->help);
        }

        if (has_own)
        {
            ImGui::SameLine();

            if (ImGui::SmallButton(ICON_UNDO))
            {
                editor_begin_edit();
                script_reset_value(script, property->name);
                script_runtime_apply(index_of(object), script, property);
            }

            ImGui::SetItemTooltip("Back to its default");
        }

        if (changed)
        {
            editor_begin_edit();
            script_set_value(script, property, &value);
            script_runtime_apply(index_of(object), script, property);
        }

        ImGui::PopID();
    }

    return edit_started;
}

bool editor_draw_script_components(SceneObject* object)
{
    bool edit_started = false;
    int count = scene_object_script_count(object);
    int removed = -1;

    for (int i = 0; i < count; i++)
    {
        SceneScript* script = &object->scripts[i];
        const ScriptClass* type = script_find_class(script->name);
        float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::PushID(script->name);

        bool open = ImGui::CollapsingHeader(script->name, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowOverlap);

        if (type && type->help)
        {
            ImGui::SetItemTooltip("%s", type->help);
        }

        ImGui::SameLine(right_edge - 22.0f);

        if (ImGui::SmallButton(ICON_TRASH))
        {
            removed = i;
        }

        if (open)
        {
            bool enabled = !script->disabled;
            ImGui::BeginDisabled(editor_is_playing());

            if (ImGui::Checkbox("Enabled", &enabled))
            {
                editor_begin_edit();
                script->disabled = !enabled;
            }

            ImGui::EndDisabled();

            if (!type)
            {
                ImGui::TextWrapped(scripts_compiling() ? "Compiling the project's scripts..." :
                    "The project has no such script : its source is missing, or doesn't compile. Its values are kept.");
            }
            else
            {
                edit_started |= draw_properties(object, script, type);

                if (type->flags & SCRIPT_MAKES_BODY)
                {
                    editor_draw_collision(object);
                }
            }
        }

        ImGui::PopID();
    }

    if (removed >= 0)
    {
        editor_begin_edit();

        if (editor_is_playing())
        {
            char name[SCENE_SCRIPT_NAME_SIZE];
            SDL_snprintf(name, sizeof(name), "%s", object->scripts[removed].name);
            script_runtime_remove(index_of(object), name);
        }
        else
        {
            scene_object_remove_script(object, removed);
        }
    }

    return edit_started;
}
