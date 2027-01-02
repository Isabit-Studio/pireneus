// The rendering debug tools : what the 3D view shows of the scene (render3d.h's debug views : lightmaps,
// probes, materials, shadows...), the probes and bricks drawn over it, and the lightmap pages as images.
// The View > Debug menu, the Rendering Debug and Lightmap Pages windows, the legend in the 3D view.

#include "editor.h"

#include "bake/bake.h"
#include "meshedit/edit_mesh_gpu.h"
#include "renderer/render3d/half_float.h"
#include "render/render3d_debug.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene_render.h"

#define MAX_SELECTION_TRIANGLES 4000 // outlined in the Lightmap Pages window : the interface's vertices are limited

enum
{
    LEGEND_NONE,
    LEGEND_BLACK_WHITE,  // 0 to 1
    LEGEND_DENSITY,      // the lightmap density heat map
    LEGEND_LIGHT_COUNT,
    LEGEND_LEVELS,
    LEGEND_VALIDITY,
    LEGEND_SOURCE,
    LEGEND_CASCADES,
    LEGEND_TEXELS
};

typedef struct
{
    const char* group;   // the first of a group names it
    const char* name;
    const char* description;
    int legend;
} ViewInfo;

// By Render3DDebugView.
static const ViewInfo views[RENDER3D_VIEW_COUNT] = {
    { NULL, "Lit", "The normal image", LEGEND_NONE },
    { "Materials", "Albedo", "The base color, without any light", LEGEND_NONE },
    { NULL, "Normals", "In world space, normal maps included : X in red, Y in green, Z in blue", LEGEND_NONE },
    { NULL, "Roughness", "Black : smooth ; white : rough", LEGEND_BLACK_WHITE },
    { NULL, "Metallic", "White : metal", LEGEND_BLACK_WHITE },
    { NULL, "Emissive", "The light the materials emit", LEGEND_NONE },
    { NULL, "Objects", "A color per object drawn (a model : per submesh)", LEGEND_NONE },
    { "Light", "Lighting only", "Everything in the same grey material", LEGEND_NONE },
    { NULL, "Indirect light", "The diffuse light from afar : bounces, sky, baked lights", LEGEND_NONE },
    { NULL, "Indirect light source", "What gives each surface its indirect light", LEGEND_SOURCE },
    { NULL, "Reflections", "The environment and the reflection probes, as each surface's roughness blurs them", LEGEND_NONE },
    { NULL, "Ambient occlusion", "Screen-space, and the materials' own", LEGEND_BLACK_WHITE },
    { NULL, "Sun shadows", "Baked and realtime ones ; white : lit", LEGEND_BLACK_WHITE },
    { NULL, "Shadow cascades", "Which of the sun's shadow maps covers each surface ; stripes : none", LEGEND_CASCADES },
    { NULL, "Light count", "Point and spot lights each pixel goes through (its cluster's)", LEGEND_LIGHT_COUNT },
    { "Lightmaps", "Lightmap", "The baked light alone ; stripes : no lightmap", LEGEND_NONE },
    { NULL, "Lightmap density", "The lightmaps' texels, against the project's texels per meter ; stripes : no lightmap", LEGEND_DENSITY },
    { NULL, "Lightmap pages", "A color per page ; stripes : no lightmap", LEGEND_NONE },
    { NULL, "Baked sun shadows", "From the lightmaps, else from the probes ; stripes : none baked", LEGEND_BLACK_WHITE },
    { "Probe volume", "Probe light", "What the probes give every surface, lightmapped or not ; stripes : outside the volume", LEGEND_NONE },
    { NULL, "Probe density", "How far apart the probes lighting each surface are ; stripes : outside the volume", LEGEND_LEVELS },
    { NULL, "Probe validity", "Red : among probes buried in geometry, where light may leak", LEGEND_VALIDITY },
    { NULL, "Probe sky share", "How much of the sky's light arrives ; white : all of it", LEGEND_BLACK_WHITE },
    { "Textures", "Texel density", "The base color's texels per pixel : in red, finer than what shows, and left out of memory by a game's streaming ; "
        "in blue, blurred ; stripes : a plain color, or a terrain", LEGEND_TEXELS },
};

