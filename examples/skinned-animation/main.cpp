// Skeletal animation (animation/animation.h) : a crowd of one animated character, each playing its own clips. The
// poses are computed on every CPU core ; the meshes are deformed there too, or on the GPU, to compare.
// Drag with the right mouse button to look around, scroll to zoom.

#include <stdio.h>

#include <SDL3/SDL.h>

#include "imgui/pireneus_imgui.h"

#include "animation/animation.h"
#include "jobs/jobs.h"
#include "math/math3d.h"
#include "model/model.h"
#include "platforms/platforms_window.h"
#include "render/environment_build.h"
#include "renderer/render3d/render3d.h"
#include "renderer/renderer.h"
#include "example.h"

#define CHARACTER_PATH "resources/3D-test/Character.glb"
#define MAX_CHARACTERS 800      // 5 draws each, out of render3d's 4095
#define CROWD_SPACING 1.5f      // meters between neighbors
#define GROUND_SIZE 200.0f
#define FADE 0.3f               // seconds, from a clip to the next

// What a character does. The clips move on the spot : it's up to the speed to match their steps.
typedef struct
{
    const char* clip;
    float speed; // m/s
} Motion;

static const Motion motions[] = { { "Idle", 0.0f }, { "Walk", 1.5f }, { "Run", 3.8f }, { "Wave", 0.0f } };
#define MOTION_COUNT ((int)SDL_arraysize(motions))

// Characters go around the middle of the crowd, each on its own circle.
typedef struct
{
    int ring;
    float radius;
    float angle;
    float direction; // 1 or -1
    float speed;     // m/s, follows its motion's
    int motion;
} Character;

static ModelData model;
static Mesh* mesh;
static Mesh* ground;
static GpuBuffer* skins_buffer;
static Environment environment;

static Character characters[MAX_CHARACTERS];
static Animator* animators[MAX_CHARACTERS];
static Render3DSkin skins[MAX_CHARACTERS];

static int character_count;
static int chosen_motion;   // MOTION_COUNT : one per circle
static int skinning;        // Render3DSkinning
static int pipeline;        // Render3DPipeline
static int thread_limit;    // 0 : every core
static float playback_speed;
static float poses_ms;

static float camera_yaw;
static float camera_pitch;
static float camera_distance;
static Uint64 last_ticks;

static void apply_settings(void)
{
    Render3DQuality quality;
    Render3DLook look;
    render3d_default_quality(&quality);
    render3d_default_look(&look);
    quality.skinning = skinning;
    quality.shadow_distance = 60.0f;

    render3d_set_pipeline((Render3DPipeline)pipeline);
    render3d_set_settings(&quality, &look);
}

static int motion_of(int index)
{
    return chosen_motion < MOTION_COUNT ? chosen_motion : characters[index].ring % MOTION_COUNT;
}

static void play(int index, float fade)
{
    Character* character = &characters[index];
    character->motion = motion_of(index);
    animator_play(animators[index], anim_rig_find_clip(model.rig, motions[character->motion].clip), 1, fade);
}

// Rings around the middle, one more character every CROWD_SPACING along each.
static void place_crowd(void)
{
    int ring = 0;
    int in_ring = 0;
    int ring_size = 1;

    for (int i = 0; i < MAX_CHARACTERS; i++)
    {
        Character* character = &characters[i];
        character->ring = ring;
        character->radius = (float)ring * CROWD_SPACING;
        character->angle = 2.0f * SDL_PI_F * (float)in_ring / (float)ring_size;
        character->direction = ring % 2 ? 1.0f : -1.0f;
        character->speed = motions[motion_of(i)].speed;

        if (++in_ring == ring_size)
        {
            ring++;
            in_ring = 0;
            ring_size = (int)(2.0f * SDL_PI_F * (float)ring);
        }
    }
}

static Mat4 character_matrix(const Character* character)
{
    // Facing +Z in the file : turned along its circle.
    float heading = character->angle + (character->direction > 0.0f ? 0.0f : SDL_PI_F);
    float s = SDL_sinf(heading);
    float c = SDL_cosf(heading);

    Mat4 matrix = mat4_identity();
    matrix.m[0] = c;
    matrix.m[2] = -s;
    matrix.m[8] = s;
    matrix.m[10] = c;
    matrix.m[3] = SDL_cosf(character->angle) * character->radius;
    matrix.m[11] = SDL_sinf(character->angle) * character->radius;
    return matrix;
}

