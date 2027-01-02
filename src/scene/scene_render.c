#include "scene/scene_render.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "assets/assets.h"
#include "renderer/render2d/render2d.h"
#include "scene/scene_animation.h"
#include "scene/scene_lighting.h"
#include "scene/scene_terrain.h"
#include "scene/scene_tilemap.h"

#define GI_DISTANCE 40.0f // meters : realtime GI's reach in a partitioned scene, where the whole of it isn't known

// A part of an object, ready for render3d_add().
typedef struct
{
    Mesh* mesh;
    int first_index;
    int index_count;
    int object;
    int animated;
    int visibility;          // scene_lighting_visible()'s ; -1 : always visible
    int left_out;            // of this frame
    float bounds[6];
    PbrMaterial material;
    Render3DDrawOptions options;
} Draw;

typedef struct
{
    int object;
    Texture* texture;
    int width;
    int height;
    float uv[4];
    const TiledMap* map;     // NULL : a sprite
} Draw2D;

typedef struct
{
    int object;
    const Terrain* terrain;
} TerrainDraw;

static const Scene* scene;
static const ProjectSettings* settings;
static SceneView view;
static int built;

static Draw* draws;
static int draw_count;
static int draw_capacity;
static Draw2D draws_2d[SCENE_MAX_OBJECTS];
static int draw_2d_count;
static TerrainDraw terrains[SCENE_MAX_OBJECTS];
static int terrain_count;
static Render3DLight lights[SCENE_MAX_OBJECTS];
static int light_objects[SCENE_MAX_OBJECTS];
static int light_count;
static Mat4 matrices[SCENE_MAX_OBJECTS]; // from `matrices_origin`
static WorldPos matrices_origin;

// What's looked up again by the next prepare().
static uint8_t is_touched[SCENE_MAX_OBJECTS];
static int touched[SCENE_MAX_OBJECTS];
static int touched_count;

// The objects to compute the matrix of, every frame : among those drawn, the ones that aren't static.
static uint8_t is_drawn[SCENE_MAX_OBJECTS];
static int moving[SCENE_MAX_OBJECTS];
static int moving_count;
static int drawn_end; // nothing is drawn of the objects from there

static const Environment* environment;
static float sun_direction[3];
static float sun_color[3];
static int hidden_layers_object = -1;
static uint32_t hidden_layers;

// --- What there is to draw --------------------------------------------------------------------------

static void find_environment(void)
{
    const float sun[3] = {
        SDL_cosf(scene->sun_pitch) * SDL_sinf(scene->sun_yaw),
        SDL_sinf(scene->sun_pitch),
        SDL_cosf(scene->sun_pitch) * SDL_cosf(scene->sun_yaw)
    };

    environment = scene->skybox[0] ? assets_environment(scene->skybox) : NULL;

    if (!environment)
    {
        environment = assets_sky(sun);
    }

    if (!environment)
    {
        return;
    }

    int from_environment = environment->has_sun && (scene->use_environment_sun || !scene->skybox[0]);

    for (int c = 0; c < 3; c++)
    {
        sun_direction[c] = from_environment ? environment->sun_direction[c] : sun[c];
        sun_color[c] = (from_environment ? environment->sun_color[c] : environment->average_luminance * 12.0f) * scene->sun_intensity;
    }
}

// An object's own values in place of its material's.
static void override_values(const SceneObject* object, PbrMaterial* out)
{
    SDL_memcpy(out->base_color, object->base_color, sizeof(out->base_color));
    SDL_memcpy(out->emissive, object->emissive, sizeof(out->emissive));
    out->metallic = object->metallic;
    out->roughness = object->roughness;
    out->normal_texture = assets_texture(object->normal_texture, 0);
    out->metallic_roughness_texture = assets_texture(object->metallic_roughness_texture, 0);
}