static const char* const shading_names[RENDER3D_PROBES_COUNT] = { "Hidden", "Light", "Density", "Validity", "Sky share", "Sun visibility" };

// debug_view.slang's colors, as displayed.
static const ImU32 level_colors[BAKE_MAX_PROBE_LEVELS] = { IM_COL32(243, 89, 79, 255), IM_COL32(249, 196, 63, 255), IM_COL32(89, 203, 108, 255), IM_COL32(79, 137, 243, 255) };
static const ImU32 invalid_color = IM_COL32(243, 48, 39, 255);
static const ImU32 valid_color = IM_COL32(63, 203, 89, 255);
static const ImU32 source_colors[4] = { IM_COL32(196, 89, 231, 255), IM_COL32(89, 203, 89, 255), IM_COL32(79, 137, 243, 255), IM_COL32(249, 180, 63, 255) };
static const char* const source_names[4] = { "Realtime GI", "Lightmap", "Probes", "Environment" };

static Render3DDebug debug;
static bool initialized;
static bool show_window;
static bool show_pages;

// The page shown : tone-mapped on the CPU, from the bake's own pixels.
static Texture* preview;
static unsigned preview_bake;       // what it was made from : lighting_bake_number(), then the settings
static int preview_page = -1;
static int preview_channel;
static float preview_ev;
static int page;
static int channel;                 // 0 : light ; 1 : the sun's shadows
static float page_ev;
static float page_zoom = 1.0f;
static bool outline_selection = true;

static float* part_bounds;          // see selection_bounds() ; then what they are of
static unsigned bounds_bake;
static uint32_t bounds_key;
static int bounds_vertices;

static Render3DDebug* state(void)
{
    if (!initialized)
    {
        render3d_default_debug(&debug);
        initialized = true;
    }

    return &debug;
}

static bool available(void)
{
    return editor_project.settings.render_path != RENDER_PATH_2D;
}

void render_debug_apply(bool capture)
{
    if (capture)
    {
        render3d_set_debug(NULL); // a reflection probe captures the scene, not what debugs it
        return;
    }

    Render3DDebug* d = state();
    d->lightmap_density = editor_project.bake.texels_per_meter;
    d->probe_points = NULL;

    if (d->probe_shading != RENDER3D_PROBES_HIDDEN || d->show_bricks)
    {
        d->probe_points = lighting_probe_points(&d->probe_count, &d->brick_count);
    }

    render3d_set_debug(d);
}

// --- Menu and window ---------------------------------------------------------------------------------

void render_debug_draw_menu(void)
{
    Render3DDebug* d = state();

    ImGui::BeginDisabled(!available());

    for (int v = 0; v < RENDER3D_VIEW_COUNT; v++)
    {
        if (views[v].group)
        {
            ImGui::SeparatorText(views[v].group);
        }

        if (ImGui::MenuItem(views[v].name, NULL, d->view == v))
        {
            d->view = (Render3DDebugView)v;
        }

        ImGui::SetItemTooltip("%s", views[v].description);
    }

    ImGui::EndDisabled();
}

void render_debug_draw_window_menu(void)
{
    ImGui::MenuItem("Rendering Debug", NULL, &show_window);
    ImGui::MenuItem("Lightmap Pages", NULL, &show_pages);
}

bool render_debug_probes_shown(void)
{
    return state()->probe_shading != RENDER3D_PROBES_HIDDEN;
}

void render_debug_show_probes(bool shown)
{
    state()->probe_shading = shown ? RENDER3D_PROBES_LIGHT : RENDER3D_PROBES_HIDDEN;
}

