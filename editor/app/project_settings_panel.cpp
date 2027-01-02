// The "Project Settings" panel : saved as soon as they change.

#include "editor.h"

static void draw_collision_matrix(ProjectSettings* settings, bool* changed)
{
    // Layers in use : a matrix of checkboxes, symmetric, like Unity's.
    int layers[PROJECT_MAX_LAYERS];
    int count = 0;

    for (int i = 0; i < PROJECT_MAX_LAYERS; i++)
    {
        if (settings->layer_names[i][0])
        {
            layers[count++] = i;
        }
    }

    if (count == 0 || !ImGui::BeginTable("matrix", count + 1, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Borders))
    {
        return;
    }

    ImGui::TableSetupColumn("");

    for (int c = count - 1; c >= 0; c--)
    {
        ImGui::TableSetupColumn(settings->layer_names[layers[c]], ImGuiTableColumnFlags_AngledHeader);
    }

    ImGui::TableAngledHeadersRow();

    for (int r = 0; r < count; r++)
    {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(settings->layer_names[layers[r]]);

        for (int c = count - 1; c >= r; c--)
        {
            ImGui::TableNextColumn();
            ImGui::PushID(r * PROJECT_MAX_LAYERS + c);

            int a = layers[r];
            int b = layers[c];
            bool collides = (settings->layer_masks[a] >> b) & 1;

            if (ImGui::Checkbox("##cell", &collides))
            {
                if (collides)
                {
                    settings->layer_masks[a] |= (uint16_t)(1u << b);
                    settings->layer_masks[b] |= (uint16_t)(1u << a);
                }
                else
                {
                    settings->layer_masks[a] &= (uint16_t)~(1u << b);
                    settings->layer_masks[b] &= (uint16_t)~(1u << a);
                }

                *changed = true;
            }

            ImGui::PopID();
        }
    }

    ImGui::EndTable();
}