static void model_material(const SceneObject* object, const PbrMaterial* source, PbrMaterial* out)
{
    *out = *source;

    if (!object->override_material)
    {
        return;
    }

    if (object->material[0])
    {
        // Missing : the model's own.
        if (assets_material(object->material))
        {
            assets_surface(object->material, out);
        }

        return;
    }

    override_values(object, out);
    out->uv_scale[0] = object->uv_scale[0];
    out->uv_scale[1] = object->uv_scale[1];
    out->ignore_vertex_color = 1;
    out->base_color_texture = assets_texture(object->albedo_texture, 1);
}

// A level mesh's surface : its material's (or the object's, if it overrides it : a material asset, or values, keeping
// the face's texture unless they have their own).
static void level_material(const SceneObject* object, const LevelMeshPart* part, PbrMaterial* out)
{
    assets_surface(part->material, out);

    if (!object->override_material)
    {
        return;
    }

    if (object->material[0])
    {
        // Tool materials still show as such in the editor.
        if (!part->tool && assets_material(object->material))
        {
            assets_surface(object->material, out);
        }

        return;
    }

    override_values(object, out);

    if (object->albedo_texture[0])
    {
        out->base_color_texture = assets_texture(object->albedo_texture, 1);
    }
}

static Draw* add_draw(int object, Mesh* mesh, int first_index, int index_count, const float bounds[6])
{
    if (draw_count == draw_capacity)
    {
        int capacity = SDL_max(256, draw_capacity * 2);
        Draw* grown = SDL_realloc(draws, sizeof(Draw) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        draws = grown;
        draw_capacity = capacity;
    }

    Draw* draw = &draws[draw_count++];
    draw->mesh = mesh;
    draw->first_index = first_index;
    draw->index_count = index_count;
    draw->object = object;
    draw->animated = scene->objects[object].animation[0] != '\0';
    SDL_memcpy(draw->bounds, bounds, sizeof(draw->bounds));
    return draw;
}

static void add_level_mesh(int index, int with_tools)
{
    const SceneObject* object = &scene->objects[index];
    const LevelMesh* level = assets_level_mesh(object->mesh);

    for (int p = 0; level && level->mesh && p < level->part_count; p++)
    {
        const LevelMeshPart* part = &level->parts[p];
        Draw* draw = !part->tool || with_tools ? add_draw(index, level->mesh, part->first_index, part->index_count, level->bounds) : NULL;

        if (draw)
        {
            level_material(object, part, &draw->material);
            draw->visibility = scene_lighting_options(object, level->vertex_count, 0, draw->material.alpha_cutoff > 0.0f, &draw->options);
        }
    }
}

static void add_model(int index)
{
    const SceneObject* object = &scene->objects[index];
    const ModelAsset* model = assets_model(object->model);

    for (int s = 0; model && s < model->submesh_count; s++)
    {
        const ModelSubmesh* submesh = &model->submeshes[s];
        Draw* draw = add_draw(index, model->mesh, submesh->first_index, submesh->index_count, submesh->bounds); // culled one by one

        if (draw)
        {
            model_material(object, &model->materials[submesh->material], &draw->material);
            draw->visibility = scene_lighting_options(object, model->vertex_count, s, draw->material.alpha_cutoff > 0.0f, &draw->options);
        }
    }
}

static void add_light(int index)
{
    const SceneObject* object = &scene->objects[index];
    Render3DLight* light = &lights[light_count];
    light_objects[light_count++] = index;

    render3d_default_light(light);
    light->type = object->light_type == SCENE_LIGHT_SPOT ? RENDER3D_LIGHT_SPOT : RENDER3D_LIGHT_POINT;
    SDL_memcpy(light->color, object->light_color, sizeof(light->color));
    light->intensity = object->light_intensity;
    light->range = object->light_range;
    light->spot_angle = object->light_spot_angle;
    light->spot_softness = object->light_spot_softness;
    light->cast_shadows = object->light_shadows;
    light->id = (uint32_t)index;
}

static void add_tilemap(int index)
{
    const SceneObject* object = &scene->objects[index];
    const TiledMap* map = assets_tilemap(object->tilemap);

    if (map)
    {
        char tileset[SCENE_PATH_SIZE * 2];
        Draw2D* draw = &draws_2d[draw_2d_count++];
        scene_tilemap_tileset_path(object->tilemap, map, tileset, sizeof(tileset));
        draw->object = index;
        draw->map = map;
        draw->texture = assets_sprite(tileset, &draw->width, &draw->height);
    }
}

static void add_sprite(int index)
{
    const SceneObject* object = &scene->objects[index];
    const float* region = object->sprite_region;
    Draw2D* draw = &draws_2d[draw_2d_count++];

    SDL_zerop(draw);
    draw->object = index;
    draw->width = draw->height = 1;
    draw->texture = object->sprite[0] ? assets_sprite(object->sprite, &draw->width, &draw->height) : white_texture();
    draw->uv[2] = draw->uv[3] = 1.0f;

    if (region[2] > 0.0f && region[3] > 0.0f)
    {
        draw->uv[0] = region[0] / (float)draw->width;
        draw->uv[1] = region[1] / (float)draw->height;
        draw->uv[2] = (region[0] + region[2]) / (float)draw->width;
        draw->uv[3] = (region[1] + region[3]) / (float)draw->height;
    }
}

static void add_terrain(int index)
{
    const Terrain* terrain = assets_terrain(scene->objects[index].terrain);

    if (terrain)
    {
        terrains[terrain_count].object = index;
        terrains[terrain_count++].terrain = terrain;
    }
}

static void add_object(int index, unsigned flags)
{
    const SceneObject* object = &scene->objects[index];

    // An inactive object isn't in the game, but it's there to be edited.
    if ((flags & SCENE_RENDER_EDITING) ? object->hidden : object->state != SCENE_OBJECT_ACTIVE)
    {
        return;
    }

    matrices[index] = scene_object_matrix(object, view.origin);
    is_drawn[index] = 1;

    if (!scene_object_is_static(object))
    {
        moving[moving_count++] = index;
    }

    if (object->light_type != SCENE_LIGHT_NONE && !scene_lighting_light_baked_out(object))
    {
        add_light(index);
    }

    if (object->mesh)
    {
        add_level_mesh(index, flags & SCENE_RENDER_EDITING);
    }
    else if (object->model[0])
    {
        add_model(index);
    }
    else if (object->terrain[0])
    {
        add_terrain(index);
    }
    else if (object->tilemap[0])
    {
        add_tilemap(index);
    }
    else if (object->sprite[0] || object->is_2d)
    {
        add_sprite(index);
    }
}

static void forget_touched(void)
{
    for (int i = 0; i < touched_count; i++)
    {
        is_touched[touched[i]] = 0;
    }

    touched_count = 0;
}

static void build(unsigned flags)
{
    draw_count = 0;
    draw_2d_count = 0;
    terrain_count = 0;
    light_count = 0;
    moving_count = 0;
    SDL_memset(is_drawn, 0, (size_t)drawn_end);
    drawn_end = scene->count;
    forget_touched();

    for (int i = 0; i < scene->count; i++)
    {
        add_object(i, flags);
    }
}

static int compare_draws_2d(const void* a, const void* b)
{
    return ((const Draw2D*)a)->object - ((const Draw2D*)b)->object;
}

// The same, for what was touched only : its draws leave, those of the others close up, and its new ones come last. An
// object's draws stay next to each other, as render3d_add() wants those of animated ones.
static void update(unsigned flags)
{
    int kept = 0;

    for (int i = 0; i < draw_count; i++)
    {
        if (!is_touched[draws[i].object])
        {
            if (kept != i)
            {
                draws[kept] = draws[i];
            }

            kept++;
        }
    }

    draw_count = kept;
    kept = 0;

    for (int i = 0; i < draw_2d_count; i++)
    {
        if (!is_touched[draws_2d[i].object])
        {
            draws_2d[kept++] = draws_2d[i];
        }
    }

    int kept_2d = kept;
    draw_2d_count = kept;
    kept = 0;

    for (int i = 0; i < light_count; i++)
    {
        if (!is_touched[light_objects[i]])
        {
            lights[kept] = lights[i];
            light_objects[kept++] = light_objects[i];
        }
    }

    light_count = kept;
    kept = 0;

    for (int i = 0; i < terrain_count; i++)
    {
        if (!is_touched[terrains[i].object])
        {
            terrains[kept++] = terrains[i];
        }
    }

    terrain_count = kept;
    kept = 0;

    for (int i = 0; i < moving_count; i++)
    {
        if (!is_touched[moving[i]])
        {
            moving[kept++] = moving[i];
        }
    }

    moving_count = kept;
    drawn_end = SDL_max(drawn_end, scene->count);

    for (int i = 0; i < touched_count; i++)
    {
        is_drawn[touched[i]] = 0;

        if (touched[i] < scene->count)
        {
            add_object(touched[i], flags);
        }
    }

    // Sprites at the same depth are drawn in the order of the scene's objects.
    if (draw_2d_count > kept_2d)
    {
        SDL_qsort(draws_2d, (size_t)draw_2d_count, sizeof(Draw2D), compare_draws_2d);
    }

    forget_touched();
}

void scene_render_touch(const int* objects, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (!is_touched[objects[i]])
        {
            is_touched[objects[i]] = 1;
            touched[touched_count++] = objects[i];
        }
    }
}