static void draw_window(void)
{
    Render3DDebug* d = state();

    ImGui::SetNextWindowSize(ImVec2(340.0f, 0.0f), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Rendering Debug", &show_window))
    {
        ImGui::End();
        return;
    }

    if (!available())
    {
        ImGui::TextWrapped("The 2D render path has nothing of this : see Project Settings.");
        ImGui::End();
        return;
    }

    ImGui::SeparatorText("View");
    ImGui::SetNextItemWidth(-70.0f);

    if (ImGui::BeginCombo("##view", views[d->view].name, ImGuiComboFlags_HeightLargest))
    {
        render_debug_draw_menu();
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(d->view == RENDER3D_VIEW_LIT);

    if (ImGui::Button("Reset", ImVec2(-1.0f, 0.0f)))
    {
        d->view = RENDER3D_VIEW_LIT;
    }

    ImGui::EndDisabled();
    ImGui::TextWrapped("%s", views[d->view].description);

    const BakeResult* baked = lighting_baked();
    BakeProbeVolume volume;
    bool has_volume = baked && bake_probe_volume(baked, &volume);

    ImGui::SeparatorText("Adaptive probes");
    ImGui::BeginDisabled(!has_volume);
    int shading = d->probe_shading;

    if (ImGui::Combo("Probes", &shading, shading_names, RENDER3D_PROBES_COUNT))
    {
        d->probe_shading = (Render3DProbeShading)shading;
    }

    ImGui::SetItemTooltip("The baked probes, as spheres ; in red, those buried in geometry");

    bool bricks = d->show_bricks != 0;

    if (ImGui::Checkbox("Bricks", &bricks))
    {
        d->show_bricks = bricks;
    }

    ImGui::SetItemTooltip("The blocks of 4 x 4 x 4 probes the volume is made of, a color per density");
    ImGui::EndDisabled();

    if (has_volume)
    {
        int probe_count = 0;
        int brick_count = 0;
        lighting_probe_points(&probe_count, &brick_count);
        ImGui::TextDisabled("%d bricks, %d densities from %.2f m, %.1f MB", brick_count, volume.levels, volume.spacing, (double)volume.size / (1024.0 * 1024.0));
    }
    else
    {
        ImGui::TextDisabled("No baked probe volume in use");
    }

    ImGui::SeparatorText("Other probes");
    bool realtime = d->show_realtime_probes != 0;
    bool reflection = d->show_reflection_probes != 0;

    ImGui::BeginDisabled(!render3d_realtime_gi_supported() || !editor_project.settings.quality.gi_enabled);

    if (ImGui::Checkbox("Realtime GI probes", &realtime))
    {
        d->show_realtime_probes = realtime;
    }

    ImGui::EndDisabled();
    ImGui::BeginDisabled(!baked || bake_reflection_probe_count(baked) == 0);

    if (ImGui::Checkbox("Reflection probes", &reflection))
    {
        d->show_reflection_probes = reflection;
    }

    ImGui::SetItemTooltip("What they captured, on mirror balls, and their boxes");
    ImGui::EndDisabled();

    ImGui::SeparatorText("Display");
    ImGui::SliderFloat("Size", &d->probe_size, 0.02f, 0.3f, "%.2f");
    ImGui::SetItemTooltip("The spheres' radius, relative to the distance between probes");
    ImGui::SliderFloat("Distance", &d->distance, 2.0f, 500.0f, "%.0f m", ImGuiSliderFlags_Logarithmic);
    ImGui::SetItemTooltip("Probes and bricks farther from the camera are left out");

    ImGui::SeparatorText("Lightmaps");

    if (baked && bake_page_count(baked) > 0)
    {
        double size = (double)bake_page_size(baked);
        ImGui::TextDisabled("%d pages of %d x %d, %.1f MB", bake_page_count(baked), bake_page_size(baked), bake_page_size(baked),
            size * size * 8.0 * (double)bake_page_count(baked) / (1024.0 * 1024.0));

        if (ImGui::Button("See the pages...", ImVec2(-1.0f, 0.0f)))
        {
            show_pages = true;
        }
    }
    else
    {
        ImGui::TextDisabled("No lightmap in use");
    }

    ImGui::End();
}

// --- Lightmap pages ----------------------------------------------------------------------------------

static void destroy_preview(void)
{
    if (preview)
    {
        wait_renderer_idle();
        destroy_texture(preview);
        preview = NULL;
    }

    preview_page = -1;
}

// As the view exposes light (render3d.c's automatic exposure), then Reinhard.
static float page_exposure(void)
{
    const Render3DLook* look = &editor_project.settings.look;
    const Environment* environment = scene_render_environment();
    float average = environment ? SDL_max(environment->average_luminance * look->sky_intensity, 1e-3f) : 1.0f;
    return 0.22f / average * SDL_powf(2.0f, look->exposure_ev + page_ev);
}

static void update_preview(const BakeResult* baked)
{
    if (preview && preview_bake == lighting_bake_number() && preview_page == page && preview_channel == channel && preview_ev == page_ev)
    {
        return;
    }

    // Every half there is, tone-mapped once : a page has millions of them.
    static uint8_t table[65536];
    float exposure = page_exposure();

    for (int i = 0; i < 65536; i++)
    {
        float value = half_to_float((uint16_t)i);
        value = value > 0.0f ? value : 0.0f; // NaN too

        if (channel == 0)
        {
            value *= exposure;
            value = value > 1e6f ? 1.0f : value / (1.0f + value);
            value = SDL_powf(value, 1.0f / 2.2f);
        }

        table[i] = (uint8_t)(SDL_min(value, 1.0f) * 255.0f + 0.5f);
    }

    int size = bake_page_size(baked);
    size_t texels = (size_t)size * (size_t)size;
    const uint16_t* source = bake_page_pixels(baked, page);
    uint8_t* pixels = (uint8_t*)SDL_malloc(texels * 4);

    for (size_t t = 0; t < texels; t++)
    {
        for (int c = 0; c < 3; c++)
        {
            pixels[t * 4 + c] = table[source[t * 4 + (channel == 0 ? c : 3)]];
        }

        pixels[t * 4 + 3] = 255;
    }

    destroy_preview();
    preview = create_texture_from_pixels(pixels, size, size);
    SDL_free(pixels);
    preview_bake = lighting_bake_number();
    preview_page = page;
    preview_channel = channel;
    preview_ev = page_ev;
}

// The lightmap UVs of an object, and one part's triangles.
typedef struct
{
    const float* uvs;
    const int* pages;
    const uint32_t* indices;
    int part_count;
    int vertex_count;
} ObjectLightmap;

static bool object_lightmap(const BakeResult* baked, const SceneObject* object, ObjectLightmap* out)
{
    SDL_zerop(out);

    if (object->mesh)
    {
        const EditMeshGpu* gpu = edit_mesh_gpu_get(object->mesh);

        if (gpu)
        {
            out->vertex_count = gpu->geometry.vertex_count;
            out->indices = gpu->geometry.indices;
        }
    }
    else if (object->model[0])
    {
        const LoadedModel* model = asset_get_model(object->model);

        if (model)
        {
            out->vertex_count = model->data.vertex_count;
            out->indices = model->data.indices;
        }
    }

    return out->indices && bake_object_lightmap(baked, bake_find_object(baked, bake_key(object->name)), out->vertex_count, &out->uvs, &out->pages, &out->part_count) &&
        out->part_count > 0;
}

// The triangles of a lightmap part : an editable mesh has a single one, all of it ; a model, one per submesh.
static void part_triangles(const SceneObject* object, int part, int* out_first, int* out_count)
{
    *out_first = 0;
    *out_count = 0;

    if (object->mesh)
    {
        *out_count = edit_mesh_gpu_get(object->mesh)->geometry.index_count;
        return;
    }

    const LoadedModel* model = asset_get_model(object->model);

    if (part < model->data.submesh_count)
    {
        *out_first = model->data.submeshes[part].first_index;
        *out_count = model->data.submeshes[part].index_count;
    }
}

// What each lightmap part of the selected object spans in its page : low u, v, high u, v. Kept until another
// is asked for, a model's millions of triangles not being for every frame.
static const float* selection_bounds(const SceneObject* object, const ObjectLightmap* lightmap)
{
    uint32_t key = bake_key(object->name);

    if (part_bounds && bounds_bake == lighting_bake_number() && bounds_key == key && bounds_vertices == lightmap->vertex_count)
    {
        return part_bounds;
    }

    part_bounds = (float*)SDL_realloc(part_bounds, sizeof(float) * 4 * (size_t)lightmap->part_count);
    bounds_bake = lighting_bake_number();
    bounds_key = key;
    bounds_vertices = lightmap->vertex_count;

    for (int p = 0; p < lightmap->part_count; p++)
    {
        float* bounds = &part_bounds[p * 4];
        bounds[0] = bounds[1] = 1e30f;
        bounds[2] = bounds[3] = -1e30f;

        int first;
        int count;
        part_triangles(object, p, &first, &count);

        for (int i = 0; i < count; i++)
        {
            const float* uv = &lightmap->uvs[lightmap->indices[first + i] * 2];
            bounds[0] = SDL_min(bounds[0], uv[0]);
            bounds[1] = SDL_min(bounds[1], uv[1]);
            bounds[2] = SDL_max(bounds[2], uv[0]);
            bounds[3] = SDL_max(bounds[3], uv[1]);
        }
    }

    return part_bounds;
}

// Its triangles, or where there are too many to draw, what they span.
static void draw_selection_outline(const BakeResult* baked, const SceneObject* object, ImVec2 corner, float size)
{
    ObjectLightmap lightmap;

    if (!object_lightmap(baked, object, &lightmap))
    {
        return;
    }

    const float* bounds = selection_bounds(object, &lightmap);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    int budget = MAX_SELECTION_TRIANGLES;

    for (int p = 0; p < lightmap.part_count; p++, bounds += 4)
    {
        int first;
        int count;
        part_triangles(object, p, &first, &count);

        if (lightmap.pages[p] != page || count == 0)
        {
            continue;
        }

        if (count / 3 > budget)
        {
            draw_list->AddRect(ImVec2(corner.x + bounds[0] * size, corner.y + bounds[1] * size), ImVec2(corner.x + bounds[2] * size, corner.y + bounds[3] * size),
                IM_COL32(255, 160, 40, 255), 0.0f, 2.0f);
            continue;
        }

        budget -= count / 3;

        for (int i = 0; i + 2 < count; i += 3)
        {
            ImVec2 points[3];

            for (int k = 0; k < 3; k++)
            {
                const float* uv = &lightmap.uvs[lightmap.indices[first + i + k] * 2];
                points[k] = ImVec2(corner.x + uv[0] * size, corner.y + uv[1] * size);
            }

            draw_list->AddTriangle(points[0], points[1], points[2], IM_COL32(255, 160, 40, 200));
        }
    }
}

static void draw_pages(void)
{
    ImGui::SetNextWindowSize(ImVec2(560.0f, 660.0f), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Lightmap Pages", &show_pages))
    {
        ImGui::End();
        return;
    }

    const BakeResult* baked = lighting_baked();
    int count = baked ? bake_page_count(baked) : 0;

    if (count == 0)
    {
        ImGui::TextDisabled("No lightmap in use : Lighting > Bake lighting.");
        ImGui::End();
        return;
    }

    page = SDL_clamp(page, 0, count - 1);

    int shown = page + 1;
    ImGui::SetNextItemWidth(140.0f);

    if (ImGui::InputInt("##page", &shown))
    {
        page = SDL_clamp(shown - 1, 0, count - 1);
    }

    ImGui::SameLine();
    ImGui::Text("/ %d", count);

    // Straight to the selected object's page (its next one, if it has several).
    const SceneObject* selected = editor_scene.selected >= 0 ? &editor_scene.objects[editor_scene.selected] : NULL;
    ObjectLightmap lightmap;
    bool has_lightmap = selected && object_lightmap(baked, selected, &lightmap);
    ImGui::SameLine();
    ImGui::BeginDisabled(!has_lightmap);

    if (ImGui::Button("Selected object's") && has_lightmap)
    {
        int next = count;
        int lowest = count;

        for (int p = 0; p < lightmap.part_count; p++)
        {
            int q = lightmap.pages[p];

            if (q >= 0)
            {
                lowest = SDL_min(lowest, q);
                next = q > page ? SDL_min(next, q) : next;
            }
        }

        page = next < count ? next : lowest < count ? lowest : page;
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("The page of the selected object's lightmap ; again : its next one");
    ImGui::SameLine();
    ImGui::Checkbox("Outline it", &outline_selection);

    float sun[3];
    bool has_sun = bake_sun_shadows(baked, sun) != 0;
    channel = has_sun ? channel : 0;
    ImGui::RadioButton("Light", &channel, 0);
    ImGui::SameLine();
    ImGui::BeginDisabled(!has_sun);
    ImGui::RadioButton("Sun shadows", &channel, 1);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::SliderFloat("EV", &page_ev, -6.0f, 6.0f, "%+.1f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::SliderFloat("Zoom", &page_zoom, 1.0f, 16.0f, "x%.1f", ImGuiSliderFlags_Logarithmic);

    update_preview(baked);

    if (preview && ImGui::BeginChild("##image", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
    {
        ImVec2 room = ImGui::GetContentRegionAvail();
        float size = SDL_max(64.0f, SDL_min(room.x, room.y)) * page_zoom;
        ImVec2 corner = ImGui::GetCursorScreenPos();
        ImGui::Image(pireneus_imgui_texture(preview), ImVec2(size, size));

        if (ImGui::IsItemHovered())
        {
            int page_size = bake_page_size(baked);
            ImVec2 mouse = ImGui::GetIO().MousePos;
            int x = SDL_clamp((int)((mouse.x - corner.x) / size * (float)page_size), 0, page_size - 1);
            int y = SDL_clamp((int)((mouse.y - corner.y) / size * (float)page_size), 0, page_size - 1);
            const uint16_t* texel = bake_page_pixels(baked, page) + ((size_t)y * (size_t)page_size + (size_t)x) * 4;
            ImGui::SetTooltip("%d, %d\nLight : %.4f  %.4f  %.4f\nSun : %.2f", x, y, half_to_float(texel[0]), half_to_float(texel[1]),
                half_to_float(texel[2]), half_to_float(texel[3]));
        }

        if (selected && outline_selection)
        {
            draw_selection_outline(baked, selected, corner, size);
        }
    }

    if (preview)
    {
        ImGui::EndChild();
    }

    ImGui::End();
}

void render_debug_draw(void)
{
    if (show_window)
    {
        draw_window();
    }

    if (show_pages)
    {
        draw_pages();
    }
    else if (preview)
    {
        destroy_preview();
    }
}

void render_debug_shutdown(void)
{
    destroy_preview();
    SDL_free(part_bounds);
    part_bounds = NULL;
}

// --- The legend in the 3D view -----------------------------------------------------------------------

static float legend_text(ImDrawList* draw_list, float x, float y, const char* text)
{
    draw_list->AddText(ImVec2(x, y), IM_COL32(255, 255, 255, 230), text);
    return ImGui::CalcTextSize(text).x;
}

static void legend_swatches(ImDrawList* draw_list, float x, float y, const ImU32* colors, const char* const* names, int count)
{
    float height = ImGui::GetTextLineHeight();

    for (int i = 0; i < count; i++)
    {
        draw_list->AddRectFilled(ImVec2(x, y + 2.0f), ImVec2(x + height, y + height - 1.0f), colors[i], 2.0f);
        x += height + 5.0f;
        x += legend_text(draw_list, x, y, names[i]) + 14.0f;
    }
}

static void legend_gradient(ImDrawList* draw_list, float x, float y, const ImU32* colors, int count, const char* low, const char* high)
{
    float height = ImGui::GetTextLineHeight();
    float width = 50.0f;
    x += legend_text(draw_list, x, y, low) + 8.0f;

    for (int i = 0; i + 1 < count; i++)
    {
        draw_list->AddRectFilledMultiColor(ImVec2(x, y + 2.0f), ImVec2(x + width, y + height - 1.0f), colors[i], colors[i + 1], colors[i + 1], colors[i]);
        x += width;
    }

    legend_text(draw_list, x + 8.0f, y, high);
}

static void draw_legend_colors(ImDrawList* draw_list, float x, float y, int legend)
{
    static const ImU32 heat[5] = { IM_COL32(0, 0, 255, 255), IM_COL32(0, 255, 255, 255), IM_COL32(0, 255, 0, 255), IM_COL32(255, 255, 0, 255), IM_COL32(255, 0, 0, 255) };
    static const ImU32 grey[2] = { IM_COL32(0, 0, 0, 255), IM_COL32(255, 255, 255, 255) };
    const ImU32 validity[2] = { invalid_color, valid_color };
    char names[BAKE_MAX_PROBE_LEVELS][32];
    const char* pointers[BAKE_MAX_PROBE_LEVELS];

    switch (legend)
    {
    case LEGEND_BLACK_WHITE:
        legend_gradient(draw_list, x, y, grey, 2, "0", "1");
        break;
    case LEGEND_DENSITY:
    {
        float density = editor_project.bake.texels_per_meter;
        SDL_snprintf(names[0], sizeof(names[0]), "%.3g", density * 0.25f);
        SDL_snprintf(names[1], sizeof(names[1]), "%.3g texels per meter", density * 4.0f);
        legend_gradient(draw_list, x, y, heat, 5, names[0], names[1]);
        break;
    }
    case LEGEND_TEXELS:
        legend_gradient(draw_list, x, y, heat, 5, "1/4", "4 texels per pixel");
        break;
    case LEGEND_LIGHT_COUNT:
        legend_gradient(draw_list, x, y, heat, 5, "1", "16 lights or more");
        break;
    case LEGEND_LEVELS:
    {
        const BakeResult* baked = lighting_baked();
        BakeProbeVolume volume;

        if (baked && bake_probe_volume(baked, &volume))
        {
            float spacing = volume.spacing;

            for (int i = 0; i < volume.levels; i++, spacing *= 3.0f)
            {
                SDL_snprintf(names[i], sizeof(names[i]), "%.3g m", spacing);
                pointers[i] = names[i];
            }

            legend_swatches(draw_list, x, y, level_colors, pointers, volume.levels);
        }

        break;
    }
    case LEGEND_VALIDITY:
        legend_gradient(draw_list, x, y, validity, 2, "Buried", "Valid");
        break;
    case LEGEND_SOURCE:
        legend_swatches(draw_list, x, y, source_colors, source_names, 4);
        break;
    case LEGEND_CASCADES:
    {
        static const char* const cascade_names[4] = { "1", "2", "3", "4" };
        legend_swatches(draw_list, x, y, level_colors, cascade_names, SDL_clamp(editor_project.settings.quality.shadow_cascades, 1, 4));
        break;
    }
    default:
        break;
    }
}

void render_debug_draw_legend(ImDrawList* draw_list, ImVec2 view_min, ImVec2 view_size)
{
    Render3DDebug* d = state();

    if (!available())
    {
        return;
    }

    // The view's, then the one of the probes over it if it's another.
    bool has_view = d->view != RENDER3D_VIEW_LIT;
    int legends[2] = { has_view ? views[d->view].legend : LEGEND_NONE, LEGEND_NONE };

    if (lighting_baked())
    {
        legends[1] = d->show_bricks || d->probe_shading == RENDER3D_PROBES_DENSITY ? LEGEND_LEVELS :
            d->probe_shading == RENDER3D_PROBES_VALIDITY ? LEGEND_VALIDITY : LEGEND_NONE;
        legends[1] = legends[1] == legends[0] ? LEGEND_NONE : legends[1];
    }

    int lines = (has_view ? 2 : 0) + (legends[0] != LEGEND_NONE) + (legends[1] != LEGEND_NONE);

    if (lines == 0)
    {
        return;
    }

    float line = ImGui::GetTextLineHeightWithSpacing();
    float width = SDL_max(has_view ? ImGui::CalcTextSize(views[d->view].description).x : 0.0f, 420.0f);
    float x = view_min.x + 20.0f;
    float y = view_min.y + view_size.y - 16.0f - line * (float)lines;

    draw_list->AddRectFilled(ImVec2(x - 8.0f, y - 6.0f), ImVec2(x + width + 8.0f, y + line * (float)lines + 4.0f), IM_COL32(0, 0, 0, 180), 4.0f);

    if (has_view)
    {
        legend_text(draw_list, x, y, views[d->view].name);
        y += line;
        draw_list->AddText(ImVec2(x, y), IM_COL32(190, 190, 190, 230), views[d->view].description);
        y += line;
    }

    for (int i = 0; i < 2; i++)
    {
        if (legends[i] != LEGEND_NONE)
        {
            draw_legend_colors(draw_list, x, y, legends[i]);
            y += line;
        }
    }
}
