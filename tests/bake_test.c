// Tests of the lighting that's baked for what's there many times (BakeCrowd) : the same boxes, as as many objects and as a
// crowd, have to end up with the same light, and to give the same to the ground. Then saved, and read again.
//
// On the processor. With "raytracing" or "compute" : on the graphics card, which takes a window.
//
// What's wrong is printed, and the program returns 1.

#include <SDL3/SDL.h>
#include <stdio.h>

#include "bake/bake.h"
#include "renderer/render3d/half_float.h"
#include "renderer/renderer.h"
#include "platforms/platforms_window.h"

#define BOXES 24
#define GROUND 20.0f  // meters, from its middle to its sides
#define GROUND_KEY 1000
#define TOLERANCE 0.06f // noise, and texels that aren't at the same places

static int failures;
static int checks;
static float worst;

#define CHECK(condition, ...) \
    do \
    { \
        checks++; \
        if (!(condition) && ++failures <= 20) \
        { \
            printf("FAILED, line %d : ", __LINE__); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

static MeshVertex box_vertices[24];
static uint32_t box_indices[36];
static int box_charts[24];
static MeshVertex ground_vertices[4];
static const uint32_t ground_indices[6] = { 0, 1, 2, 0, 2, 3 };
static const int ground_charts[4];

static void set_vertex(MeshVertex* v, const float p[3], const float n[3], const float color[3])
{
    SDL_zerop(v);
    v->x = p[0];
    v->y = p[1];
    v->z = p[2];
    v->nx = n[0];
    v->ny = n[1];
    v->nz = n[2];
    v->r = color[0];
    v->g = color[1];
    v->b = color[2];
    v->a = 1.0f;
}

// One meter wide, standing on the origin.
static void make_meshes(void)
{
    static const float red[3] = { 0.8f, 0.3f, 0.2f };
    static const float gray[3] = { 0.5f, 0.5f, 0.5f };

    for (int f = 0; f < 6; f++)
    {
        int axis = f / 2;
        float side = f % 2 ? 1.0f : -1.0f;
        float n[3] = { 0.0f, 0.0f, 0.0f };
        n[axis] = side;

        for (int k = 0; k < 4; k++)
        {
            float u = k == 1 || k == 2 ? 0.5f : -0.5f;
            float v = k >= 2 ? 0.5f : -0.5f;
            float p[3];
            p[axis] = side * 0.5f;
            p[(axis + 1) % 3] = u * side;
            p[(axis + 2) % 3] = v;
            p[1] += 0.5f;
            set_vertex(&box_vertices[f * 4 + k], p, n, red);
            box_charts[f * 4 + k] = f;
        }

        for (int k = 0; k < 6; k++)
        {
            box_indices[f * 6 + k] = (uint32_t)f * 4 + ground_indices[k];
        }
    }

    static const float up[3] = { 0.0f, 1.0f, 0.0f };
    const float corners[4][3] = { { -GROUND, 0.0f, -GROUND }, { -GROUND, 0.0f, GROUND }, { GROUND, 0.0f, GROUND }, { GROUND, 0.0f, -GROUND } };

    for (int k = 0; k < 4; k++)
    {
        set_vertex(&ground_vertices[k], corners[k], up, gray);
    }
}

static BakeMesh box_mesh(void)
{
    BakeMesh mesh;
    SDL_zero(mesh);
    mesh.vertices = box_vertices;
    mesh.vertex_count = 24;
    mesh.indices = box_indices;
    mesh.index_count = 36;
    mesh.vertex_charts = box_charts;
    mesh.albedo[0] = mesh.albedo[1] = mesh.albedo[2] = 1.0f;
    mesh.occludes = 1;
    return mesh;
}

static BakeResult* bake(const BakeMesh* meshes, int mesh_count, const BakeCrowd* crowds, int crowd_count, BakeDevice device, int memory)
{
    BakeSettings settings;
    bake_default_settings(&settings);
    settings.texels_per_meter = 4.0f;
    settings.page_size = 256;
    settings.samples = 256;
    settings.aa_samples = 64;
    settings.bounces = 2;
    settings.probe_spacing = 4.0f;
    settings.probe_rays = 64;
    settings.probe_levels = 1;
    settings.culling_cell = 0.0f;
    settings.sharpness_enabled = settings.grain_enabled = 0;
    settings.device = device;
    settings.crowd_memory = memory;
    settings.sky_intensity = 1.0f;

    for (int c = 0; c < 3; c++)
    {
        settings.sky_sh[0][c] = 0.5f / 0.282095f;
        settings.sky_sh[1][c] = 0.3f / 0.488603f; // more from above
    }

    BakeLight lights[2];
    SDL_zeroa(lights);
    lights[0].type = BAKE_LIGHT_DIRECTIONAL;
    lights[0].direction[0] = 0.5f;
    lights[0].direction[1] = -1.0f;
    lights[0].direction[2] = 0.3f;
    lights[0].color[0] = lights[0].color[1] = lights[0].color[2] = 3.0f;
    lights[0].static_shadows = 1;
    lights[0].angular_radius = 0.02f;
    lights[1].type = BAKE_LIGHT_POINT;
    lights[1].position[1] = 4.0f;
    lights[1].range = 30.0f;
    lights[1].color[2] = 60.0f;
    lights[1].baked = 1;

    BakeJob* job = bake_start(meshes, mesh_count, crowds, crowd_count, lights, 2, NULL, 0, &settings);

    while (!bake_done(job))
    {
        bake_update(job);
        SDL_Delay(1);
    }

    CHECK(device == BAKE_DEVICE_AUTO || bake_device(job) == device, "baked with device %d instead of %d", bake_device(job), device);
    return bake_finish(job);
}

// The average of a rectangle of texels, in a page.
static void average(const BakeResult* result, int page, const float lo[2], const float hi[2], float out[4])
{
    const uint16_t* pixels = bake_page_pixels(result, page);
    int size = bake_page_size(result);
    int count = 0;
    SDL_memset(out, 0, sizeof(float) * 4);

    for (int y = (int)lo[1]; y <= (int)hi[1]; y++)
    {
        for (int x = (int)lo[0]; x <= (int)hi[0]; x++)
        {
            for (int c = 0; c < 4; c++)
            {
                out[c] += half_to_float(pixels[((size_t)y * (size_t)size + (size_t)x) * 4 + (size_t)c]);
            }

            count++;
        }
    }

    for (int c = 0; c < 4; c++)
    {
        out[c] /= (float)count;
    }
}

static void face_light(const BakeResult* result, int page, const float* uvs, float scale, const float corner[2], int face, float out[4])
{
    float lo[2] = { 1e30f, 1e30f };
    float hi[2] = { -1e30f, -1e30f };

    for (int k = 0; k < 4; k++)
    {
        for (int a = 0; a < 2; a++)
        {
            float at = uvs[(face * 4 + k) * 2 + a] * scale + corner[a];
            lo[a] = SDL_min(lo[a], at);
            hi[a] = SDL_max(hi[a], at);
        }
    }

    average(result, page, lo, hi, out);
}

static void compare(const float a[4], const float b[4], const char* what, int index, int face)
{
    for (int c = 0; c < 4; c++)
    {
        float difference = SDL_fabsf(a[c] - b[c]);
        worst = SDL_max(worst, difference);
        CHECK(difference <= TOLERANCE, "%s %d, face %d, channel %d : %.3f as objects, %.3f as a crowd", what, index, face, c, a[c], b[c]);
    }
}

static void check_crowd(const BakeResult* objects, const BakeResult* result)
{
    const BakeCrowdGroup* group = bake_find_crowd_group(result, 77);
    CHECK(bake_crowd_count(result) >= 1 && group && group->count == BOXES - 10 && group->first == 10, "the second group isn't there");
    CHECK(!bake_find_crowd_group(result, 78), "a group that was never baked is there");
    const BakeCrowdLightmaps* crowd = bake_crowd(result, 0);
    CHECK(crowd->uvs && crowd->lights && crowd->count == BOXES && crowd->vertex_count == 24 && crowd->key == 4321, "no lightmaps");

    for (int i = 0; i < BOXES && crowd->uvs; i++)
    {
        const float none[2] = { 0.0f, 0.0f };
        const float corner[2] = { crowd->lights[i].x, crowd->lights[i].y };
        const float* uvs;
        const int* pages;
        int part_count;
        int id = bake_find_object(objects, (uint32_t)i + 1);
        CHECK(crowd->lights[i].page != BAKE_NO_PAGE, "box %d has no page", i);

        if (!bake_object_lightmap(objects, id, 24, &uvs, &pages, &part_count) || crowd->lights[i].page == BAKE_NO_PAGE)
        {
            continue;
        }

        float up[4] = { 0 };

        for (int face = 0; face < 6; face++)
        {
            float a[4], b[4];
            face_light(objects, pages[0], uvs, (float)bake_page_size(objects), none, face, a);
            face_light(result, crowd->lights[i].page, crowd->uvs, 1.0f, corner, face, b);

            // But for the one that's on the ground.
            if (face != 2)
            {
                compare(a, b, "box", i, face);
            }

            if (face == 3)
            {
                SDL_memcpy(up, b, sizeof(up));
            }
        }

        for (int c = 0; c < 3; c++)
        {
            float from_afar = half_to_float(crowd->lights[i].up[c]);
            CHECK(SDL_fabsf(from_afar - up[c]) < 0.25f * up[c] + 0.1f, "box %d, from above, channel %d : %.3f from afar, %.3f up close", i, c, from_afar, up[c]);
        }
    }
}

static void check_ground(const BakeResult* objects, const BakeResult* result, const float (*places)[12])
{
    const float* uvs[2];
    const int* pages[2];
    int part_count;
    const BakeResult* results[2] = { objects, result };
    int found = 1;

    for (int r = 0; r < 2; r++)
    {
        found &= bake_object_lightmap(results[r], bake_find_object(results[r], GROUND_KEY), 4, &uvs[r], &pages[r], &part_count);
    }

    CHECK(found, "the ground has no lightmap");

    // Around each box.
    for (int i = 0; i < BOXES && found; i++)
    {
        float light[2][4];

        for (int r = 0; r < 2; r++)
        {
            float size = (float)bake_page_size(results[r]);
            float lo[2], hi[2];

            for (int a = 0; a < 2; a++)
            {
                // Corners 0, 1 and 3 : along Z, then X.
                float z = (places[i][11] + GROUND) / (2.0f * GROUND);
                float x = (places[i][3] + GROUND) / (2.0f * GROUND);
                float at = (uvs[r][a] + (uvs[r][2 + a] - uvs[r][a]) * z + (uvs[r][6 + a] - uvs[r][a]) * x) * size;
                lo[a] = SDL_clamp(at - 5.0f, 0.0f, size - 1.0f);
                hi[a] = SDL_clamp(at + 5.0f, 0.0f, size - 1.0f);
            }

            average(results[r], pages[r][0], lo, hi, light[r]);
        }

        compare(light[0], light[1], "ground", i, 0);
    }
}

int main(int argc, char** argv)
{
    BakeDevice device = argc > 1 && SDL_strcmp(argv[1], "raytracing") == 0 ? BAKE_DEVICE_RAYTRACING :
        argc > 1 && SDL_strcmp(argv[1], "compute") == 0 ? BAKE_DEVICE_COMPUTE : BAKE_DEVICE_CPU;

    if (device != BAKE_DEVICE_CPU)
    {
        create_window("Bake test", 320, 240);
        renderer_ask_backend();

        if (!create_renderer(get_window()))
        {
            printf("No renderer.\n");
            return 1;
        }
    }

    make_meshes();
    float places[BOXES][12];
    BakeMesh meshes[BOXES + 1];
    SDL_zeroa(meshes);
    BakeMesh* ground = &meshes[BOXES];
    *ground = box_mesh();
    ground->key = GROUND_KEY;
    ground->vertices = ground_vertices;
    ground->vertex_count = 4;
    ground->indices = ground_indices;
    ground->index_count = 6;
    ground->vertex_charts = ground_charts;
    ground->model[0] = ground->model[5] = ground->model[10] = ground->model[15] = 1.0f;

    for (int i = 0; i < BOXES; i++)
    {
        float scale = 1.0f + 0.15f * (float)(i % 7);
        float turn = (float)i * 0.7f;
        float s = SDL_sinf(turn) * scale;
        float c = SDL_cosf(turn) * scale;
        const float m[12] = { c, 0.0f, s, (float)(i % 6) * 2.6f - 6.5f, 0.0f, scale, 0.0f, 0.0f, -s, 0.0f, c, (float)(i / 6) * 3.1f - 4.0f };
        SDL_memcpy(places[i], m, sizeof(m));
        meshes[i] = box_mesh();
        meshes[i].key = (uint32_t)i + 1;
        SDL_memcpy(meshes[i].model, m, sizeof(m));
        meshes[i].model[15] = 1.0f;
    }

    const BakeCrowdGroup groups[2] = { { 99, 0, 0, 10 }, { 77, 0, 10, BOXES - 10 } };
    BakeCrowd crowd;
    SDL_zero(crowd);
    crowd.mesh = box_mesh();
    crowd.mesh.key = 4321;
    crowd.places = places;
    crowd.count = BOXES;
    crowd.lightmapped = 1;
    crowd.groups = groups;
    crowd.group_count = 2;

    BakeResult* objects = bake(meshes, BOXES + 1, NULL, 0, device, 64);
    BakeResult* result = bake(ground, 1, &crowd, 1, device, 64);
    check_crowd(objects, result);
    check_ground(objects, result, places);
    printf("%d pages, worst difference %.3f\n", bake_page_count(result), worst);

    // As it was, once saved.
    CHECK(bake_save(result, "bake_test.bake"), "can't be saved");
    BakeResult* loaded = bake_load("bake_test.bake");
    CHECK(loaded != NULL, "can't be read");

    if (loaded)
    {
        check_crowd(objects, loaded);
        bake_free(loaded);
    }

    SDL_RemovePath("bake_test.bake");
    bake_free(result);

    // No room for them, or none wanted : their shadows are on the ground all the same.
    result = bake(ground, 1, &crowd, 1, device, 0);
    CHECK(bake_crowd(result, 0)->uvs == NULL && bake_find_crowd_group(result, 77), "lightmaps without any memory");
    check_ground(objects, result, places);
    bake_free(result);

    // Leaves let light through, whatever their way : darker under them than without, lighter than under a roof.
    BakePart part = { 0, 6, 1, 0, 0.5f };
    float above[1][12] = { { 0.2f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.5f, 0.0f, 0.0f, -0.2f, 0.0f } }; // 8 m wide, turned down
    const BakeCrowdGroup alone = { 5, 0, 0, 1 };
    crowd.mesh = *ground;
    crowd.mesh.parts = &part;
    crowd.mesh.part_count = 1;
    crowd.places = above;
    crowd.count = 1;
    crowd.groups = &alone;
    crowd.group_count = 1;
    float light[3];

    for (int i = 0; i < 3; i++)
    {
        const float* uvs;
        const int* pages;
        int part_count;
        float middle[4];
        part.see_through = i == 1 ? 0.5f : 0.0f;
        result = bake(ground, 1, &crowd, i > 0, device, 64);
        bake_object_lightmap(result, 0, 4, &uvs, &pages, &part_count);
        float size = (float)bake_page_size(result) * 0.5f;
        float at[2] = { (uvs[0] + uvs[4]) * size, (uvs[1] + uvs[5]) * size };
        float lo[2] = { at[0] - 4.0f, at[1] - 4.0f };
        float hi[2] = { at[0] + 4.0f, at[1] + 4.0f };
        average(result, pages[0], lo, hi, middle);
        light[i] = middle[0];
        bake_free(result);
    }

    printf("The sky's light : %.3f in the open, %.3f under leaves, %.3f under a roof\n", light[0], light[1], light[2]);
    CHECK(light[0] > light[1] * 1.15f && light[1] > light[2] * 1.15f, "leaves don't let half of it through");
    bake_free(objects);

    if (device != BAKE_DEVICE_CPU)
    {
        wait_renderer_idle();
        destroy_renderer();
        destroy_window();
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures > 0;
}