// Sprites, tilemaps and 2D shapes : over the 3D scene in the 3D paths ; the 2D path draws them alone, on its background,
// pixel perfect if the project asks for it.
static void prepare_2d(void)
{
    Render2DSettings render_settings = settings->render_2d;

    if (settings->render_path != RENDER_PATH_2D)
    {
        render_settings.pixel_perfect = 0;
        render_settings.background[3] = 0.0f; // the 3D scene is the background
    }

    Render2DCamera camera;
    camera.view_projection = view.view_projection;
    camera.orthographic = view.orthographic;
    camera.center[0] = view.target.x;
    camera.center[1] = view.target.y;
    camera.half_height = view.half_height;
    SDL_memcpy(camera.viewport, view.area, sizeof(camera.viewport));

    render2d_begin(&camera, &render_settings);

    for (int i = 0; i < draw_2d_count; i++)
    {
        const Draw2D* draw = &draws_2d[i];
        const SceneObject* object = &scene->objects[draw->object];

        if (draw->map)
        {
            uint32_t layers = draw->object == hidden_layers_object ? ~hidden_layers : 0xFFFFFFFFu;
            scene_tilemap_add(object, draw->map, draw->texture, draw->width, draw->height, &view, layers);
        }
        else
        {
            render2d_add(matrices[draw->object].m, object->sprite_size, draw->texture, draw->uv, object->base_color);
        }
    }

    render2d_prepare();
}

