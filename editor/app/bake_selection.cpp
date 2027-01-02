// "Bake Into One Model" : the selected objects become a single model, with a single material (proxy/proxy_object.h), a new
// asset of the project, put where they are.

#include "editor.h"

#include "proxy/proxy_object.h"

typedef struct
{
    ProxyScene* proxies;
    ProxySettings settings;
    SDL_AtomicInt cancelled;
    SDL_AtomicInt is_done;
    SDL_Thread* thread;
    char name[64];
    char path[ASSET_PATH_SIZE];
    double position[3];
    int baked;
} Job;

static Job* job;                // NULL : nothing is being baked
static bool requested;
static char new_name[64];
static float max_error = 0.01f;
static int texture_size = 2048;
static bool remove_hidden = true;
static bool deactivate = true;

static bool can_be_baked(const SceneObject* object)
{
    return object->selected && !object->is_2d && object->state == SCENE_OBJECT_ACTIVE && (object->mesh || object->model[0] || object->terrain[0]);
}

static int selected_count(void)
{
    int count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        count += can_be_baked(&editor_scene.objects[i]);
    }

    return count;
}

// --- The work -------------------------------------------------------------------------------------

static int SDLCALL run_job(void* context)
{
    Job* running = (Job*)context;
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(running->path, path, sizeof(path));
    running->baked = proxy_object_bake(running->proxies, &running->settings, running->name, path, running->position);
    SDL_SetAtomicInt(&running->is_done, 1);
    return 0;
}

static void start_job(void)
{
    Job* created = (Job*)SDL_calloc(1, sizeof(Job));
    SDL_strlcpy(created->name, new_name, sizeof(created->name));

    if (!asset_new_path("Assets/Baked", new_name, ".glb", created->path, sizeof(created->path)))
    {
        editor_set_status("This name can't be used.");
        SDL_free(created);
        return;
    }

    proxy_object_settings(&created->settings, max_error, texture_size);
    created->settings.remove_hidden = remove_hidden;
    created->settings.cancelled = &created->cancelled;
    created->proxies = proxy_scene_create(NULL);

    for (int i = 0; i < editor_scene.count; i++)
    {
        if (can_be_baked(&editor_scene.objects[i]))
        {
            proxy_scene_add(created->proxies, &editor_scene.objects[i], i);
        }
    }

    job = created;
    job->thread = SDL_CreateThread(run_job, "bake", job);
}

// In place of the objects, which are still selected : nothing else could be edited meanwhile.
static void place_model(void)
{
    int* baked = (int*)SDL_malloc(sizeof(int) * SCENE_MAX_OBJECTS);
    int count = 0;
    bool is_solid = false;

    for (int i = 0; i < editor_scene.count; i++)
    {
        if (can_be_baked(&editor_scene.objects[i]))
        {
            baked[count++] = i;
            is_solid = is_solid || editor_scene.objects[i].body_type == SCENE_BODY_STATIC;
        }
    }

    SceneObject* object = editor_add_model(job->path, job->name); // records the undo step

    if (object)
    {
        SDL_memcpy(object->position, job->position, sizeof(object->position));

        if (deactivate)
        {
            object->body_type = is_solid ? SCENE_BODY_STATIC : SCENE_BODY_NONE;
            object->collider = SCENE_COLLIDER_MESH;

            for (int i = 0; i < count; i++)
            {
                editor_scene.objects[baked[i]].state = SCENE_OBJECT_INACTIVE;
                editor_scene.objects[baked[i]].hidden = 1; // the editor shows what's inactive, too
            }
        }

        editor_set_status("Baked %d objects into '%s'.", count, job->path);
    }

    SDL_free(baked);
}

static void end_job(void)
{
    SDL_WaitThread(job->thread, NULL);
    proxy_scene_free(job->proxies);
    SDL_free(job);
    job = NULL;
}

void bake_selection_shutdown(void)
{
    if (job)
    {
        SDL_SetAtomicInt(&job->cancelled, 1);
        end_job();
    }
}

// --- The window -----------------------------------------------------------------------------------

void bake_selection_open(void)
{
    const SceneObject* primary = editor_scene.selected >= 0 ? &editor_scene.objects[editor_scene.selected] : NULL;
    SDL_snprintf(new_name, sizeof(new_name), "%.55s baked", primary ? primary->name : "Objects");
    requested = true;
}

bool bake_selection_possible(void)
{
    return selected_count() > 0 && !editor_is_playing();
}

static void draw_settings(void)
{
    static const int sizes[] = { 256, 512, 1024, 2048, 4096 };
    int count = selected_count();
    ImGui::Text(count == 1 ? "%d object" : "%d objects", count);
    ImGui::PushItemWidth(220.0f);
    ImGui::InputText("Name", new_name, sizeof(new_name));
    ImGui::DragFloat("Error", &max_error, 0.001f, 0.0f, 10.0f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("How far its surface may be from theirs : the more, the fewer triangles.\n0 : the same triangles, only their materials are merged");

    char label[16];
    SDL_snprintf(label, sizeof(label), "%d", texture_size);

    if (ImGui::BeginCombo("Textures", label))
    {
        for (int i = 0; i < (int)SDL_arraysize(sizes); i++)
        {
            SDL_snprintf(label, sizeof(label), "%d", sizes[i]);

            if (ImGui::Selectable(label, sizes[i] == texture_size))
            {
                texture_size = sizes[i];
            }
        }

        ImGui::EndCombo();
    }

    ImGui::PopItemWidth();
    ImGui::BeginDisabled(max_error <= 0.0f);
    ImGui::Checkbox("Without what's shut in", &remove_hidden);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("The triangles that can't be seen from outside. To keep for a building that players go into");
    ImGui::Checkbox("Deactivate the objects", &deactivate);
    ImGui::SetItemTooltip("The model takes their place. They stay in the scene, hidden, to be baked again");
    ImGui::Separator();
    ImGui::BeginDisabled(!new_name[0] || count == 0);

    if (ImGui::Button("Bake", ImVec2(120.0f, 0.0f)))
    {
        start_job();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        ImGui::CloseCurrentPopup();
    }
}

static void draw_progress(void)
{
    bool is_cancelled = SDL_GetAtomicInt(&job->cancelled) != 0;
    ImGui::ProgressBar(-1.0f * (float)ImGui::GetTime(), ImVec2(260.0f, 0.0f), is_cancelled ? "Stopping..." : "Baking...");

    if (ImGui::Button("Cancel", ImVec2(260.0f, 0.0f)))
    {
        SDL_SetAtomicInt(&job->cancelled, 1);
    }

    if (!SDL_GetAtomicInt(&job->is_done))
    {
        return;
    }

    if (job->baked)
    {
        asset_database_refresh();
        place_model();
    }
    else
    {
        editor_set_status(is_cancelled ? "Nothing was baked." : "These objects couldn't be baked : nothing of them is left to be seen.");
    }

    end_job();
    ImGui::CloseCurrentPopup();
}

void bake_selection_draw(void)
{
    if (requested)
    {
        ImGui::OpenPopup("Bake Into One Model");
        requested = false;
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (!ImGui::BeginPopupModal("Bake Into One Model", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        return;
    }

    if (job)
    {
        draw_progress();
    }
    else
    {
        draw_settings();
    }

    ImGui::EndPopup();
}
