// Making terrains and sculpting them in the scene, where they are : the "Terrain" menu, its panel (brushes, layers,
// generation), and the brush in the view. What's edited is the terrain of the selected object ; the scene shows it as it
// changes. Plains, planets and floating islands are the same volume (src/terrain/terrain.h) : the same brushes work on all.
//
// Controls, over the view, while a terrain is being edited :
//   Left click / drag         the brush
//   Shift + left              its opposite : lower instead of raise, dig instead of add ; paints the ground's layer
//   Ctrl + left               smooth, whatever the brush
//   Ctrl + wheel              the brush's size
//   Shift + wheel             its strength
//   1 to 9                    the brushes, in the panel's order : the last two sow vegetation, and erase it
//   Right drag, Alt + left, middle drag, wheel : the camera's, as usual
//   Ctrl+Z / Ctrl+Y           undo / redo (one step per stroke)
//   Ctrl+S                    save the scene, and the terrains with it
//   Escape                    done

#include "editor.h"

#include "assets/builtin_materials.h"
#include "platforms/platforms_input.h"
#include "scene/scene_impostor.h"
#include "scene/scene_terrain.h"
#include "scene/scene_vegetation.h"
#include "terrain/terrain_file.h"
#include "terrain/terrain_generate.h"
#include "terrain/terrain_plants.h"

#define MAX_UNDO_STEPS 128
#define MAX_UNDO_BYTES ((size_t)512 << 20) // all steps together
#define MAX_MODIFIED 32
#define MAX_STROKE_STEP 0.05f              // seconds : a slow frame doesn't dig a pit

typedef enum
{
    STEP_STROKE,     // some chunks
    STEP_SETTINGS,   // the layers, the detail... and some chunks too, if the vegetation went with them
    STEP_WHOLE       // generated again
} StepKind;

// What a change replaced. Undoing swaps it with what's there : the step then holds what redoes it.
typedef struct
{
    char path[ASSET_PATH_SIZE];
    StepKind kind;
    TerrainPatch patch;
    Terrain settings;  // without its chunks
    Terrain* whole;
} Step;

typedef struct
{
    Step steps[MAX_UNDO_STEPS];
    int count;
} StepStack;

typedef struct
{
    const char* name;
    const char* help;
    const char* strength_label;
    float max_strength;
    float strength;
} BrushInfo;

// After the ground's own.
enum
{
    BRUSH_SOW = TERRAIN_BRUSH_COUNT,
    BRUSH_ERASE,
    BRUSH_COUNT
};

// By TerrainBrushMode, then the two above.
static BrushInfo brushes[BRUSH_COUNT] = {
    { "Raise", "Pushes the ground out (Shift : in)", "%.1f m/s", 40.0f, 6.0f },
    { "Add", "Adds ground where it points : overhangs, arches (Shift : digs)", "%.1f m/s", 40.0f, 8.0f },
    { "Dig", "Digs where it points : caves, tunnels (Shift : adds)", "%.1f m/s", 40.0f, 8.0f },
    { "Smooth", "Evens out the bumps (Ctrl, with any brush)", "%.2f", 1.0f, 0.5f },
    { "Flatten", "Brings the ground to the height where the stroke starts", "%.2f", 1.0f, 0.5f },
    { "Noise", "Makes it rough (Shift : the other way around)", "%.1f m/s", 20.0f, 3.0f },
    { "Paint", "Paints a layer (Shift : back to the first one)", "%.2f", 1.0f, 0.6f },
    { "Sow", "Sows the chosen vegetation, where it grows (Shift : erases it)", "%.2f", 1.0f, 0.3f },
    { "Erase", "Erases the chosen vegetation (Shift : sows it)", "%.2f", 1.0f, 0.6f }
};

static const char* const layer_names[TERRAIN_LAYERS] = { "Ground", "Cliff", "Low", "High" };
static const char* const layer_help[TERRAIN_LAYERS] = {
    "The first one : what's everywhere else", "Also covers the slopes by itself : see Cliffs", "Generated on the shores and in the valleys",
    "Generated on the summits"
};
static const char* const kind_names[TERRAIN_KIND_COUNT] = { "Flat terrain", "Planet", "Floating island" };

static bool editing;
static char edited_path[ASSET_PATH_SIZE]; // the terrain being edited
static StepStack undo_stack;
static StepStack redo_stack;
static char modified[MAX_MODIFIED][ASSET_PATH_SIZE]; // not saved yet
static int modified_count;

static int brush_mode = TERRAIN_BRUSH_RAISE;
static float brush_radius = 8.0f;
static float brush_falloff = 0.8f;
static int brush_layer = TERRAIN_LAYER_GROUND;
static bool flatten_slope;                // along the slope where the stroke started, rather than level
static bool keys_down[BRUSH_COUNT];

static uint32_t brush_plants = ~0u;       // the types that the brush sows and erases, a bit each
static int plant_type;                    // whose settings the panel shows
static int plant_counts[TERRAIN_MAX_PLANT_TYPES];
static uint32_t plant_counts_of[2];       // Terrain::id and plants_revision, when they were counted

static bool stroke;
static TerrainPatch stroke_patch;
static Vec3 stroke_start;                 // local
static Vec3 stroke_normal;
static bool changing_settings;            // a slider is being dragged : its step is already there
static TerrainGeneration regeneration;    // what the panel would generate the terrain again from
static uint32_t regeneration_of;          // Terrain::id it was copied from

// The window making a new one.
static bool new_requested;
static int new_kind;
static char new_name[64];
static float new_voxel_size;
static TerrainGeneration new_generation;

static SceneObject* selected_terrain(void)
{
    SceneObject* object = editor_scene.selected >= 0 && editor_scene.selected < editor_scene.count ? &editor_scene.objects[editor_scene.selected] : NULL;
    return object && object->terrain[0] ? object : NULL;
}

bool terrain_editing(void)
{
    return editing;
}

// --- Undo / redo ------------------------------------------------------------------------------

static size_t terrain_memory(const Terrain* terrain)
{
    size_t size = 0;

    for (int i = 0; terrain && i < terrain_chunk_count(terrain); i++)
    {
        size += terrain->data[i].distances ? TERRAIN_CHUNK_SAMPLES * sizeof(int16_t) : 0;
        size += terrain->data[i].weights ? TERRAIN_CHUNK_SAMPLES * TERRAIN_LAYERS : 0;
        size += sizeof(TerrainPlant) * (size_t)terrain->data[i].plant_capacity;
    }

    return size;
}

static size_t step_size(const Step* step)
{
    return terrain_patch_size(&step->patch) + terrain_memory(step->whole);
}