void scene_render_prepare(const Scene* new_scene, const ProjectSettings* new_settings, const SceneView* new_view, unsigned flags)
{
    int rebuild = !built || new_scene != scene || (flags & SCENE_RENDER_LIVE);

    scene = new_scene;
    settings = new_settings;
    view = *new_view;

    if (rebuild)
    {
        if (settings->render_path != RENDER_PATH_2D)
        {
            find_environment();
        }

        scene_lighting_update(settings, sun_direction);
        build(flags);
        built = 1;
    }
    else
    {
        if (touched_count > 0)
        {
            update(flags);
        }

        int origin_moved = world_distance(view.origin, matrices_origin) > 0.0;

        for (int i = 0; origin_moved && i < drawn_end; i++)
        {
            if (is_drawn[i])
            {
                matrices[i] = scene_object_matrix(&scene->objects[i], view.origin);
            }
        }

        for (int i = 0; !origin_moved && i < moving_count; i++)
        {
            matrices[moving[i]] = scene_object_matrix(&scene->objects[moving[i]], view.origin);
        }
    }

    matrices_origin = view.origin;
    // Their chunks change while the scene is played, whether anything else does or not.
    for (int i = 0; i < terrain_count && settings->render_path != RENDER_PATH_2D; i++)
    {
        scene_terrain_update(terrains[i].terrain);
    }

    scene_terrain_end_update();
    prepare_2d();
}

