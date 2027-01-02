// The "HLOD" panel : the proxies that stand for the scene's static objects from afar (scene/scene_hlod.h). They're built
// in the background, and again every time the scene is saved : only what changed since.

#include "editor.h"

#include "hlod/hlod_file.h"
#include "hlod/hlod_scene.h"
#include "physics/physics.h"
#include "scene/scene_hlod.h"
#include "scene/scene_render.h"

typedef struct
{
    HlodScene* hlod;
    SDL_Thread* thread;
    HlodProgress progress;
    SDL_AtomicInt is_done;
    HlodBuildResult result;
    char scene[ASSET_PATH_SIZE];
} Job;

static Job* job;                // NULL : nothing is being built
static bool automatic = true;   // when the scene is saved
static bool outdated;           // it was saved again since the job began : another one follows
static bool in_use;             // the scene's were looked for
static bool previewed;          // while editing ; they always are in play mode
static SceneHlodMode mode;
static int shown_level;
static bool colored;

// What's in the scene's file, for the panel.
static int level_proxies[HLOD_MAX_LEVELS];
static int level_triangles[HLOD_MAX_LEVELS];
static int proxy_count;
static double file_megabytes;

// --- The ones in use ------------------------------------------------------------------------------

static HlodMesh* read_proxy(void* context, int node)
{
    return hlod_file_read((HlodFile*)context, node);
}

static void close_file(void* context)
{
    hlod_file_close((HlodFile*)context);
}

void hlod_scene_loaded(void)
{
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    hlod_scene_path(editor_scene_path, path, sizeof(path));

    SDL_zero(level_proxies);
    SDL_zero(level_triangles);
    proxy_count = 0;
    file_megabytes = 0.0;
    in_use = editor_scene.hlod.enabled != 0;
    HlodFile* file = in_use ? hlod_file_open(path) : NULL;

    if (file)
    {
        const HlodHeader* header = hlod_file_header(file);
        SceneHlodSource source = { header, file, read_proxy, close_file };

        for (int n = 0; n < header->node_count; n++)
        {
            const HlodNode* node = &hlod_nodes(header)[n];

            if (node->kind == HLOD_NODE_PROXY)
            {
                level_proxies[node->level]++;
                level_triangles[node->level] += node->triangle_count;
                file_megabytes += (double)node->packed_size / (1024.0 * 1024.0);
                proxy_count++;
            }
        }

        scene_hlod_set(&source);
    }
    else
    {
        scene_hlod_set(NULL);
    }

    scene_render_clear(); // what's drawn is given to them again
}

// --- Building them --------------------------------------------------------------------------------

static void object_extent(void* context, const SceneObject* object, float out_half[3], float out_center[3])
{
    (void)context;
    physics_object_extent(object, out_half, out_center);
}

static int SDLCALL run_job(void* context)
{
    Job* running = (Job*)context;
    running->result = hlod_scene_build(running->hlod, &running->progress);
    SDL_SetAtomicInt(&running->is_done, 1);
    return 0;
}

static void start_job(void)
{
    if (job || editor_is_playing() || build_game_running())
    {
        return;
    }

    outdated = false;
    WorldBuildOptions options = { object_extent, NULL, NULL };
    WorldBuild* world = world_build_create(&editor_scene, editor_scene_path, &options);
    world_build_partition(world);

    job = (Job*)SDL_calloc(1, sizeof(Job));
    job->hlod = hlod_scene_create(world, &editor_scene, editor_scene_path);
    SDL_snprintf(job->scene, sizeof(job->scene), "%s", editor_scene_path);
    job->thread = SDL_CreateThread(run_job, "hlods", job);
    world_build_free(world);
}

static HlodBuildResult end_job(void)
{
    SDL_WaitThread(job->thread, NULL);
    HlodBuildResult result = job->result;
    hlod_scene_free(job->hlod);
    SDL_free(job);
    job = NULL;
    return result;
}