static void stack_drop(StepStack* stack, int index)
{
    terrain_free_patch(&stack->steps[index].patch);
    terrain_destroy(stack->steps[index].whole);
    stack->count--;
    SDL_memmove(&stack->steps[index], &stack->steps[index + 1], sizeof(Step) * (size_t)(stack->count - index));
}

static void stack_clear(StepStack* stack)
{
    while (stack->count > 0)
    {
        stack_drop(stack, stack->count - 1);
    }
}

// Takes what's in the step. The oldest ones make room for it.
static void stack_push(StepStack* stack, const Step* step)
{
    size_t size = step_size(step);

    for (int i = stack->count - 1; i >= 0; i--)
    {
        size += step_size(&stack->steps[i]);

        if (size > MAX_UNDO_BYTES || stack->count - i >= MAX_UNDO_STEPS)
        {
            while (i-- >= 0)
            {
                stack_drop(stack, 0);
            }

            break;
        }
    }

    stack->steps[stack->count++] = *step;
}

static void mark_modified(const char* path)
{
    editor_dirty = 1;

    for (int i = 0; i < modified_count; i++)
    {
        if (SDL_strcmp(modified[i], path) == 0)
        {
            return;
        }
    }

    if (modified_count < MAX_MODIFIED)
    {
        SDL_snprintf(modified[modified_count++], ASSET_PATH_SIZE, "%s", path);
    }
}

// The terrain being edited has just been changed.
static void record(Step* step)
{
    SDL_snprintf(step->path, sizeof(step->path), "%s", edited_path);
    stack_push(&undo_stack, step);
    stack_clear(&redo_stack);
    mark_modified(edited_path);
}

// Everything but its chunks, and what tells them apart.
static void copy_settings(Terrain* to, const Terrain* from)
{
    Terrain kept = *to;
    *to = *from;
    to->kind = kept.kind;
    to->voxel_size = kept.voxel_size;
    SDL_memcpy(to->chunks, kept.chunks, sizeof(to->chunks));
    SDL_memcpy(to->origin, kept.origin, sizeof(to->origin));
    to->data = kept.data;
    to->revision = kept.revision;
    to->plants_revision = kept.plants_revision;
    to->id = kept.id;
}

static bool cliffs_differ(const Terrain* a, const Terrain* b)
{
    return a->auto_cliffs != b->auto_cliffs || a->cliff_angle != b->cliff_angle || a->cliff_blend != b->cliff_blend;
}

static void end_stroke(void)
{
    stroke = false;

    if (stroke_patch.count > 0)
    {
        Step step;
        SDL_zero(step);
        step.kind = STEP_STROKE;
        step.patch = stroke_patch;
        SDL_zero(stroke_patch);
        record(&step);
    }
}

bool terrain_undo(bool redo)
{
    StepStack* from = redo ? &redo_stack : &undo_stack;
    StepStack* to = redo ? &undo_stack : &redo_stack;

    if (!editing)
    {
        return false;
    }

    if (from->count == 0 || stroke)
    {
        return true; // while a terrain is edited, the scene's own steps are out of reach
    }

    Step step = from->steps[--from->count];
    Terrain* terrain = asset_get_terrain(step.path);

    if (!terrain)
    {
        terrain_free_patch(&step.patch);
        terrain_destroy(step.whole);
        return true;
    }

    switch (step.kind)
    {
    case STEP_STROKE:
        terrain_swap_patch(terrain, &step.patch);
        break;

    case STEP_SETTINGS:
    {
        Terrain before = *terrain;
        copy_settings(terrain, &step.settings);

        if (cliffs_differ(terrain, &before))
        {
            terrain_touch(terrain); // they're in the meshes
        }

        terrain_swap_patch(terrain, &step.patch);
        step.settings = before;
        step.settings.data = NULL;
        break;
    }

    case STEP_WHOLE:
        step.whole = asset_swap_terrain(step.path, step.whole);
        break;
    }

    stack_push(to, &step);
    mark_modified(step.path);
    return true;
}

// --- Files ------------------------------------------------------------------------------------

bool terrain_modified(void)
{
    return modified_count > 0;
}

bool terrain_save_all(void)
{
    while (modified_count > 0)
    {
        const char* path = modified[modified_count - 1];
        const Terrain* terrain = asset_get_terrain(path);
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));

        if (terrain && !terrain_save(terrain, absolute))
        {
            editor_set_status("Could not save '%s'.", path);
            return false;
        }

        modified_count--;
    }

    return true;
}

void terrain_editor_reset(void)
{
    terrain_set_editing(false);
    stack_clear(&undo_stack);
    stack_clear(&redo_stack);

    while (modified_count > 0)
    {
        asset_forget(modified[--modified_count]); // read again from its file
    }
}

// A new asset's file, of this terrain.
static bool save_new(const Terrain* terrain, const char* name, char out_path[ASSET_PATH_SIZE])
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];

    if (!asset_new_path(asset_default_folder(ASSET_TERRAIN), name, TERRAIN_EXTENSION, out_path, ASSET_PATH_SIZE))
    {
        editor_set_status("Could not make a file for '%s'.", name);
        return false;
    }

    asset_absolute_path(out_path, absolute, sizeof(absolute));

    if (!terrain_save(terrain, absolute))
    {
        editor_set_status("Could not save '%s'.", out_path);
        return false;
    }

    asset_database_refresh();
    return true;
}

// --- Making one -------------------------------------------------------------------------------

static void set_new_kind(int kind)
{
    static const char* const names[TERRAIN_KIND_COUNT] = { "Terrain", "Planet", "Island" };
    new_kind = kind;
    new_voxel_size = terrain_default_voxel_size(kind);
    terrain_default_generation(kind, &new_generation);
    SDL_snprintf(new_name, sizeof(new_name), "%s", names[kind]);
}

void terrain_request_new(int kind)
{
    set_new_kind(kind);
    new_requested = true;
}

static void create_terrain(void)
{
    char path[ASSET_PATH_SIZE];
    Terrain* terrain = terrain_generate(new_kind, new_voxel_size, &new_generation);

    if (!terrain)
    {
        editor_set_status("Could not generate the terrain : it's too large.");
        return;
    }

    if (!save_new(terrain, new_name, path))
    {
        terrain_destroy(terrain);
        return;
    }

    terrain_destroy(asset_swap_terrain(path, terrain));

    if (editor_add_terrain(path))
    {
        brush_radius = SDL_max(brush_radius, new_voxel_size * 2.0f);
        editor_focus_selected();
        terrain_set_editing(true);
        editor_set_status("Created '%s'.", path);
    }
}