// --- Drawing it -------------------------------------------------------------------------------------

// What can't be in the image, nor shade what is : further than the camera sees, and out of the way of the sun's light to
// where it shows shadows. `strict` : what's out of the view isn't there for the local lights' shadows either.
static int is_out_of_reach(const Draw* draw, const Render3DCamera* camera, const float planes[6][4], float shadow_distance, int strict)
{
    const float* m = matrices[draw->object].m;
    const float* b = draw->bounds;
    const Render3DSkin* skin = draw->options.skin;
    b = skin ? skin->bounds : b;

    const float center[3] = { (b[0] + b[3]) * 0.5f, (b[1] + b[4]) * 0.5f, (b[2] + b[5]) * 0.5f };
    const float half[3] = { (b[3] - b[0]) * 0.5f, (b[4] - b[1]) * 0.5f, (b[5] - b[2]) * 0.5f };
    Vec3 from_eye, size;

    for (int axis = 0; axis < 3; axis++)
    {
        const float* row = &m[axis * 4];
        (&from_eye.x)[axis] = row[0] * center[0] + row[1] * center[1] + row[2] * center[2] + row[3] - (&camera->eye.x)[axis];
        (&size.x)[axis] = SDL_fabsf(row[0]) * half[0] + SDL_fabsf(row[1]) * half[1] + SDL_fabsf(row[2]) * half[2];
    }

    float radius = vec3_length(size);
    int out_of_view = vec3_length(from_eye) - radius > camera->far_plane * 3.0f; // the far plane's corners are further than its middle

    for (int p = strict ? 0 : 5; !out_of_view && p < 6; p++)
    {
        out_of_view = planes[p][0] * from_eye.x + planes[p][1] * from_eye.y + planes[p][2] * from_eye.z + planes[p][3] < -radius;
    }

    if (!out_of_view)
    {
        return 0;
    }

    Vec3 sun = vec3_normalize(vec3(sun_direction[0], sun_direction[1], sun_direction[2]));
    float along = vec3_dot(from_eye, sun);
    float across = vec3_length(vec3_sub(from_eye, vec3_scale(sun, along)));
    return across > shadow_distance * 1.5f + radius || along < -shadow_distance * 1.5f - radius;
}

// The frustum's planes, from the eye rather than the origin.
static void view_planes(const Render3DCamera* camera, float planes[6][4])
{
    Mat4 from_eye = mat4_identity();
    from_eye.m[3] = camera->eye.x;
    from_eye.m[7] = camera->eye.y;
    from_eye.m[11] = camera->eye.z;
    render3d_frustum_planes(mat4_multiply(mat4_multiply(camera->projection, camera->view), from_eye), planes);
}

static void add_draws(const Render3DCamera* camera, float shadow_distance, int whole)
{
    float planes[6][4];
    view_planes(camera, planes);

    int wanted = 0;

    for (int i = 0; i < draw_count; i++)
    {
        Draw* draw = &draws[i];
        draw->options.hidden_from_view = draw->visibility >= 0 && !scene_lighting_visible(draw->visibility);
        draw->options.skin = draw->animated ? scene_animation_skin(draw->object) : NULL;
        draw->left_out = !whole && is_out_of_reach(draw, camera, planes, shadow_distance, 0);
        wanted += !draw->left_out;
    }

    // Still too many : what's behind the camera makes room for what it sees.
    int strict = wanted > RENDER3D_MAX_DRAWS;
    int added = 0;

    for (int i = 0; i < draw_count; i++)
    {
        const Draw* draw = &draws[i];

        if (!draw->left_out && !(strict && is_out_of_reach(draw, camera, planes, shadow_distance, 1)))
        {
            render3d_add(draw->mesh, draw->first_index, draw->index_count, matrices[draw->object].m, draw->bounds, &draw->material, &draw->options);
            added++;
        }
    }

    static int told;

    if (added > RENDER3D_MAX_DRAWS && !told)
    {
        printf("Too much to draw at once : %d parts of objects, %d at most. The last ones are missing.\n", added, RENDER3D_MAX_DRAWS);
        told = 1;
    }
}