static void finish_job(void)
{
    char scene[ASSET_PATH_SIZE];
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    bool cancelled = SDL_GetAtomicInt(&job->progress.cancelled) != 0;
    int built = SDL_GetAtomicInt(&job->progress.total);
    SDL_snprintf(scene, sizeof(scene), "%s", job->scene);
    hlod_scene_path(scene, path, sizeof(path));
    HlodBuildResult result = end_job();
    bool is_shown = SDL_strcmp(scene, editor_scene_path) == 0;

    if (result == HLOD_BUILD_DONE)
    {
        if (is_shown)
        {
            scene_hlod_detach(); // it has the file open
        }

        if (!hlod_build_commit(path))
        {
            result = HLOD_BUILD_FAILED;
        }

        if (is_shown)
        {
            hlod_scene_loaded();
        }
    }

    if (result == HLOD_BUILD_FAILED)
    {
        editor_set_status(cancelled ? "The HLODs weren't built." : "Could not build the HLODs of '%s'.", scene);
    }
    else if (result == HLOD_BUILD_DONE)
    {
        editor_set_status("Built the HLODs of '%s' : %d proxies, %d cells baked.", scene, proxy_count, built);
    }
    else if (result == HLOD_BUILD_UNCHANGED)
    {
        editor_set_status("The HLODs of '%s' are up to date.", scene);
    }

    if (outdated && !cancelled)
    {
        start_job();
    }

    outdated = false;
}

void hlod_scene_changed(void)
{
    if (automatic && editor_scene.hlod.enabled)
    {
        outdated = job != NULL;
        start_job();
    }
}

void hlod_release(void)
{
    if (job)
    {
        SDL_SetAtomicInt(&job->progress.cancelled, 1);
        end_job();
    }

    scene_hlod_detach();
}

void hlod_shutdown(void)
{
    hlod_release();
    scene_hlod_set(NULL);
    in_use = false;
}

void hlod_update(void)
{
    if (job && SDL_GetAtomicInt(&job->is_done))
    {
        finish_job();
    }

    if (in_use != (editor_scene.hlod.enabled != 0)) // undone, maybe
    {
        hlod_scene_loaded();
    }

    scene_hlod_set_mode(editor_is_playing() || previewed ? mode : SCENE_HLOD_OFF, shown_level, colored);
}

// --- The panel ------------------------------------------------------------------------------------

static bool draw_settings(HlodSettings* settings)
{
    static const int sizes[] = { 256, 512, 1024, 2048, 4096 };
    const ScenePartition* partition = &editor_scene.partition;
    bool partitioned = partition->grid != SCENE_GRID_NONE;
    bool edited = false;

    ImGui::BeginDisabled(partitioned);
    float cell_size = partitioned ? partition->cell_size : settings->cell_size;

    if (ImGui::DragFloat("Cells", &cell_size, 0.5f, 4.0f, 1024.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp))
    {
        settings->cell_size = cell_size;
    }

    edited |= ImGui::IsItemActivated();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip(partitioned ? "Those of the world" : "The finest ones. Each level after that has cells twice as wide");

    ImGui::DragFloat("Distance", &settings->distance, 1.0f, 8.0f, 10000.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
    edited |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("About how far the finest proxies replace the objects ; twice as far for each level after that.\n"
        "Closer, they need more triangles and sharper textures to look the same");

    ImGui::SliderFloat("Error", &settings->pixel_error, 0.25f, 8.0f, "%.2f pixels", ImGuiSliderFlags_Logarithmic);
    edited |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("How much a proxy may differ from what it replaces, on a 1080p screen");

    char label[32];
    SDL_snprintf(label, sizeof(label), "%d", settings->max_texture_size);

    if (ImGui::BeginCombo("Textures", label))
    {
        for (int i = 0; i < (int)SDL_arraysize(sizes); i++)
        {
            SDL_snprintf(label, sizeof(label), "%d", sizes[i]);

            if (ImGui::Selectable(label, sizes[i] == settings->max_texture_size))
            {
                editor_begin_edit();
                settings->max_texture_size = sizes[i];
            }
        }

        ImGui::EndCombo();
    }

    ImGui::SetItemTooltip("A proxy's, at most");
    bool foliage = settings->foliage != 0;

    if (ImGui::Checkbox("Thin foliage out", &foliage))
    {
        editor_begin_edit();
        settings->foliage = foliage;
    }

    ImGui::SetItemTooltip("Fewer leaves, as large as it takes for a tree to cover as much");
    return edited;
}

static void draw_build(void)
{
    if (job)
    {
        int done = SDL_GetAtomicInt(&job->progress.done);
        int total = SDL_GetAtomicInt(&job->progress.total);
        char label[48];
        SDL_snprintf(label, sizeof(label), total > 0 ? "%d / %d" : "Reading the scene...", done, total);
        ImGui::ProgressBar(total > 0 ? (float)done / (float)total : 0.0f, ImVec2(-80.0f, 0.0f), label);
        ImGui::SameLine();

        if (ImGui::Button("Cancel", ImVec2(-1.0f, 0.0f)))
        {
            SDL_SetAtomicInt(&job->progress.cancelled, 1);
        }
    }
    else
    {
        ImGui::BeginDisabled(editor_is_playing() || build_game_running());

        if (ImGui::Button(ICON_LAYERS "  Build", ImVec2(-1.0f, 0.0f)))
        {
            start_job();
        }

        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Only what changed since the last time");
    }

    ImGui::Checkbox("When the scene is saved", &automatic);
    ImGui::SetItemTooltip("Or its lighting baked. A game's build always brings them up to date");

    int static_count = 0;
    int object_count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (!object->is_2d && (object->mesh || object->model[0] || object->terrain[0]))
        {
            object_count++;
            static_count += scene_object_is_static_for(object, SCENE_STATIC_FOR_HLOD);
        }
    }

    ImGui::TextDisabled("%d static objects, out of %d", static_count, object_count);
    ImGui::SetItemTooltip("Which ones are : \"Static\", in the inspector");

    if (proxy_count == 0)
    {
        ImGui::TextDisabled("Not built");
        return;
    }

    ImGui::TextDisabled("%d proxies, %.1f MB", proxy_count, file_megabytes);

    for (int l = 0; l < HLOD_MAX_LEVELS; l++)
    {
        if (level_proxies[l] > 0)
        {
            ImGui::TextDisabled("    Level %d : %d, %d triangles", l, level_proxies[l], level_triangles[l]);
        }
    }
}