// The fields that a kind of terrain is generated from. Returns whether one changed.
static bool draw_generation(int kind, TerrainGeneration* g)
{
    bool changed = false;
    int seed = (int)g->seed;

    if (ImGui::InputInt("Seed", &seed))
    {
        g->seed = (uint32_t)seed;
        changed = true;
    }

    ImGui::SetItemTooltip("Another one : another terrain of the same style");
    changed |= ImGui::DragFloat(kind == TERRAIN_FLAT ? "Size" : "Radius", &g->size, 1.0f, 4.0f, 16384.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);
    changed |= ImGui::DragFloat("Relief", &g->height, 0.1f, 0.0f, 2000.0f, "%.1f m");
    ImGui::SetItemTooltip("How high its hills are ; 0 : perfectly %s", kind == TERRAIN_PLANET ? "round" : "flat");

    if (kind != TERRAIN_PLANET)
    {
        changed |= ImGui::DragFloat(kind == TERRAIN_ISLAND ? "Thickness" : "Depth", &g->depth, 0.5f, 1.0f, 2000.0f, "%.0f m");
        ImGui::SetItemTooltip(kind == TERRAIN_ISLAND ? "How far down its rock hangs" : "How far down it can be dug");
    }

    changed |= ImGui::DragFloat("Hills", &g->feature_size, 0.5f, 1.0f, 4000.0f, "%.0f m");
    ImGui::SetItemTooltip("The size of the largest ones");
    changed |= ImGui::SliderInt("Detail", &g->octaves, 1, 9);
    changed |= ImGui::SliderFloat("Roughness", &g->roughness, 0.0f, 0.8f, "%.2f");
    changed |= ImGui::SliderFloat("Mountains", &g->ridges, 0.0f, 1.0f, "%.2f");
    ImGui::SetItemTooltip("From rounded hills to sharp crests");
    changed |= ImGui::SliderFloat("Caves", &g->caves, 0.0f, 1.0f, g->caves > 0.0f ? "%.2f" : "None");
    changed |= ImGui::DragFloatRange2("Low, high", &g->low, &g->high, 0.1f, -2000.0f, 2000.0f, "%.1f m");
    ImGui::SetItemTooltip("Above the ground's level : the Low layer is under the first one, the High layer over the second one");
    return changed;
}

// What it takes. False : it can't be made.
static bool draw_estimate(int kind, float voxel_size, const TerrainGeneration* g)
{
    int chunks[3];
    int drawn = 0;
    bool fits = terrain_generation_chunks(kind, voxel_size, g, chunks, &drawn) != 0;
    ImGui::TextDisabled("%d x %d x %d chunks, about %d with ground in them", chunks[0], chunks[1], chunks[2], drawn);

    if (!fits)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Too large : make it smaller, or its voxels larger.");
    }

    return fits;
}