static int draw_3d(const Render3DCamera* camera, int width, int height, int capture)
{
    if (!environment)
    {
        return 0;
    }

    render3d_set_environment(environment, sun_direction, sun_color);

    // The project's look, with the scene's own clouds.
    Render3DLook look = settings->look;
    look.cloud_coverage = scene->clouds.coverage;
    look.cloud_density = scene->clouds.density;
    look.cloud_altitude = scene->clouds.altitude;
    look.cloud_scale = scene->clouds.scale;
    look.cloud_wind[0] = scene->clouds.wind[0];
    look.cloud_wind[1] = scene->clouds.wind[1];
    look.cloud_shadows = scene->clouds.shadows;

    Render3DQuality quality = settings->quality;

    if (capture)
    {
        // Every face rendered once, alone : nothing to accumulate, nothing to resolve.
        quality.render_scale = 1.0f;
        quality.taa_enabled = 0;
        quality.msaa_samples = 1;
        quality.sharpness = 0.0f;
        quality.fxaa_enabled = 0;
    }

    render3d_set_settings(&quality, &look);
    render3d_begin(camera);
    scene_lighting_begin(camera->origin, camera->eye, !capture);

    // Realtime GI sees all around, if it's over the whole scene : its rays meet what's behind the camera.
    add_draws(camera, quality.shadow_distance, view.orthographic || (quality.gi_enabled && camera->gi_distance <= 0.0f));

    for (int i = 0; i < terrain_count; i++)
    {
        int object = terrains[i].object;
        scene_terrain_add(&scene->objects[object], object, terrains[i].terrain, &matrices[object], camera->eye);
    }

    for (int i = 0; i < light_count; i++)
    {
        const Mat4* matrix = &matrices[light_objects[i]];
        Render3DLight* light = &lights[i];
        Vec3 down = vec3_normalize(vec3(-matrix->m[1], -matrix->m[5], -matrix->m[9]));

        for (int axis = 0; axis < 3; axis++)
        {
            light->position[axis] = matrix->m[axis * 4 + 3];
            light->direction[axis] = (&down.x)[axis];
        }

        render3d_add_light(light);
    }

    render3d_render(width, height);
    return 1;
}

void scene_render_draw(int width, int height)
{
    if (!built)
    {
        return;
    }

    if (settings->render_path != RENDER_PATH_2D)
    {
        Render3DCamera camera;
        camera.origin = view.origin;
        camera.view = view.view;
        camera.projection = view.projection;
        camera.eye = view.eye;
        camera.near_plane = view.near_plane;
        camera.far_plane = view.far_plane;
        camera.gi_distance = scene->partition.grid != SCENE_GRID_NONE ? GI_DISTANCE : 0.0f;

        if (draw_3d(&camera, width, height, 0))
        {
            render3d_present();
        }
    }

    render2d_present();
}

int scene_render_capture(const Render3DCamera* camera, int size)
{
    return built && draw_3d(camera, size, size, 1);
}

const Environment* scene_render_environment(void)
{
    return environment;
}

void scene_render_sun(float out_direction[3], float out_color[3])
{
    SDL_memcpy(out_direction, sun_direction, sizeof(sun_direction));
    SDL_memcpy(out_color, sun_color, sizeof(sun_color));
}

void scene_render_hide_layers(int object, uint32_t layers)
{
    hidden_layers_object = object;
    hidden_layers = layers;
}

void scene_render_clear(void)
{
    built = 0;
    scene = NULL;
    environment = NULL;
    draw_count = draw_2d_count = light_count = terrain_count = moving_count = 0;
    SDL_memset(is_drawn, 0, (size_t)drawn_end);
    drawn_end = 0;
    forget_touched();
    hidden_layers_object = -1;
}

void scene_render_shutdown(void)
{
    scene_render_clear();
    scene_terrain_clear();
    SDL_free(draws);
    draws = NULL;
    draw_capacity = 0;
}