// One of the lightmaps' optional effects : whether the next bake has it, and how strong.
static bool draw_bake_effect(const char* label, int* enabled, float* strength, float max, const char* format, const char* tooltip)
{
    ImGui::PushID(label);
    bool on = *enabled != 0;
    bool changed = ImGui::Checkbox(label, &on);
    ImGui::SetItemTooltip("%s", tooltip);
    *enabled = on;

    ImGui::SameLine(ImGui::GetCursorStartPos().x + ImGui::GetFontSize() * 9.0f);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    ImGui::BeginDisabled(!on);
    changed |= ImGui::SliderFloat("##strength", strength, 0.0f, max, format);
    ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

bool editor_draw_bake_effects(BakeSettings* bake)
{
    bool changed = draw_bake_effect("Crispness", &bake->sharpness_enabled, &bake->sharpness, 3.0f, "%.2f",
        "Crisper shadows and contacts. 1 : makes up for the softness of the bicubic filtering (Quality > Lightmaps) ; beyond : crisper.\n"
        "Part of the lightmaps : bake again after a change");
    changed |= draw_bake_effect("Grain", &bake->grain_enabled, &bake->grain, 0.2f, "%.3f",
        "A light noise left in the lighting, for surfaces that look less clean.\nPart of the lightmaps : bake again after a change");
    return changed;
}

void editor_draw_project_settings(bool* open)
{
    ImGui::SetNextWindowSize(ImVec2(560, 560), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Project Settings", open))
    {
        ImGui::End();
        return;
    }

    ProjectSettings* s = &editor_project.settings;
    bool changed = false;

    if (ImGui::BeginTabBar("settings_tabs"))
    {
        if (ImGui::BeginTabItem("Physics"))
        {
            changed |= ImGui::DragFloat3("Gravity (3D)", s->gravity_3d, 0.05f, -100.0f, 100.0f, "%.2f");
            changed |= ImGui::DragFloat2("Gravity (2D)", s->gravity_2d, 0.05f, -100.0f, 100.0f, "%.2f");
            changed |= ImGui::SliderInt("Steps per second", &s->physics_rate, 15, 240);
            changed |= ImGui::SliderInt("Substeps", &s->physics_substeps, 1, 8);
            changed |= ImGui::SliderFloat("Default friction", &s->default_friction, 0.0f, 2.0f);
            changed |= ImGui::SliderFloat("Default restitution", &s->default_restitution, 0.0f, 1.0f);

            ImGui::SeparatorText("Character controller");
            changed |= ImGui::DragFloat("Speed", &s->character_speed, 0.05f, 0.0f, 100.0f, "%.2f m/s");
            changed |= ImGui::DragFloat("Sprint", &s->character_sprint_multiplier, 0.01f, 1.0f, 5.0f, "x%.2f");
            changed |= ImGui::DragFloat("Jump speed", &s->character_jump_speed, 0.05f, 0.0f, 50.0f, "%.2f m/s");
            changed |= ImGui::DragFloat("Acceleration", &s->character_acceleration, 0.5f, 0.0f, 500.0f, "%.1f m/s2");
            changed |= ImGui::SliderFloat("Air control", &s->character_air_control, 0.0f, 1.0f);
            changed |= ImGui::SliderFloat("Max slope", &s->character_max_slope, 0.0f, 89.0f, "%.0f deg");
            changed |= ImGui::DragFloat("Mass", &s->character_mass, 0.5f, 1.0f, 1000.0f, "%.1f kg");

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Collision"))
        {
            ImGui::SeparatorText("Which layers collide");
            draw_collision_matrix(s, &changed);

            ImGui::SeparatorText("Layers");

            for (int i = 0; i < PROJECT_MAX_LAYERS; i++)
            {
                ImGui::PushID(i);
                char label[16];
                SDL_snprintf(label, sizeof(label), "Layer %d", i);
                changed |= ImGui::InputText(label, s->layer_names[i], sizeof(s->layer_names[i]));
                ImGui::PopID();
            }

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Rendering"))
        {
            static const char* const paths[] = { "Deferred+", "Forward+", "2D" };
            static const char* const tonemappers[] = { "ACES", "Khronos Neutral", "Reinhard", "None" };
            int tonemapper = (int)s->look.tonemapper;

            if (ImGui::Combo("Render path", &s->render_path, paths, 3))
            {
                // A preset means different things to each pipeline (MSAA or TAA...) : applied again.
                if (s->quality_preset != QUALITY_CUSTOM)
                {
                    project_apply_quality_preset(s, (QualityPreset)s->quality_preset);
                }

                changed = true;
            }

            if (s->render_path == RENDER_PATH_2D)
            {
                ImGui::TextDisabled("Sprites only : 3D objects aren't drawn.");

                ImGui::SeparatorText("2D");
                bool pixel_perfect = s->render_2d.pixel_perfect != 0;

                if (ImGui::Checkbox("Pixel perfect", &pixel_perfect))
                {
                    s->render_2d.pixel_perfect = pixel_perfect;
                    changed = true;
                }

                ImGui::SetItemTooltip("Renders at a fixed height in pixels, scaled up by a whole factor (orthographic views).");

                ImGui::BeginDisabled(!pixel_perfect);
                changed |= ImGui::SliderInt("Pixel height", &s->render_2d.pixel_height, 90, 1080);
                ImGui::EndDisabled();

                changed |= ImGui::ColorEdit4("Background", s->render_2d.background);
            }
            else
            {
                ImGui::SeparatorText("Image");
                changed |= ImGui::SliderFloat("Exposure (EV)", &s->look.exposure_ev, -5.0f, 5.0f, "%.2f");

                if (ImGui::Combo("Tone mapper", &tonemapper, tonemappers, 4))
                {
                    s->look.tonemapper = (Render3DTonemapper)tonemapper;
                    changed = true;
                }

                changed |= ImGui::SliderFloat("Bloom", &s->look.bloom_strength, 0.0f, 0.3f, "%.3f");
                changed |= ImGui::SliderFloat("Contrast", &s->look.contrast, 0.0f, 1.0f);
                changed |= ImGui::SliderFloat("Saturation", &s->look.saturation, 0.0f, 2.0f);
                changed |= ImGui::SliderFloat("Vignette", &s->look.vignette, 0.0f, 1.0f);

                ImGui::SeparatorText("Light");
                changed |= ImGui::SliderFloat("Sky intensity", &s->look.sky_intensity, 0.0f, 4.0f);
                changed |= ImGui::SliderFloat("Bounce light", &s->look.bounce_strength, 0.0f, 1.0f);
                changed |= ImGui::SliderFloat("Sun softness", &s->look.sun_softness, 0.5f, 20.0f);
                changed |= ImGui::SliderFloat("AO radius", &s->look.ao_radius, 0.05f, 5.0f, "%.2f m");
                changed |= ImGui::SliderFloat("AO power", &s->look.ao_power, 0.2f, 4.0f);

                ImGui::SeparatorText("Fog");
                changed |= ImGui::SliderFloat("Density", &s->look.fog_density, 0.0f, 0.2f, "%.4f");
                changed |= ImGui::SliderFloat("Height falloff", &s->look.fog_height_falloff, 0.001f, 1.0f, "%.3f");
                changed |= ImGui::DragFloat("Base height", &s->look.fog_base_height, 0.1f);
                changed |= ImGui::ColorEdit3("Color", s->look.fog_color);
                changed |= ImGui::ColorEdit3("Toward the sun", s->look.fog_sun_color);
                changed |= ImGui::SliderFloat("Sun power", &s->look.fog_sun_power, 1.0f, 64.0f);
                ImGui::TextDisabled("With volumetrics (Quality), the fog scatters the lights.");
                changed |= ImGui::SliderFloat("Volumetric range", &s->look.volumetric_distance, 5.0f, 500.0f, "%.0f m");
                changed |= ImGui::SliderFloat("Anisotropy", &s->look.volumetric_anisotropy, -0.9f, 0.95f, "%.2f");
                ImGui::SetItemTooltip("0 : light scatters evenly ; toward 1 : mostly forward, a glow around the lights and the sun");
                changed |= ImGui::SliderFloat("Scattering", &s->look.volumetric_intensity, 0.0f, 4.0f, "%.2f");

                if (s->render_path == RENDER_PATH_DEFERRED_PLUS)
                {
                    ImGui::SeparatorText("Reflections");
                    changed |= ImGui::SliderFloat("Ray length", &s->look.ssr_distance, 1.0f, 200.0f, "%.1f m");
                    changed |= ImGui::SliderFloat("Thickness", &s->look.ssr_thickness, 0.02f, 2.0f, "%.2f m");
                }
            }

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Quality"))
        {
            static const char* const presets[] = { "Low", "Medium", "High", "Ultra", "Custom" };

            if (ImGui::Combo("Preset", &s->quality_preset, presets, QUALITY_PRESET_COUNT))
            {
                project_apply_quality_preset(s, (QualityPreset)s->quality_preset);
                changed = true;
            }

            bool quality_changed = false;
            Render3DQuality* q = &s->quality;
            bool ao = q->ao_enabled != 0;
            bool bloom = q->bloom_enabled != 0;
            bool fxaa = q->fxaa_enabled != 0;

            ImGui::SeparatorText("Resolution");
            quality_changed |= ImGui::SliderFloat("Render scale", &q->render_scale, 0.25f, 2.0f, "%.2f");

            ImGui::SeparatorText("Shadows");
            static const char* const sizes[] = { "512", "1024", "2048", "4096" };
            int size_index = q->shadow_resolution <= 512 ? 0 : q->shadow_resolution <= 1024 ? 1 : q->shadow_resolution <= 2048 ? 2 : 3;

            if (ImGui::Combo("Resolution", &size_index, sizes, 4))
            {
                q->shadow_resolution = 512 << size_index;
                quality_changed = true;
            }

            quality_changed |= ImGui::SliderInt("Cascades", &q->shadow_cascades, 1, 4);
            quality_changed |= ImGui::SliderInt("Samples", &q->shadow_samples, 4, 64);
            quality_changed |= ImGui::DragFloat("Distance", &q->shadow_distance, 1.0f, 10.0f, 2000.0f, "%.0f m");

            ImGui::SeparatorText("Point and spot lights");
            static const char* const atlases[] = { "1024", "2048", "4096", "8192" };
            int atlas_index = q->local_shadow_atlas <= 1024 ? 0 : q->local_shadow_atlas <= 2048 ? 1 : q->local_shadow_atlas <= 4096 ? 2 : 3;

            if (ImGui::Combo("Shadow atlas", &atlas_index, atlases, 4))
            {
                q->local_shadow_atlas = 1024 << atlas_index;
                quality_changed = true;
            }

            ImGui::SetItemTooltip("8 x 8 tiles : one per spot light, six per point light");
            quality_changed |= ImGui::SliderInt("Shadowed lights", &q->local_shadow_lights, 0, 32);
            ImGui::SetItemTooltip("At most this many lights cast shadows at once : the most important in view");

            ImGui::SeparatorText("Effects");

            if (ImGui::Checkbox("Ambient occlusion", &ao)) { q->ao_enabled = ao; quality_changed = true; }
            quality_changed |= ImGui::SliderInt("AO slices", &q->ao_slices, 1, 8);
            quality_changed |= ImGui::SliderInt("AO steps", &q->ao_steps, 1, 16);
            if (ImGui::Checkbox("Bloom", &bloom)) { q->bloom_enabled = bloom; quality_changed = true; }
            if (ImGui::Checkbox("FXAA", &fxaa)) { q->fxaa_enabled = fxaa; quality_changed = true; }

            bool volumetrics = q->volumetrics_enabled != 0;
            bool volumetric_lights = q->volumetric_local_lights != 0;
            if (ImGui::Checkbox("Volumetric fog", &volumetrics)) { q->volumetrics_enabled = volumetrics; quality_changed = true; }
            ImGui::SetItemTooltip("Light shafts and halos in the fog (Rendering > Fog : density above 0)");
            quality_changed |= ImGui::SliderInt("Volumetric steps", &q->volumetric_steps, 4, 128);
            if (ImGui::Checkbox("Lights in the fog", &volumetric_lights)) { q->volumetric_local_lights = volumetric_lights; quality_changed = true; }

            bool taa = q->taa_enabled != 0;
            if (ImGui::Checkbox("TAA", &taa)) { q->taa_enabled = taa; quality_changed = true; }
            ImGui::SetItemTooltip("Temporal anti-aliasing : sub-pixel jitter, accumulated over frames");
            quality_changed |= ImGui::SliderFloat("Sharpening", &q->sharpness, 0.0f, 1.0f, "%.2f");
            ImGui::SetItemTooltip("Contrast adaptive sharpening of the final image (0 = off)");

            if (s->render_path != RENDER_PATH_2D)
            {
                ImGui::SeparatorText("Lightmaps");
                bool bicubic = q->lightmap_bicubic != 0;
                if (ImGui::Checkbox("Bicubic filtering", &bicubic)) { q->lightmap_bicubic = bicubic; quality_changed = true; }
                ImGui::SetItemTooltip("Baked shadows with smooth edges : the grid of the lightmaps' texels doesn't show");

                ImGui::SeparatorText("Culling");
                bool gpu_driven = q->gpu_driven != 0;
                bool gpu_occlusion = q->gpu_occlusion_culling != 0;
                bool gpu_driven_supported = render3d_gpu_driven_supported() != 0;

                ImGui::BeginDisabled(!gpu_driven_supported);
                if (ImGui::Checkbox("GPU-driven rendering", &gpu_driven)) { q->gpu_driven = gpu_driven; quality_changed = true; }
                ImGui::SetItemTooltip(gpu_driven_supported ? "The GPU culls the objects and issues their draws" : "Not available with this GPU or backend");
                ImGui::BeginDisabled(!gpu_driven);
                if (ImGui::Checkbox("GPU occlusion culling", &gpu_occlusion)) { q->gpu_occlusion_culling = gpu_occlusion; quality_changed = true; }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("Skips what's hidden behind the rest of the scene, moving objects included : nothing to bake");
                ImGui::EndDisabled();

                ImGui::SeparatorText("Animation");
                static const char* const skinning_modes[] = { "Auto", "CPU, every core", "GPU" };
                quality_changed |= ImGui::Combo("Skinning", &q->skinning, skinning_modes, 3);
                ImGui::SetItemTooltip(render3d_gpu_skinning_supported() ? "Where animated meshes are deformed ; Auto : on the GPU"
                    : "Where animated meshes are deformed : on the CPU, this GPU or backend can't");
            }

            if (s->render_path == RENDER_PATH_FORWARD_PLUS)
            {
                ImGui::SeparatorText("Forward+");
                static const char* const msaa_modes[] = { "Off", "2x", "4x", "8x" };
                int msaa_index = q->msaa_samples >= 8 ? 3 : q->msaa_samples >= 4 ? 2 : q->msaa_samples >= 2 ? 1 : 0;

                if (ImGui::Combo("MSAA", &msaa_index, msaa_modes, 4))
                {
                    q->msaa_samples = msaa_index == 0 ? 1 : 1 << msaa_index;
                    quality_changed = true;
                }
            }
            else if (s->render_path == RENDER_PATH_DEFERRED_PLUS)
            {
                ImGui::SeparatorText("Deferred+");
                bool ssr = q->ssr_enabled != 0;
                if (ImGui::Checkbox("Screen-space reflections", &ssr)) { q->ssr_enabled = ssr; quality_changed = true; }
                quality_changed |= ImGui::SliderInt("Reflection steps", &q->ssr_steps, 4, 128);
            }

            if (s->render_path != RENDER_PATH_2D)
            {
                ImGui::SeparatorText("Realtime global illumination");
                bool gi = q->gi_enabled != 0;
                bool supported = render3d_realtime_gi_supported() != 0;

                ImGui::BeginDisabled(!supported);
                if (ImGui::Checkbox("Realtime GI", &gi)) { q->gi_enabled = gi; quality_changed = true; }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip(supported ? "Ray-traced probes, every frame : in place of the baked lighting" : "Needs a GPU with ray tracing");
                quality_changed |= ImGui::SliderInt("Rays per probe", &q->gi_rays, 16, 256);
                quality_changed |= ImGui::SliderFloat("Probe spacing", &q->gi_spacing, 0.25f, 8.0f, "%.2f m");
                quality_changed |= ImGui::SliderInt("Bouncing lights", &q->gi_lights, 0, 64);
            }

            if (s->render_path != RENDER_PATH_2D)
            {
                ImGui::SeparatorText("Asset streaming");
                AssetStreamingSettings* streaming = &s->streaming;
                bool enabled = streaming->enabled != 0;

                // Whether there's any and how much memory it may take aren't a matter of quality : presets leave them alone.
                if (ImGui::Checkbox("Load textures and meshes as they're needed", &enabled)) { streaming->enabled = enabled; changed = true; }
                ImGui::SetItemTooltip("In the built game : only the mips and the levels of detail that show are in video memory.\n"
                    "The editor always has everything in full");
                ImGui::BeginDisabled(!enabled);
                changed |= ImGui::SliderInt("Memory budget", &streaming->budget, 0, 8192, streaming->budget > 0 ? "%d MB" : "Automatic");
                ImGui::SetItemTooltip("Video memory for what's streamed ; automatic : what the rest of the game leaves of the graphics card's.\n"
                    "When what shows doesn't fit, everything gets a little blurrier");
                ImGui::EndDisabled();
                quality_changed |= ImGui::SliderFloat("Texture detail", &streaming->texture_detail, -3.0f, 1.0f, "%+.2f mips");
                ImGui::SetItemTooltip("0 : a texel per pixel ; -1 : one for two pixels, four times less memory");
                quality_changed |= ImGui::SliderFloat("Mesh error", &streaming->mesh_error, 0.0f, 8.0f, "%.2f pixels");
                ImGui::SetItemTooltip("How far simplified meshes may be from the real ones, in the image. 0 : never simplified");
            }

            if (quality_changed)
            {
                s->quality_preset = QUALITY_CUSTOM;
                changed = true;
            }

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Lighting"))
        {
            BakeSettings* b = &editor_project.bake;
            ImGui::TextWrapped("Baked with Lighting > Bake lighting : lightmaps on the static meshes and models, probes for the rest, occlusion culling. "
                "Lights in Baked mode are then no longer drawn.");
            static const char* const devices[] = { "Auto", "GPU, ray tracing hardware", "GPU, emulated ray tracing", "CPU" };
            int device = (int)b->device;

            if (ImGui::Combo("Bake with", &device, devices, 4))
            {
                b->device = (BakeDevice)device;
                changed = true;
            }

            ImGui::SetItemTooltip("Auto : the fastest this computer has. What can't be used is replaced by the next one :\n"
                "the graphics card's ray tracing, the same done by compute shaders, then the processor. The lighting is the same with all three");
            ImGui::SeparatorText("Lightmaps");
            bool lightmaps = b->lightmaps != 0;

            if (ImGui::Checkbox("Bake lightmaps", &lightmaps))
            {
                b->lightmaps = lightmaps;
                changed = true;
            }

            ImGui::SetItemTooltip("Off : the probes light the static objects too. Much faster to bake, less detailed ; the sun's shadows stay realtime");
            ImGui::BeginDisabled(!lightmaps);
            changed |= ImGui::SliderFloat("Texels per meter", &b->texels_per_meter, 0.5f, 32.0f, "%.1f");
            static const char* const page_sizes[] = { "256", "512", "1024", "2048", "4096" };
            int page_index = b->page_size <= 256 ? 0 : b->page_size <= 512 ? 1 : b->page_size <= 1024 ? 2 : b->page_size <= 2048 ? 3 : 4;

            if (ImGui::Combo("Page size", &page_index, page_sizes, 5))
            {
                b->page_size = 256 << page_index;
                changed = true;
            }

            changed |= ImGui::SliderInt("Vegetation", &b->crowd_memory, 0, 1024, b->crowd_memory > 0 ? "%d MB" : "Probes only");
            ImGui::SetItemTooltip("What the lightmaps of the terrains' vegetation may take. They're as dense as the others, or less if they wouldn't fit");
            changed |= ImGui::SliderInt("Samples", &b->samples, 8, 1024);
            ImGui::SetItemTooltip("Rays per texel : less noise, for the indirect light most of all");
            changed |= ImGui::SliderInt("Anti-aliasing samples", &b->aa_samples, 1, 256);
            ImGui::SetItemTooltip("How many of them, each from a random point of the texel, also look at the baked lights and the sun :\n"
                "what smooths the edges of their shadows");
            changed |= editor_draw_bake_effects(b);
            bool sun_shadows = b->sun_shadows != 0;

            if (ImGui::Checkbox("Static sun shadows", &sun_shadows))
            {
                b->sun_shadows = sun_shadows;
                changed = true;
            }

            ImGui::SetItemTooltip("The sun's shadows from the static geometry, baked : the shadow maps then only draw what moves "
                "(and alpha-tested foliage). Bake again after moving the sun");
            ImGui::EndDisabled();
            changed |= ImGui::SliderInt("Bounces", &b->bounces, 1, 6);
            ImGui::SeparatorText("Adaptive probe volume");
            changed |= ImGui::SliderFloat("Min spacing", &b->probe_spacing, 0.0f, 8.0f, "%.2f m");
            ImGui::SetItemTooltip("Between probes, where there's geometry. 0 : no probes");

            // Each density is three times coarser : the maximum is one of a few multiples of the minimum.
            char spacings[BAKE_MAX_PROBE_LEVELS][32];
            const char* spacing_names[BAKE_MAX_PROBE_LEVELS];
            editor_name_spacings(b->probe_spacing, spacings, spacing_names);
            int level = b->probe_levels - 1;

            if (ImGui::Combo("Max spacing", &level, spacing_names, BAKE_MAX_PROBE_LEVELS))
            {
                b->probe_levels = level + 1;
                changed = true;
            }

            ImGui::SetItemTooltip("Between probes, in the empty space far from any geometry");
            changed |= ImGui::SliderInt("Rays per probe", &b->probe_rays, 16, 1024);
            ImGui::TextDisabled("Where : Object > Adaptive Probe Volume. None in a scene : all of it.");
            ImGui::SeparatorText("Occlusion culling");
            changed |= ImGui::SliderFloat("Cell size", &b->culling_cell, 0.0f, 32.0f, "%.1f m");
            ImGui::SetItemTooltip("0 : no culling data");

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Audio"))
        {
            changed |= ImGui::SliderFloat("Master", &s->master_volume, 0.0f, 1.0f);
            changed |= ImGui::SliderFloat("Music", &s->music_volume, 0.0f, 1.0f);
            changed |= ImGui::SliderFloat("Sounds", &s->sound_volume, 0.0f, 1.0f);

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Scripts"))
        {
            changed |= editor_script_link_combo();
            ImGui::TextWrapped("How the standalone game has the project's scripts, the C and C++ sources of its Scripts folder.");

            if (ImGui::Button("Scripts panel..."))
            {
                *editor_panel_open(editor_draw_scripts_panel) = true;
            }

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Application"))
        {
            ImGui::InputText("Project name", editor_project.name, sizeof(editor_project.name));
            changed |= ImGui::IsItemDeactivatedAfterEdit();

            ImGui::InputText("Startup scene", s->startup_scene, sizeof(s->startup_scene));
            changed |= ImGui::IsItemDeactivatedAfterEdit();

            const char* dropped = editor_accept_asset(ASSET_SCENE);

            if (dropped)
            {
                SDL_snprintf(s->startup_scene, sizeof(s->startup_scene), "%s", dropped);
                changed = true;
            }

            ImGui::TextDisabled("%s", editor_project.root);

            ImGui::SeparatorText("The game's window");
            int window_size[2] = { s->window_width, s->window_height };
            ImGui::InputInt2("Size", window_size);

            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                s->window_width = SDL_clamp(window_size[0], 160, 16384);
                s->window_height = SDL_clamp(window_size[1], 90, 16384);
                changed = true;
            }

            bool fullscreen = s->fullscreen != 0;

            if (ImGui::Checkbox("Fullscreen", &fullscreen))
            {
                s->fullscreen = fullscreen;
                changed = true;
            }

            static const char* const graphics_apis[] = { "Automatic", "DirectX 12", "Vulkan" };
            changed |= ImGui::Combo("Graphics API", &s->graphics_api, graphics_apis, GRAPHICS_API_COUNT);
            ImGui::SetItemTooltip("On Windows. Automatic : DirectX 12, or Vulkan without it");
            ImGui::TextDisabled("For the standalone game : File > Build Game.");

            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    if (changed)
    {
        editor_apply_settings();
        editor_save_project();
    }

    ImGui::End();
}