static void draw_new_terrain(void)
{
    if (new_requested)
    {
        ImGui::OpenPopup("New Terrain");
        new_requested = false;
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (!ImGui::BeginPopupModal("New Terrain", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        return;
    }

    for (int kind = 0; kind < TERRAIN_KIND_COUNT; kind++)
    {
        if (kind > 0)
        {
            ImGui::SameLine();
        }

        if (ImGui::RadioButton(kind_names[kind], new_kind == kind) && new_kind != kind)
        {
            set_new_kind(kind);
        }
    }

    ImGui::PushItemWidth(220);
    ImGui::InputText("Name", new_name, sizeof(new_name));
    ImGui::SeparatorText("Generation");
    draw_generation(new_kind, &new_generation);
    ImGui::SeparatorText("Precision");
    ImGui::DragFloat("Voxel size", &new_voxel_size, 0.01f, 0.1f, 16.0f, "%.2f m");
    ImGui::SetItemTooltip("The smallest detail it can have. Half the size : 4 times more triangles, 8 times more memory");
    ImGui::PopItemWidth();
    new_voxel_size = SDL_clamp(new_voxel_size, 0.1f, 16.0f);

    bool fits = draw_estimate(new_kind, new_voxel_size, &new_generation);
    ImGui::Separator();
    ImGui::BeginDisabled(!fits || !new_name[0]);

    if (ImGui::Button("Create", ImVec2(120.0f, 0.0f)))
    {
        create_terrain();
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

// --- What's being edited ----------------------------------------------------------------------

void terrain_set_editing(bool wanted)
{
    if (stroke)
    {
        end_stroke();
    }

    const SceneObject* object = selected_terrain();
    editing = wanted && object && asset_get_terrain(object->terrain);

    if (!editing)
    {
        return;
    }

    tilemap_set_editing(false);
    SDL_snprintf(edited_path, sizeof(edited_path), "%s", object->terrain);
    *editor_panel_open(editor_draw_terrain_panel) = true;
}

// By where the keys are, like the level editor's.
static void brush_keys(void)
{
    static const Scancode keys[BRUSH_COUNT] = { SCANCODE_1, SCANCODE_2, SCANCODE_3, SCANCODE_4, SCANCODE_5, SCANCODE_6, SCANCODE_7, SCANCODE_8, SCANCODE_9 };
    bool active = editing && !stroke && !ImGui::GetIO().WantTextInput && !editor_camera_flying();

    for (int i = 0; i < BRUSH_COUNT; i++)
    {
        bool down = input_is_key_down(keys[i]) != 0;

        if (down && !keys_down[i] && active)
        {
            brush_mode = i;
        }

        keys_down[i] = down;
    }
}

void terrain_editor_update(void)
{
    draw_new_terrain();

    if (!editing)
    {
        return;
    }

    // It follows the selection.
    const SceneObject* object = selected_terrain();

    if (!object || editor_is_playing() || !asset_get_terrain(object->terrain))
    {
        terrain_set_editing(false);
        return;
    }

    if (SDL_strcmp(edited_path, object->terrain) != 0)
    {
        terrain_set_editing(true);
    }

    brush_keys();
}

void terrain_draw_menu(void)
{
    static const char* const items[TERRAIN_KIND_COUNT] = { ICON_PLUS "  New Flat Terrain...", ICON_EARTH "  New Planet...", ICON_MOUNTAIN "  New Floating Island..." };

    for (int kind = 0; kind < TERRAIN_KIND_COUNT; kind++)
    {
        if (ImGui::MenuItem(items[kind]))
        {
            terrain_request_new(kind);
        }
    }

    ImGui::Separator();

    if (ImGui::MenuItem(ICON_PAINT "  Edit Terrain", NULL, editing, selected_terrain() != NULL))
    {
        terrain_set_editing(!editing);
    }

    ImGui::SetItemTooltip("Sculpts and paints the selected object's terrain, in the view");

    // The project's terrains, to put in the scene.
    if (ImGui::BeginMenu("Add to the Scene"))
    {
        int found = 0;

        for (int i = 0; i < asset_database_count(); i++)
        {
            const AssetEntry* entry = asset_database_get(i);

            if (entry->type == ASSET_TERRAIN)
            {
                found++;

                if (ImGui::MenuItem(entry->path))
                {
                    editor_add_terrain(entry->path);
                    break; // it may have changed the list
                }
            }
        }

        if (!found)
        {
            ImGui::TextDisabled("No terrain in Assets : make a new one.");
        }

        ImGui::EndMenu();
    }

    ImGui::Separator();

    if (ImGui::MenuItem("Undo", "Ctrl+Z", false, editing && undo_stack.count > 0))
    {
        terrain_undo(false);
    }

    if (ImGui::MenuItem("Redo", "Ctrl+Y", false, editing && redo_stack.count > 0))
    {
        terrain_undo(true);
    }
}

bool terrain_component(SceneObject* object)
{
    if (editor_asset_slot("Terrain", object->terrain, sizeof(object->terrain), ASSET_TERRAIN))
    {
        editor_begin_edit();
    }

    const Terrain* terrain = object->terrain[0] ? asset_get_terrain(object->terrain) : NULL;

    if (!terrain)
    {
        ImGui::TextDisabled("This terrain can't be read.");
        return false;
    }

    SceneTerrainStats stats;
    scene_terrain_get_stats(terrain, &stats);
    ImGui::TextDisabled("%s, %.2f m voxels", kind_names[terrain->kind], terrain->voxel_size);
    ImGui::TextDisabled("%d chunks drawn, %d triangles", stats.chunks, stats.triangles);
    ImGui::BeginDisabled(editor_is_playing());

    if (ImGui::Button(editing ? "Done" : "Edit"))
    {
        terrain_set_editing(!editing);
    }

    ImGui::SameLine();

    if (ImGui::Button("Make a copy"))
    {
        char path[ASSET_PATH_SIZE];

        if (save_new(terrain, object->name, path))
        {
            editor_begin_edit();
            SDL_snprintf(object->terrain, sizeof(object->terrain), "%s", path);
            editor_set_status("Created '%s'.", path);
        }
    }

    ImGui::SetItemTooltip("This object gets a terrain of its own : the others using this one keep it as it is");
    ImGui::EndDisabled();
    return false;
}

// --- Sculpting --------------------------------------------------------------------------------

typedef struct
{
    const Terrain* terrain;
    Mat4 to_clip;
    ImVec2 window;
} TerrainSpace;

static bool to_window(const TerrainSpace* space, Vec3 p, ImVec2* out)
{
    float clip[4];
    mat4_transform(space->to_clip, p.x, p.y, p.z, 1.0f, clip);

    if (clip[3] <= 1e-4f)
    {
        return false;
    }

    *out = ImVec2((clip[0] / clip[3] * 0.5f + 0.5f) * space->window.x, (0.5f - clip[1] / clip[3] * 0.5f) * space->window.y);
    return true;
}

// A circle of the brush's, lying on the ground.
static void draw_ring(ImDrawList* draw_list, const TerrainSpace* space, Vec3 center, Vec3 normal, float radius, ImU32 color, float thickness)
{
    enum { POINTS = 64 };
    Vec3 side = vec3_normalize(vec3_cross(normal, SDL_fabsf(normal.y) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f)));
    Vec3 other = vec3_cross(normal, side);
    ImVec2 previous;
    bool has_previous = false;

    for (int i = 0; i <= POINTS; i++)
    {
        float angle = (float)i / (float)POINTS * 2.0f * SDL_PI_F;
        Vec3 offset = vec3_add(vec3_scale(side, SDL_cosf(angle) * radius), vec3_scale(other, SDL_sinf(angle) * radius));
        Vec3 p = vec3_add(center, offset);
        float distance = 0.0f;

        // Down to the ground from over it, if there's some there.
        if (terrain_raycast(space->terrain, vec3_add(p, vec3_scale(normal, radius)), vec3_scale(normal, -1.0f), radius * 2.0f, &distance, NULL))
        {
            p = vec3_add(p, vec3_scale(normal, radius - distance));
        }

        ImVec2 point;
        bool visible = to_window(space, p, &point);

        if (visible && has_previous)
        {
            draw_list->AddLine(previous, point, color, thickness);
        }

        previous = point;
        has_previous = visible;
    }
}

static void apply_plant_brush(Terrain* terrain, Vec3 hit, Vec3 normal, float seconds)
{
    bool erase = (brush_mode == BRUSH_ERASE) != ImGui::GetIO().KeyShift;
    TerrainSowing sowing;
    SDL_zero(sowing);
    sowing.types = brush_plants;
    sowing.center = hit;
    sowing.normal = normal;
    sowing.radius = brush_radius;
    sowing.falloff = brush_falloff;
    sowing.strength = 1.0f - SDL_powf(1.0f - SDL_min(brushes[brush_mode].strength, 0.999f), seconds * 12.0f);
    sowing.seed = SDL_rand_bits();

    if (erase)
    {
        terrain_erase_plants(terrain, &sowing, &stroke_patch);
    }
    else
    {
        terrain_sow(terrain, &sowing, &stroke_patch);
    }
}

static void apply_brush(Terrain* terrain, Vec3 hit, Vec3 normal, float seconds)
{
    if (brush_mode >= TERRAIN_BRUSH_COUNT)
    {
        apply_plant_brush(terrain, hit, normal, seconds);
        return;
    }

    const ImGuiIO& io = ImGui::GetIO();
    int mode = brush_mode;
    bool opposite = io.KeyShift;

    if (io.KeyCtrl && mode != TERRAIN_BRUSH_PAINT)
    {
        mode = TERRAIN_BRUSH_SMOOTH;
    }
    else if (opposite && (mode == TERRAIN_BRUSH_ADD || mode == TERRAIN_BRUSH_DIG))
    {
        mode = mode == TERRAIN_BRUSH_ADD ? TERRAIN_BRUSH_DIG : TERRAIN_BRUSH_ADD;
        opposite = false;
    }

    TerrainBrush brush;
    SDL_zero(brush);
    brush.mode = mode;
    brush.center = hit;
    brush.radius = brush_radius;
    brush.falloff = brush_falloff;
    brush.layer = opposite ? TERRAIN_LAYER_GROUND : brush_layer;
    brush.seed = terrain->generation.seed;

    float strength = brushes[mode].strength;

    switch (mode)
    {
    case TERRAIN_BRUSH_RAISE:
    case TERRAIN_BRUSH_NOISE:
        brush.strength = strength * seconds * (opposite ? -1.0f : 1.0f);
        break;

    // A ball that only goes a little further than the ground : the stroke grows, or digs, along it.
    case TERRAIN_BRUSH_ADD:
        brush.center = vec3_add(hit, vec3_scale(normal, strength * seconds - brush_radius));
        break;

    case TERRAIN_BRUSH_DIG:
        brush.center = vec3_add(hit, vec3_scale(normal, brush_radius - strength * seconds));
        break;

    default:
        brush.strength = 1.0f - SDL_powf(1.0f - SDL_min(strength, 0.999f), seconds * 12.0f);
        brush.target = stroke_start;
        brush.normal = flatten_slope ? stroke_normal : vec3(0.0f, 0.0f, 0.0f);
        break;
    }

    terrain_apply_brush(terrain, &brush, &stroke_patch);
}

bool terrain_viewport(const SceneView* view, bool hovered)
{
    const SceneObject* object = selected_terrain();
    Terrain* terrain = object ? asset_get_terrain(object->terrain) : NULL;
    ImGuiIO& io = ImGui::GetIO();

    if (!terrain)
    {
        return true;
    }

    // The ground under the mouse.
    Mat4 matrix = scene_object_matrix(object, editor_view_origin());
    Mat4 inverse = mat4_inverse(matrix);
    Vec3 world_origin, world_direction;
    float o[4], d[4];
    editor_mouse_ray(view, io.MousePos, &world_origin, &world_direction);
    mat4_transform(inverse, world_origin.x, world_origin.y, world_origin.z, 1.0f, o);
    mat4_transform(inverse, world_direction.x, world_direction.y, world_direction.z, 0.0f, d);

    Vec3 origin = vec3(o[0], o[1], o[2]);
    Vec3 direction = vec3(d[0], d[1], d[2]);
    float length = vec3_length(direction);
    float distance = 0.0f;
    Vec3 normal = vec3(0.0f, 1.0f, 0.0f);
    direction = vec3_scale(direction, 1.0f / SDL_max(length, 1e-6f));
    bool on_ground = terrain_raycast(terrain, origin, direction, length, &distance, &normal) != 0;
    Vec3 hit = vec3_add(origin, vec3_scale(direction, distance));
    bool wheel_taken = false;

    if (hovered && !editor_camera_dragging())
    {
        if (io.MouseWheel != 0.0f && io.KeyCtrl)
        {
            brush_radius = SDL_clamp(brush_radius * SDL_powf(1.12f, io.MouseWheel), terrain->voxel_size, 500.0f);
            wheel_taken = true;
        }
        else if (io.MouseWheel != 0.0f && io.KeyShift)
        {
            float* strength = &brushes[brush_mode].strength;
            *strength = SDL_clamp(*strength * SDL_powf(1.12f, io.MouseWheel), 0.01f, brushes[brush_mode].max_strength);
            wheel_taken = true;
        }

        if (!stroke && on_ground && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.KeyAlt)
        {
            stroke = true;
            stroke_start = hit;
            stroke_normal = normal;
        }
    }

    // A stroke goes on until its button is released, even over a panel.
    if (stroke)
    {
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            end_stroke();
        }
        else if (on_ground)
        {
            apply_brush(terrain, hit, normal, SDL_min(io.DeltaTime, MAX_STROKE_STEP));
        }
    }

    if (on_ground && (hovered || stroke) && !editor_camera_dragging())
    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImVec2 view_min, view_size;
        editor_view_rect(&view_min, &view_size);
        draw_list->PushClipRect(view_min, ImVec2(view_min.x + view_size.x, view_min.y + view_size.y), true);

        TerrainSpace space = { terrain, mat4_multiply(view->view_projection, matrix), io.DisplaySize };
        bool smoothing = io.KeyCtrl && brush_mode < TERRAIN_BRUSH_PAINT;
        ImU32 color = smoothing ? IM_COL32(120, 200, 255, 255) : io.KeyShift ? IM_COL32(255, 110, 80, 255) : IM_COL32(255, 220, 64, 255);
        draw_ring(draw_list, &space, hit, normal, brush_radius, IM_COL32(0, 0, 0, 120), 4.0f);
        draw_ring(draw_list, &space, hit, normal, brush_radius, color, 2.0f);

        if (brush_falloff > 0.02f && brush_falloff < 0.98f && brush_mode != TERRAIN_BRUSH_ADD && brush_mode != TERRAIN_BRUSH_DIG)
        {
            draw_ring(draw_list, &space, hit, normal, brush_radius * (1.0f - brush_falloff), (color & 0x00FFFFFF) | 0x60000000, 1.0f);
        }

        ImVec2 from, to;

        if (to_window(&space, hit, &from) && to_window(&space, vec3_add(hit, vec3_scale(normal, brush_radius * 0.35f)), &to))
        {
            draw_list->AddLine(from, to, color, 2.0f);
        }

        draw_list->PopClipRect();
    }

    return !stroke && !wheel_taken;
}

// --- The panel --------------------------------------------------------------------------------

static void draw_brushes(void)
{
    ImGui::SeparatorText("Brush");
    float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 4.0f) / 5.0f;

    for (int i = 0; i < BRUSH_COUNT; i++)
    {
        if (i % 5 != 0)
        {
            ImGui::SameLine();
        }

        bool active = brush_mode == i;

        if (active)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }

        if (ImGui::Button(brushes[i].name, ImVec2(width, 0.0f)))
        {
            brush_mode = i;
        }

        if (active)
        {
            ImGui::PopStyleColor();
        }

        ImGui::SetItemTooltip("%s", brushes[i].help);
    }

    BrushInfo* info = &brushes[brush_mode];
    ImGui::SliderFloat("Radius", &brush_radius, 0.5f, 100.0f, "%.1f m", ImGuiSliderFlags_Logarithmic);
    ImGui::SetItemTooltip("Ctrl + wheel, over the view");
    ImGui::PushID(brush_mode);
    ImGui::SliderFloat("Strength", &info->strength, 0.01f, info->max_strength, info->strength_label, ImGuiSliderFlags_Logarithmic);
    ImGui::SetItemTooltip("Shift + wheel, over the view");
    ImGui::PopID();

    if (brush_mode != TERRAIN_BRUSH_ADD && brush_mode != TERRAIN_BRUSH_DIG)
    {
        ImGui::SliderFloat("Softness", &brush_falloff, 0.0f, 1.0f, "%.2f");
    }

    if (brush_mode == TERRAIN_BRUSH_FLATTEN)
    {
        ImGui::Checkbox("Along the slope", &flatten_slope);
        ImGui::SetItemTooltip("The slope where the stroke starts, rather than level : roads, ramps");
    }

    ImGui::TextDisabled(brush_mode < TERRAIN_BRUSH_PAINT ? "Shift : the opposite, Ctrl : smooth" : "Shift : the opposite");
}