static void draw_panel(void)
{
    ImGui::SetNextWindowPos(ImVec2(10.0f, 10.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin("Animation", NULL, ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushItemWidth(180.0f);

    ImGui::SliderInt("Characters", &character_count, 1, MAX_CHARACTERS, "%d", ImGuiSliderFlags_AlwaysClamp);

    if (ImGui::BeginCombo("Clip", chosen_motion < MOTION_COUNT ? motions[chosen_motion].clip : "Mixed"))
    {
        for (int i = 0; i <= MOTION_COUNT; i++)
        {
            if (ImGui::Selectable(i < MOTION_COUNT ? motions[i].clip : "Mixed", i == chosen_motion))
            {
                chosen_motion = i;

                for (int c = 0; c < MAX_CHARACTERS; c++)
                {
                    play(c, FADE);
                }
            }
        }

        ImGui::EndCombo();
    }

    ImGui::SliderFloat("Speed", &playback_speed, 0.0f, 2.0f, "%.2f");

    ImGui::SeparatorText("Skinning");
    bool changed = ImGui::RadioButton("Auto", &skinning, RENDER3D_SKINNING_AUTO);
    ImGui::SameLine();
    changed |= ImGui::RadioButton("CPU", &skinning, RENDER3D_SKINNING_CPU);
    ImGui::SameLine();
    ImGui::BeginDisabled(!render3d_gpu_skinning_supported());
    changed |= ImGui::RadioButton("GPU", &skinning, RENDER3D_SKINNING_GPU);
    ImGui::EndDisabled();

    if (ImGui::SliderInt("CPU threads", &thread_limit, 0, SDL_GetNumLogicalCPUCores(), thread_limit ? "%d" : "All"))
    {
        jobs_set_thread_limit(thread_limit);
    }

    ImGui::SeparatorText("Rendering");
    changed |= ImGui::RadioButton("Forward+", &pipeline, RENDER3D_FORWARD_PLUS);
    ImGui::SameLine();
    changed |= ImGui::RadioButton("Deferred+", &pipeline, RENDER3D_DEFERRED_PLUS);

    if (changed)
    {
        apply_settings();
    }

    Render3DStats stats;
    RendererStats renderer_stats;
    render3d_get_stats(&stats);
    renderer_get_stats(&renderer_stats);

    ImGui::SeparatorText("Timings");
    ImGui::Text("%s, %.0f FPS", renderer_stats.backend, ImGui::GetIO().Framerate);
    ImGui::Text("Poses : %.3f ms on %d threads", poses_ms, jobs_thread_count());
    ImGui::Text("Skinning : %d vertices on the %s", stats.skinned_vertices, stats.skinned_on_gpu ? "GPU" : "CPU");
    ImGui::Text("Its CPU time : %.3f ms", stats.skinning_cpu_ms);
    ImGui::Text("GPU frame : %.2f ms", renderer_stats.gpu_frame_ms);

    ImGui::PopItemWidth();
    ImGui::End();
}

static void update(void)
{
    Uint64 now = SDL_GetTicks();
    float delta_time = SDL_min((float)(now - last_ticks) / 1000.0f, 0.1f);
    last_ticks = now;

    draw_panel();

    ImGuiIO& io = ImGui::GetIO();

    if (!io.WantCaptureMouse)
    {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
        {
            camera_yaw += io.MouseDelta.x * 0.005f;
            camera_pitch = SDL_clamp(camera_pitch + io.MouseDelta.y * 0.005f, 0.03f, 1.5f);
        }

        camera_distance = SDL_clamp(camera_distance * (1.0f - io.MouseWheel * 0.1f), 1.5f, 80.0f);
    }

    for (int i = 0; i < character_count; i++)
    {
        Character* character = &characters[i];

        // Reaching the clip's speed while it fades in.
        character->speed += (motions[character->motion].speed - character->speed) * SDL_min(delta_time * playback_speed / FADE, 1.0f);

        if (character->radius > 0.0f)
        {
            character->angle += character->direction * character->speed * playback_speed * delta_time / character->radius;
        }

        animator_set_speed(animators[i], playback_speed);
    }

    Uint64 start = SDL_GetPerformanceCounter();
    animators_update(animators, character_count, delta_time);
    poses_ms = (float)((double)(SDL_GetPerformanceCounter() - start) * 1000.0 / (double)SDL_GetPerformanceFrequency());
}

static void render(void)
{
    int width = 0;
    int height = 0;
    get_window_size(&width, &height);

    if (width <= 0 || height <= 0)
    {
        return;
    }

    Vec3 target = vec3(0.0f, 0.9f, 0.0f);

    Render3DCamera camera = {};
    camera.eye = vec3_add(target, vec3_scale(vec3(SDL_cosf(camera_pitch) * SDL_cosf(camera_yaw), SDL_sinf(camera_pitch),
        SDL_cosf(camera_pitch) * SDL_sinf(camera_yaw)), camera_distance));
    camera.near_plane = 0.1f;
    camera.far_plane = 500.0f;
    camera.view = mat4_look_at(camera.eye, target, vec3(0.0f, 1.0f, 0.0f));
    camera.projection = mat4_perspective(50.0f * SDL_PI_F / 180.0f, (float)width / (float)height, camera.near_plane, camera.far_plane);

    render3d_begin(&camera);

    Mat4 identity = mat4_identity();
    PbrMaterial ground_material;
    render3d_default_material(&ground_material);
    ground_material.base_color[0] = 0.32f;
    ground_material.base_color[1] = 0.36f;
    ground_material.base_color[2] = 0.28f;
    ground_material.roughness = 0.95f;
    render3d_add(ground, 0, 6, identity.m, NULL, &ground_material, NULL);

    PbrMaterial materials[16];
    int material_count = SDL_min(model.material_count, (int)SDL_arraysize(materials));

    for (int i = 0; i < material_count; i++)
    {
        const ModelMaterial* source = &model.materials[i];
        render3d_default_material(&materials[i]);
        SDL_memcpy(materials[i].base_color, source->base_color, sizeof(materials[i].base_color));
        materials[i].metallic = source->metallic;
        materials[i].roughness = source->roughness;
        materials[i].ignore_vertex_color = 1;
    }

    for (int i = 0; i < character_count; i++)
    {
        Render3DSkin* skin = &skins[i];
        skin->vertices = model.vertices;
        skin->skins = model.skins;
        skin->vertex_count = model.vertex_count;
        skin->skins_buffer = skins_buffer;
        skin->joints = animator_joint_matrices(animators[i]);
        skin->joint_count = model.rig->joint_count;
        skin->revision = animator_revision(animators[i]);
        SDL_memcpy(skin->bounds, animator_bounds(animators[i]), sizeof(skin->bounds));

        Render3DDrawOptions options = {};
        options.skin = skin;
        Mat4 matrix = character_matrix(&characters[i]);

        for (int s = 0; s < model.submesh_count; s++)
        {
            const ModelSubmesh* submesh = &model.submeshes[s];
            render3d_add(mesh, submesh->first_index, submesh->index_count, matrix.m, submesh->bounds,
                &materials[SDL_min(submesh->material, material_count - 1)], &options);
        }
    }

    render3d_render(width, height);
    render3d_present();
}

static void shutdown_example(void)
{
    render3d_destroy();
    environment_destroy(&environment);

    for (int i = 0; i < MAX_CHARACTERS; i++)
    {
        animator_destroy(animators[i]);
        animators[i] = NULL;
    }

    gpu_destroy_buffer(skins_buffer);
    skins_buffer = NULL;
    destroy_mesh(mesh);
    destroy_mesh(ground);
    mesh = NULL;
    ground = NULL;
    model_free(&model);
    jobs_set_thread_limit(0);
}

static Mesh* create_ground(void)
{
    MeshVertex vertices[4] = {};
    const uint32_t indices[6] = { 0, 2, 1, 1, 2, 3 };

    for (int i = 0; i < 4; i++)
    {
        vertices[i].x = (i & 1) ? GROUND_SIZE : -GROUND_SIZE;
        vertices[i].z = (i & 2) ? GROUND_SIZE : -GROUND_SIZE;
        vertices[i].ny = 1.0f;
        vertices[i].r = vertices[i].g = vertices[i].b = vertices[i].a = 1.0f;
        vertices[i].tx = vertices[i].tw = 1.0f;
    }

    return create_mesh(vertices, 4, indices, 6);
}

static int init(void)
{
    if (!model_load(CHARACTER_PATH, &model))
    {
        printf("Failed to load the animated character.\n");
        return 0;
    }

    if (!model.rig)
    {
        printf("'%s' has no animation.\n", CHARACTER_PATH);
        model_free(&model);
        return 0;
    }

    if (!render3d_create())
    {
        model_free(&model);
        return 0;
    }

    const float sun[3] = { -0.45f, 0.62f, 0.35f };
    mesh = create_mesh(model.vertices, model.vertex_count, model.indices, model.index_count);
    ground = create_ground();
    skins_buffer = gpu_create_buffer(model.skins, sizeof(VertexSkin) * (size_t)model.vertex_count);

    if (!mesh || !ground || !environment_create_procedural(sun, &environment))
    {
        shutdown_example();
        return 0;
    }

    render3d_set_environment(&environment, environment.sun_direction, environment.sun_color);

    character_count = 100;
    chosen_motion = MOTION_COUNT;
    skinning = RENDER3D_SKINNING_AUTO;
    pipeline = RENDER3D_FORWARD_PLUS;
    thread_limit = 0;
    playback_speed = 1.0f;
    camera_yaw = 0.9f;
    camera_pitch = 0.35f;
    camera_distance = 14.0f;
    last_ticks = SDL_GetTicks();
    place_crowd();

    for (int i = 0; i < MAX_CHARACTERS; i++)
    {
        animators[i] = animator_create(model.rig);
        play(i, 0.0f);

        // Not all in step.
        int clip = animator_clip(animators[i]);
        animator_set_time(animators[i], clip >= 0 ? model.rig->clips[clip].duration * SDL_fmodf((float)i * 0.618f, 1.0f) : 0.0f);
    }

    apply_settings();
    return 1;
}

extern "C" const Example example_skinned_animation = {
    "skinned-animation", "Skeletal Animation",
    "A crowd of animated characters : poses on every CPU core, meshes deformed on the CPU or the GPU.",
    init, update, render, shutdown_example
};