static void draw_view(void)
{
    ImGui::Checkbox("While editing too", &previewed);
    ImGui::SetItemTooltip("In play mode, they're always shown");

    char label[32];
    SDL_snprintf(label, sizeof(label), "Level %d", shown_level);

    if (ImGui::BeginCombo("Shown", mode == SCENE_HLOD_AUTOMATIC ? "From afar" : mode == SCENE_HLOD_OFF ? "Objects only" : label))
    {
        if (ImGui::Selectable("From afar", mode == SCENE_HLOD_AUTOMATIC))
        {
            mode = SCENE_HLOD_AUTOMATIC;
        }

        if (ImGui::Selectable("Objects only", mode == SCENE_HLOD_OFF))
        {
            mode = SCENE_HLOD_OFF;
        }

        for (int l = 0; l < HLOD_MAX_LEVELS; l++)
        {
            SDL_snprintf(label, sizeof(label), "Level %d", l);

            if (level_proxies[l] > 0 && ImGui::Selectable(label, mode == SCENE_HLOD_LEVEL && shown_level == l))
            {
                mode = SCENE_HLOD_LEVEL;
                shown_level = l;
                previewed = true;
            }
        }

        ImGui::EndCombo();
    }

    ImGui::Checkbox("A color per level", &colored);

    if (scene_hlod_active() && (previewed || editor_is_playing()))
    {
        SceneHlodStats stats;
        scene_hlod_get_stats(&stats);
        ImGui::TextDisabled("%d proxies drawn, for %d parts of objects", stats.proxies, stats.replaced);
        ImGui::TextDisabled("%d triangles, %.1f MB, %d on their way", stats.triangles, (double)stats.memory / (1024.0 * 1024.0), stats.loading);
    }
}

void editor_draw_hlod_panel(bool* open)
{
    ImGui::SetNextWindowSize(ImVec2(340, 0), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin(ICON_LAYERS " HLOD", open))
    {
        ImGui::End();
        return;
    }

    HlodSettings* settings = &editor_scene.hlod;
    bool enabled = settings->enabled != 0;
    bool playing = editor_is_playing();
    ImGui::BeginDisabled(playing);

    if (ImGui::Checkbox("Replace static objects from afar", &enabled))
    {
        editor_begin_edit();
        settings->enabled = enabled;

        if (enabled)
        {
            hlod_scene_loaded();
            start_job();
        }
    }

    ImGui::SetItemTooltip("By proxies : meshes that each stand for all there is in a cell of the scene, in a single draw");
    ImGui::BeginDisabled(!enabled);

    if (draw_settings(settings))
    {
        editor_begin_edit();
    }

    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if (enabled || job)
    {
        ImGui::SeparatorText("Proxies");
        draw_build();
        ImGui::SeparatorText("View");
        draw_view();
    }

    ImGui::End();
}