static const char* file_name(const char* path)
{
    const char* name = SDL_strrchr(path, '/');
    return name ? name + 1 : path;
}

// A layer's material : one of the project's, or an image, or an engine's. Returns whether it changed.
static bool material_combo(char* path, size_t path_size)
{
    bool changed = false;

    if (ImGui::BeginCombo("Material", path[0] ? file_name(path) : "None : its color"))
    {
        if (ImGui::Selectable("None : its color", !path[0]))
        {
            path[0] = '\0';
            changed = true;
        }

        static const AssetType types[2] = { ASSET_MATERIAL, ASSET_TEXTURE };

        for (int t = 0; t < 2; t++)
        {
            for (int i = 0; i < asset_database_count(); i++)
            {
                const AssetEntry* entry = asset_database_get(i);

                if (entry->type == types[t] && ImGui::Selectable(entry->path, SDL_strcmp(entry->path, path) == 0))
                {
                    SDL_snprintf(path, path_size, "%s", entry->path);
                    changed = true;
                }
            }
        }

        for (int i = 0; i < asset_builtin_material_count(); i++)
        {
            const BuiltinMaterial* material = asset_builtin_material(i);

            if (!material->tool && ImGui::Selectable(material->label, SDL_strcmp(material->path, path) == 0))
            {
                SDL_snprintf(path, path_size, "%s", material->path);
                changed = true;
            }
        }

        ImGui::EndCombo();
    }

    const char* dropped = editor_accept_asset(ASSET_MATERIAL);
    dropped = dropped ? dropped : editor_accept_asset(ASSET_TEXTURE);

    if (dropped)
    {
        SDL_snprintf(path, path_size, "%s", dropped);
        changed = true;
    }

    return changed;
}

static void draw_layers(Terrain* terrain)
{
    ImGui::SeparatorText("Layers");

    for (int i = 0; i < TERRAIN_LAYERS; i++)
    {
        TerrainLayer* layer = &terrain->layers[i];
        ImGui::PushID(i);

        if (ImGui::RadioButton(layer_names[i], brush_layer == i))
        {
            brush_layer = i;
            brush_mode = TERRAIN_BRUSH_PAINT;
        }

        ImGui::SetItemTooltip("%s. Click : paint it", layer_help[i]);

        if (i % 2 == 0)
        {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.5f);
        }

        ImGui::PopID();
        (void)layer;
    }

    TerrainLayer* layer = &terrain->layers[brush_layer];
    ImGui::PushID(brush_layer);
    bool had_material = layer->material[0] != '\0';

    if (material_combo(layer->material, sizeof(layer->material)) && layer->material[0] && !had_material)
    {
        layer->color[0] = layer->color[1] = layer->color[2] = 1.0f; // the material's own
    }

    // Kept linear, shown as everywhere else.
    ImGui::ColorEdit3(layer->material[0] ? "Tint" : "Color", layer->color, ImGuiColorEditFlags_Float);

    if (!layer->material[0])
    {
        ImGui::SliderFloat("Roughness", &layer->roughness, 0.05f, 1.0f, "%.2f");
    }

    ImGui::DragFloat("Repeats every", &layer->size, 0.05f, 0.1f, 1000.0f, "%.2f m");
    ImGui::SliderFloat("Stains", &layer->variation, 0.0f, 1.0f, "%.2f");
    ImGui::SetItemTooltip("Large light and dark areas : they hide that a texture repeats");
    ImGui::PopID();
}

// --- Vegetation -----------------------------------------------------------------------------

static void count_plants(const Terrain* terrain)
{
    if (plant_counts_of[0] == terrain->id && plant_counts_of[1] == terrain->plants_revision)
    {
        return;
    }

    SDL_zeroa(plant_counts);
    plant_counts_of[0] = terrain->id;
    plant_counts_of[1] = terrain->plants_revision;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        for (int i = 0; i < terrain->data[c].plant_count; i++)
        {
            plant_counts[terrain->data[c].plants[i].type]++;
        }
    }
}

// Returns whether one was chosen.
static bool model_combo(const char* label, const char* shown, char* path, size_t path_size)
{
    bool chosen = false;

    if (ImGui::BeginCombo(label, shown))
    {
        int found = 0;

        for (int i = 0; i < asset_database_count(); i++)
        {
            const AssetEntry* entry = asset_database_get(i);

            if (entry->type == ASSET_MODEL)
            {
                found++;

                if (ImGui::Selectable(entry->path, SDL_strcmp(entry->path, path) == 0))
                {
                    SDL_snprintf(path, path_size, "%s", entry->path);
                    chosen = true;
                }
            }
        }

        if (!found)
        {
            ImGui::TextDisabled("No model in Assets.");
        }

        ImGui::EndCombo();
    }

    const char* dropped = editor_accept_asset(ASSET_MODEL);

    if (dropped)
    {
        SDL_snprintf(path, path_size, "%s", dropped);
        chosen = true;
    }

    return chosen;
}

static void add_plant_type(Terrain* terrain, const char* model)
{
    int free_slot = -1;

    for (int t = TERRAIN_MAX_PLANT_TYPES - 1; t >= 0; t--)
    {
        free_slot = terrain->plant_types[t].model[0] ? free_slot : t;
    }

    if (free_slot < 0)
    {
        editor_set_status("A terrain has %d types of vegetation at most.", TERRAIN_MAX_PLANT_TYPES);
        return;
    }

    TerrainPlantType* type = &terrain->plant_types[free_slot];
    terrain_default_plant_type(type);
    SDL_snprintf(type->model, sizeof(type->model), "%s", model);
    SDL_snprintf(type->name, sizeof(type->name), "%s", file_name(model));
    char* dot = SDL_strrchr(type->name, '.');

    if (dot)
    {
        *dot = '\0';
    }

    // A first guess, from its size : as close to each other as they are large, and a trunk in the middle.
    const LoadedModel* loaded = asset_get_model(model);

    if (loaded)
    {
        const float* lo = loaded->data.bounds_min;
        const float* hi = loaded->data.bounds_max;
        float width = SDL_max(0.1f, SDL_max(hi[0] - lo[0], hi[2] - lo[2]));
        type->density = SDL_clamp(50.0f / (width * width), 0.05f, 400.0f);
        type->trunk_height = SDL_max(0.1f, hi[1] * 0.5f);
        type->trunk_radius = SDL_max(0.05f, width * 0.06f);
    }

    plant_type = free_slot;
    brush_plants = 1u << free_slot;
    brush_mode = BRUSH_SOW;
}

static void draw_plant_impostor(const TerrainPlantType* type)
{
    const Impostor* impostor = type->impostor[0] ? asset_get_impostor(type->impostor) : NULL;
    SceneObject object;
    scene_vegetation_object(type, &object);
    bool right = impostor && impostor->header.look == scene_impostor_look(&object);
    bool queued = impostors_plant_queued(edited_path, plant_type);

    if (!type->impostor[0])
    {
        ImGui::TextDisabled("No impostor : its model is drawn however far it is.");
    }
    else if (!right)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), impostor ? "Its impostor is out of date : not used." : "Its impostor can't be read.");
    }
    else
    {
        Mat4 identity = mat4_identity();
        ImGui::TextDisabled("Its impostor replaces it from %.0f m", scene_impostor_distance(&object, &impostor->header, &identity, editor_camera()));
    }

    ImGui::BeginDisabled(queued || lighting_is_baking());

    if (ImGui::Button(queued ? "Baking..." : type->impostor[0] ? "Bake its impostor again" : "Bake its impostor", ImVec2(-1.0f, 0.0f)))
    {
        impostors_request_plant(edited_path, plant_type);
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Images of it from all around, drawn in its place from afar : what makes forests possible");
}

static void draw_plant_settings(TerrainPlantType* type)
{
    ImGui::InputText("Name", type->name, sizeof(type->name));
    model_combo("Model", file_name(type->model), type->model, sizeof(type->model));
    editor_asset_slot("Material", type->material, sizeof(type->material), ASSET_MATERIAL);
    ImGui::SetItemTooltip("In place of all of the model's own");

    if (ImGui::TreeNodeEx("How it's sown", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::DragFloat("Density", &type->density, 0.02f, 0.01f, 2000.0f, "%.2f / 100 m2", ImGuiSliderFlags_Logarithmic);
        ImGui::SetItemTooltip("Where there's the most of it : no closer than %.1f m to each other", (double)terrain_plant_spacing(type));
        ImGui::DragFloatRange2("Scale", &type->scale[0], &type->scale[1], 0.01f, 0.01f, 100.0f, "%.2f");
        ImGui::SliderFloat("Tilt", &type->tilt, 0.0f, 90.0f, "%.0f deg");
        ImGui::SetItemTooltip("Away from its upright, at random, at most");
        ImGui::SliderFloat("Follow slope", &type->align, 0.0f, 1.0f, "%.2f");
        ImGui::SetItemTooltip("0 : upright, as trees ; 1 : flat on the ground, as rocks and grass");
        ImGui::DragFloatRange2("Slopes", &type->slope[0], &type->slope[1], 0.5f, 0.0f, 180.0f, "%.0f deg");

        for (int l = 0; l < TERRAIN_LAYERS; l++)
        {
            bool grows = (type->layers >> l & 1u) != 0;

            if (l > 0)
            {
                ImGui::SameLine();
            }

            if (ImGui::Checkbox(layer_names[l], &grows))
            {
                type->layers ^= 1u << l;
            }
        }

        ImGui::TextDisabled("What's already there stays as it is.");
        ImGui::TreePop();
    }

    if (ImGui::TreeNodeEx("How it's drawn", ImGuiTreeNodeFlags_DefaultOpen))
    {
        bool shadows = type->casts_shadows != 0;
        ImGui::DragFloat("Into the ground", &type->sink, 0.01f, -100.0f, 100.0f, "%.2f m");

        if (ImGui::Checkbox("Casts shadows", &shadows))
        {
            type->casts_shadows = shadows;
        }

        bool lightmaps = type->no_lightmaps == 0;

        if (ImGui::Checkbox("Lightmaps", &lightmaps))
        {
            type->no_lightmaps = !lightmaps;
        }

        ImGui::SetItemTooltip("When the lighting is baked, each of them gets a small lightmap of its own. Off : the probes light them,\n"
            "which leaves more room for the other types (Project settings > Baking > Vegetation)");

        ImGui::DragFloat("Gone from", &type->draw_distance, 1.0f, 0.0f, 20000.0f, type->draw_distance > 0.0f ? "%.0f m" : "Never");
        ImGui::SetItemTooltip("Farther, it isn't drawn at all : for grass. The larger ones are seen from farther");
        ImGui::DragFloat("Impostor from", &type->impostor_distance, 0.5f, 0.0f, 20000.0f, type->impostor_distance > 0.0f ? "%.0f m" : "Automatic");
        draw_plant_impostor(type);
        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Collision"))
    {
        ImGui::Combo("Shape", &type->collision, "None\0Trunk\0Convex hull\0");
        ImGui::SetItemTooltip("Trunk : a capsule, for trees ; convex hull : for rocks");

        if (type->collision == TERRAIN_PLANT_TRUNK)
        {
            ImGui::DragFloat("Radius", &type->trunk_radius, 0.01f, 0.01f, 50.0f, "%.2f m");
            ImGui::DragFloat("Height", &type->trunk_height, 0.05f, 0.01f, 200.0f, "%.2f m");
        }

        ImGui::TreePop();
    }
}

// `patch` : what it did to the plants, other than through the brush.
static void draw_vegetation(Terrain* terrain, TerrainPatch* patch)
{
    if (!ImGui::CollapsingHeader("Vegetation", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    ImGui::PushID("vegetation");
    count_plants(terrain);

    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        const TerrainPlantType* type = &terrain->plant_types[t];
        bool sown = (brush_plants >> t & 1u) != 0;

        if (!type->model[0])
        {
            continue;
        }

        ImGui::PushID(t);

        if (ImGui::Checkbox("##sown", &sown))
        {
            brush_plants ^= 1u << t;
        }

        ImGui::SetItemTooltip("Whether the brush sows it, and erases it");
        ImGui::SameLine();
        char label[96];
        SDL_snprintf(label, sizeof(label), "%s (%d)###type", type->name[0] ? type->name : file_name(type->model), plant_counts[t]);

        if (ImGui::Selectable(label, plant_type == t))
        {
            plant_type = t;
        }

        ImGui::PopID();
    }

    char added[TERRAIN_PATH_SIZE] = "";

    if (model_combo("##add", "Add a type...", added, sizeof(added)))
    {
        add_plant_type(terrain, added);
    }

    TerrainPlantType* type = &terrain->plant_types[plant_type];

    if (type->model[0])
    {
        ImGui::PushID(plant_type);
        ImGui::Separator();

        TerrainSowing sowing;
        SDL_zero(sowing);
        sowing.types = 1u << plant_type;
        sowing.everywhere = 1;
        sowing.strength = 1.0f;
        sowing.seed = SDL_rand_bits();
        float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;

        if (ImGui::Button("Sow all", ImVec2(width, 0.0f)))
        {
            int count = terrain_sow(terrain, &sowing, patch);
            editor_set_status("Sown : %d.", count);
        }

        ImGui::SetItemTooltip("All over the terrain, where it grows");
        ImGui::SameLine();

        if (ImGui::Button("Erase all", ImVec2(width, 0.0f)))
        {
            terrain_erase_plants(terrain, &sowing, patch);
        }

        ImGui::SameLine();

        if (ImGui::Button("Remove type", ImVec2(width, 0.0f)))
        {
            terrain_erase_plants(terrain, &sowing, patch);
            SDL_zerop(type);
        }
        else
        {
            draw_plant_settings(type);
        }

        ImGui::PopID();
    }

    ImGui::PopID();
}

void terrain_set_plant_impostor(const char* path, int type, const char* impostor)
{
    Terrain* terrain = asset_get_terrain(path);

    if (!terrain || SDL_strcmp(terrain->plant_types[type].impostor, impostor) == 0)
    {
        return;
    }

    Step step;
    SDL_zero(step);
    step.kind = STEP_SETTINGS;
    step.settings = *terrain;
    step.settings.data = NULL;
    SDL_snprintf(terrain->plant_types[type].impostor, sizeof(terrain->plant_types[type].impostor), "%s", impostor);

    if (editing && SDL_strcmp(path, edited_path) == 0)
    {
        record(&step);
    }
    else
    {
        mark_modified(path);
    }
}

// Returns whether the meshes have to be made again.
static void draw_settings(Terrain* terrain)
{
    if (ImGui::CollapsingHeader("Cliffs"))
    {
        bool automatic = terrain->auto_cliffs != 0;

        if (ImGui::Checkbox("On every slope", &automatic))
        {
            terrain->auto_cliffs = automatic;
        }

        ImGui::SetItemTooltip("Steep slopes show the Cliff layer, whatever's painted there : it follows the sculpting");
        ImGui::BeginDisabled(!automatic);
        ImGui::SliderFloat("From", &terrain->cliff_angle, 5.0f, 90.0f, "%.0f deg");
        ImGui::SliderFloat("Blend", &terrain->cliff_blend, 1.0f, 45.0f, "%.0f deg");
        ImGui::EndDisabled();
    }

    if (ImGui::CollapsingHeader("Detail"))
    {
        ImGui::SliderFloat("Full up to", &terrain->lod_distance, 1.0f, 16.0f, "%.1f chunks");
        ImGui::SetItemTooltip("From the camera. Each level after that has 4 times fewer triangles, and goes twice as far");

        SceneTerrainStats stats;
        scene_terrain_get_stats(terrain, &stats);
        ImGui::TextDisabled("%d chunks, %d triangles before culling", stats.chunks, stats.triangles);
        ImGui::TextDisabled("Levels : %d, %d, %d, %d", stats.levels[0], stats.levels[1], stats.levels[2], stats.levels[3]);
    }

    if (terrain->kind == TERRAIN_PLANET && ImGui::CollapsingHeader("Gravity", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::DragFloat("Pull", &terrain->gravity, 0.05f, 0.0f, 200.0f, "%.2f m/s2");
        ImGui::SetItemTooltip("Toward its center, in place of the project's gravity ; 0 : none of its own");
        ImGui::DragFloat("Reach", &terrain->gravity_radius, 0.5f, 0.0f, 20000.0f, "%.0f m");
        ImGui::SetItemTooltip("From its center : farther, the project's gravity is back");
    }
}

// Returns whether the terrain was replaced.
static bool draw_regeneration(Terrain* terrain)
{
    if (!ImGui::CollapsingHeader("Generate again"))
    {
        return false;
    }

    if (regeneration_of != terrain->id)
    {
        regeneration_of = terrain->id;
        regeneration = terrain->generation;
    }

    ImGui::PushID("generation");
    draw_generation(terrain->kind, &regeneration);
    bool fits = draw_estimate(terrain->kind, terrain->voxel_size, &regeneration);
    bool replaced = false;
    ImGui::BeginDisabled(!fits);

    if (ImGui::Button("Generate", ImVec2(-1.0f, 0.0f)))
    {
        Terrain* generated = terrain_regenerate(terrain, &regeneration);

        if (generated)
        {
            Step step;
            SDL_zero(step);
            step.kind = STEP_WHOLE;
            step.whole = asset_swap_terrain(edited_path, generated);
            regeneration_of = generated->id;
            record(&step);
            replaced = true;
        }
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("In place of everything sculpted and painted : Ctrl+Z brings it back");
    ImGui::PopID();
    return replaced;
}

void editor_draw_terrain_panel(bool* open)
{
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - 312 - 352, 40), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(340, 640), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin(ICON_MOUNTAIN " Terrain###Terrain", open))
    {
        ImGui::End();
        return;
    }

    if (!editing)
    {
        ImGui::BeginDisabled(!selected_terrain() || editor_is_playing());

        if (ImGui::Button("Edit the selected terrain", ImVec2(-1.0f, 0.0f)))
        {
            terrain_set_editing(true);
        }

        ImGui::EndDisabled();
        ImGui::BeginDisabled(editor_is_playing());
        ImGui::SeparatorText("New");

        for (int kind = 0; kind < TERRAIN_KIND_COUNT; kind++)
        {
            char label[64];
            SDL_snprintf(label, sizeof(label), "%s...", kind_names[kind]);

            if (ImGui::Button(label, ImVec2(-1.0f, 0.0f)))
            {
                terrain_request_new(kind);
            }
        }

        ImGui::EndDisabled();
        ImGui::End();
        return;
    }

    if (ImGui::Button("Done"))
    {
        terrain_set_editing(false);
        ImGui::End();
        return;
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(edited_path);

    Terrain* terrain = asset_get_terrain(edited_path);

    if (!terrain)
    {
        ImGui::End();
        return;
    }

    ImGui::PushItemWidth(-110.0f);
    draw_brushes();

    Terrain before = *terrain;
    TerrainPatch patch;
    SDL_zero(patch);
    draw_layers(terrain);
    draw_vegetation(terrain, &patch);
    draw_settings(terrain);
    before.plants_revision = terrain->plants_revision;
    bool changed = SDL_memcmp(&before, terrain, sizeof(before)) != 0;

    // One step for a whole drag of a slider.
    if ((changed && !changing_settings) || patch.count > 0)
    {
        Step step;
        SDL_zero(step);
        step.kind = changed ? STEP_SETTINGS : STEP_STROKE;
        step.settings = before;
        step.settings.data = NULL;
        step.patch = patch;
        record(&step);
        changing_settings = changed;
    }

    if (cliffs_differ(terrain, &before))
    {
        terrain_touch(terrain); // they're in the meshes
    }

    changing_settings = changing_settings && ImGui::IsAnyItemActive();
    draw_regeneration(terrain);
    ImGui::PopItemWidth();
    ImGui::End();
}
