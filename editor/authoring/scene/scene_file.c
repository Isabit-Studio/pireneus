#include "scene/scene_file.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>

#include "bake/bake_data.h"
#include "hlod/hlod_data.h"
#include "json/json.h"
#include "meshedit/edit_mesh.h"
#include "scene/scene_view.h"
#include "script/script_registry.h"
#include "debug.h"

// What a character controller was before being a script : a field of its own, in the object's "physics".
#define CHARACTER_SCRIPT "Character Controller"

static const char* const grid_names[] = { "none", "xz", "xy", "xyz" }; // SceneGrid
static const char* const static_names[] = { "automatic", "always", "never" }; // SceneStaticMode

static const struct { int use; const char* name; } static_uses[] = {
    { SCENE_STATIC_FOR_LIGHTING, "lighting" },
    { SCENE_STATIC_FOR_HLOD, "hlod" },
    { SCENE_STATIC_FOR_WORLD, "world" }
};

// --- Saving -------------------------------------------------------------------------------------

typedef struct
{
    char* text;
    size_t length;
    size_t capacity;
} Writer;

static void write_text(Writer* w, const char* format, ...)
{
    char line[1024];
    va_list args;
    va_start(args, format);
    int written = SDL_vsnprintf(line, sizeof(line), format, args);
    va_end(args);

    if (written < 0)
    {
        return;
    }

    written = SDL_min(written, (int)sizeof(line) - 1);

    if (w->length + (size_t)written + 1 > w->capacity)
    {
        w->capacity = SDL_max(w->capacity * 2, w->length + (size_t)written + 65536);
        w->text = SDL_realloc(w->text, w->capacity);
    }

    SDL_memcpy(w->text + w->length, line, (size_t)written);
    w->length += (size_t)written;
    w->text[w->length] = '\0';
}

// Text of any length, as is.
static void write_raw(Writer* w, const char* text)
{
    size_t length = SDL_strlen(text);

    if (w->length + length + 1 > w->capacity)
    {
        w->capacity = SDL_max(w->capacity * 2, w->length + length + 65536);
        w->text = SDL_realloc(w->text, w->capacity);
    }

    SDL_memcpy(w->text + w->length, text, length);
    w->length += length;
    w->text[w->length] = '\0';
}

// Names are typed by hand : what JSON would need escaped is dropped.
static void write_string(Writer* w, const char* key, const char* value)
{
    char clean[256];
    size_t n = 0;

    for (const char* c = value; *c && n + 1 < sizeof(clean); c++)
    {
        if (*c != '"' && *c != '\\' && (unsigned char)*c >= 0x20)
        {
            clean[n++] = *c;
        }
    }

    clean[n] = '\0';
    write_text(w, "\"%s\": \"%s\"", key, clean);
}

// The shortest text that reads back as the same number : what a float can't hold, far from the world's origin.
static void write_doubles(Writer* w, const double* values, int count)
{
    write_text(w, "[");

    for (int i = 0; i < count; i++)
    {
        char text[40];
        int digits = 6;

        do
        {
            snprintf(text, sizeof(text), "%.*g", digits, values[i]);
        }
        while (strtod(text, NULL) != values[i] && ++digits <= 17);

        write_text(w, i == 0 ? "%s" : ", %s", text);
    }

    write_text(w, "]");
}

// Only the values given to the object : the others stay their class's, whatever that becomes.
static void write_scripts(Writer* w, const SceneObject* object)
{
    int count = scene_object_script_count(object);

    for (int i = 0; i < count; i++)
    {
        const SceneScript* script = &object->scripts[i];
        char name[SCENE_SCRIPT_NAME_SIZE];
        char text[SCENE_SCRIPT_VALUES_SIZE];
        int position = 0;

        write_text(w, i == 0 ? ", \"scripts\": [ { " : ", { ");
        write_string(w, "class", script->name);

        if (script->disabled)
        {
            write_text(w, ", \"disabled\": 1");
        }

        for (int v = 0; script_next_text(script, &position, name, text); v++)
        {
            write_text(w, v == 0 ? ", \"values\": { " : ", ");
            write_string(w, name, text);
        }

        write_text(w, position > 0 ? " } }" : " }");
    }

    if (count > 0)
    {
        write_text(w, " ]");
    }
}

int scene_save(const Scene* scene, const char* path)
{
    Writer w = { 0 };

    write_text(&w, "{\n  ");
    write_string(&w, "skybox", scene->skybox);
    const SceneClouds* clouds = &scene->clouds;
    write_text(&w, ",\n  \"sun\": { \"yaw\": %g, \"pitch\": %g, \"intensity\": %g, \"from_environment\": %d },\n",
        scene->sun_yaw, scene->sun_pitch, scene->sun_intensity, scene->use_environment_sun);
    write_text(&w, "  \"clouds\": { \"coverage\": %g, \"density\": %g, \"altitude\": %g, \"scale\": %g, \"wind\": [%g, %g], \"shadows\": %g },\n",
        clouds->coverage, clouds->density, clouds->altitude, clouds->scale, clouds->wind[0], clouds->wind[1], clouds->shadows);

    if (scene->has_view)
    {
        write_text(&w, "  \"view\": { \"target\": ");
        write_doubles(&w, scene->view_target, 3);
        write_text(&w, ", \"yaw\": %g, \"pitch\": %g, \"distance\": %g },\n", scene->view_yaw, scene->view_pitch, scene->view_distance);
    }

    if (scene->partition.grid != SCENE_GRID_NONE || scene->partition.view_distance != SCENE_VIEW_DISTANCE)
    {
        write_text(&w, "  \"partition\": { \"grid\": \"%s\", \"cell_size\": %g, \"load_distance\": %g, \"view_distance\": %g },\n",
            grid_names[scene->partition.grid], scene->partition.cell_size, scene->partition.load_distance, scene->partition.view_distance);
    }

    HlodSettings default_hlod;
    hlod_default_settings(&default_hlod);

    if (SDL_memcmp(&scene->hlod, &default_hlod, sizeof(default_hlod)) != 0)
    {
        write_text(&w, "  \"hlod\": { \"enabled\": %d, \"cell_size\": %g, \"distance\": %g, \"pixel_error\": %g, \"max_texture_size\": %d, \"foliage\": %d },\n",
            scene->hlod.enabled, scene->hlod.cell_size, scene->hlod.distance, scene->hlod.pixel_error, scene->hlod.max_texture_size, scene->hlod.foliage);
    }

    write_text(&w, "  \"objects\": [\n");

    for (int i = 0; i < scene->count; i++)
    {
        const SceneObject* o = &scene->objects[i];

        write_text(&w, "    { ");
        write_string(&w, "name", o->name);
        write_text(&w, ", \"position\": ");
        write_doubles(&w, o->position, 3);
        write_text(&w, ", \"rotation\": [%g, %g, %g], \"scale\": [%g, %g, %g]",
            o->rotation[0], o->rotation[1], o->rotation[2], o->scale[0], o->scale[1], o->scale[2]);

        if (o->scene[0])
        {
            write_text(&w, ", ");
            write_string(&w, "scene", o->scene);
        }

        if (o->always_loaded)
        {
            write_text(&w, ", \"always_loaded\": 1");
        }

        if (o->static_mode != SCENE_STATIC_AUTOMATIC || o->static_exclude)
        {
            write_text(&w, ", \"static\": { \"mode\": \"%s\"", static_names[o->static_mode]);

            for (int u = 0; u < (int)SDL_arraysize(static_uses); u++)
            {
                if (o->static_exclude & static_uses[u].use)
                {
                    write_text(&w, ", \"%s\": 0", static_uses[u].name);
                }
            }

            write_text(&w, " }");
        }

        if (o->model[0])
        {
            write_text(&w, ", ");
            write_string(&w, "model", o->model);
        }

        const EditMesh* mesh = o->mesh ? edit_mesh_store_get(o->mesh) : NULL;

        if (mesh)
        {
            char* json = edit_mesh_to_json(mesh);
            write_text(&w, ",\n      \"mesh\": ");
            write_raw(&w, json);
            SDL_free(json);
        }

        if (o->hidden)
        {
            write_text(&w, ", \"hidden\": 1");
        }

        if (o->state == SCENE_OBJECT_INACTIVE)
        {
            write_text(&w, ", \"inactive\": 1");
        }

        if (o->sprite[0] || o->is_2d)
        {
            write_text(&w, ", ");
            write_string(&w, "sprite", o->sprite);
            write_text(&w, ", \"is_2d\": %d, \"sprite_size\": [%g, %g], \"sprite_region\": [%g, %g, %g, %g], \"tint\": [%g, %g, %g, %g]", o->is_2d, o->sprite_size[0], o->sprite_size[1],
                o->sprite_region[0], o->sprite_region[1], o->sprite_region[2], o->sprite_region[3],
                o->base_color[0], o->base_color[1], o->base_color[2], o->base_color[3]);
        }

        if (o->tilemap[0])
        {
            write_text(&w, ", \"tilemap\": { ");
            write_string(&w, "map", o->tilemap);
            write_text(&w, ", \"tile_size\": %g, \"depth\": %g }", o->tile_size, o->tilemap_depth);
        }

        if (o->terrain[0])
        {
            write_text(&w, ", ");
            write_string(&w, "terrain", o->terrain);
        }

        if (o->impostor[0])
        {
            write_text(&w, ", \"impostor\": { ");
            write_string(&w, "asset", o->impostor);
            write_text(&w, ", \"distance\": %g }", o->impostor_distance);
        }

        if (o->animation[0])
        {
            write_text(&w, ", \"animation\": { ");
            write_string(&w, "clip", o->animation);
            write_text(&w, ", \"speed\": %g, \"start\": %g, \"loop\": %d }", o->animation_speed, o->animation_start, o->animation_loop);
        }

        if (o->override_material)
        {
            write_text(&w, ", \"material\": { \"base_color\": [%g, %g, %g, %g], \"emissive\": [%g, %g, %g], \"metallic\": %g, \"roughness\": %g, \"uv_scale\": [%g, %g], ",
                o->base_color[0], o->base_color[1], o->base_color[2], o->base_color[3], o->emissive[0], o->emissive[1], o->emissive[2], o->metallic, o->roughness, o->uv_scale[0], o->uv_scale[1]);
            write_string(&w, "albedo", o->albedo_texture);
            write_text(&w, ", ");
            write_string(&w, "normal", o->normal_texture);
            write_text(&w, ", ");
            write_string(&w, "metallic_roughness", o->metallic_roughness_texture);

            if (o->material[0])
            {
                write_text(&w, ", ");
                write_string(&w, "asset", o->material);
            }

            write_text(&w, " }");
        }

        if (o->light_type != SCENE_LIGHT_NONE)
        {
            write_text(&w, ", \"light\": { \"type\": %d, \"color\": [%g, %g, %g], \"intensity\": %g, \"range\": %g, \"spot_angle\": %g, \"spot_softness\": %g, \"shadows\": %d, \"mode\": %d }",
                o->light_type, o->light_color[0], o->light_color[1], o->light_color[2], o->light_intensity, o->light_range, o->light_spot_angle,
                o->light_spot_softness, o->light_shadows, o->light_mode);
        }

        if (o->reflection_probe)
        {
            write_text(&w, ", \"reflection_probe\": { \"box\": [%g, %g, %g], \"blend\": %g, \"resolution\": %d }",
                o->probe_box[0], o->probe_box[1], o->probe_box[2], o->probe_blend, o->probe_resolution);
        }

        if (o->probe_volume != SCENE_PROBE_VOLUME_NONE)
        {
            write_text(&w, ", \"probe_volume\": { \"type\": %d, \"size\": [%g, %g, %g], \"override\": %d, \"levels\": [%d, %d] }", o->probe_volume,
                o->probe_volume_size[0], o->probe_volume_size[1], o->probe_volume_size[2], o->probe_volume_override, o->probe_volume_levels[0],
                o->probe_volume_levels[1]);
        }

        // A script may make the body : then only the layer, and being in 2D, come from here.
        if (o->body_type != SCENE_BODY_NONE || o->layer != 0 || (o->is_2d && o->scripts[0].name[0]))
        {
            write_text(&w, ", \"physics\": { \"body\": %d, \"collider\": %d, \"is_2d\": %d, \"density\": %g, \"friction\": %g, \"restitution\": %g, \"layer\": %d",
                o->body_type, o->collider, o->is_2d, o->density, o->friction, o->restitution, o->layer);

            if (o->is_trigger)
            {
                write_text(&w, ", \"trigger\": 1");
            }

            if (o->physics_material[0])
            {
                write_text(&w, ", ");
                write_string(&w, "material", o->physics_material);
            }

            write_text(&w, " }");
        }

        write_scripts(&w, o);

        if (o->audio[0])
        {
            write_text(&w, ", \"audio\": { ");
            write_string(&w, "clip", o->audio);
            write_text(&w, ", \"volume\": %g, \"loop\": %d, \"autoplay\": %d, \"music\": %d, \"spatial\": %d }", o->audio_volume, o->audio_loop, o->audio_autoplay, o->audio_is_music, o->audio_3d);
        }

        write_text(&w, " }%s\n", i + 1 < scene->count ? "," : "");
    }

    write_text(&w, "  ]\n}\n");

    int saved = SDL_SaveFile(path, w.text, w.length);

    if (!saved)
    {
        printf("Could not save scene '%s': %s\n", path, SDL_GetError());
    }

    SDL_free(w.text);

    return saved;
}

// --- Loading ------------------------------------------------------------------------------------

static void read_floats(const JsonValue* array, float* out, int count)
{
    for (int i = 0; i < count; i++)
    {
        const JsonValue* value = json_array_get(array, (size_t)i);

        if (value)
        {
            out[i] = (float)json_number(value, out[i]);
        }
    }
}

static void read_doubles(const JsonValue* array, double* out, int count)
{
    for (int i = 0; i < count; i++)
    {
        out[i] = json_number(json_array_get(array, (size_t)i), out[i]);
    }
}

static void read_partition(const JsonValue* value, ScenePartition* out)
{
    const char* name = json_string(json_object_get(value, "grid"), "none");

    for (int i = 0; i < (int)SDL_arraysize(grid_names); i++)
    {
        if (SDL_strcmp(name, grid_names[i]) == 0)
        {
            out->grid = i;
        }
    }

    out->cell_size = SDL_max(1.0f, (float)json_number(json_object_get(value, "cell_size"), out->cell_size));
    out->load_distance = SDL_max(1.0f, (float)json_number(json_object_get(value, "load_distance"), out->load_distance));
    out->view_distance = SDL_max(1.0f, (float)json_number(json_object_get(value, "view_distance"), out->view_distance));
}

static void read_hlod(const JsonValue* value, HlodSettings* out)
{
    out->enabled = json_int(json_object_get(value, "enabled"), 0) != 0;
    out->cell_size = SDL_max(1.0f, (float)json_number(json_object_get(value, "cell_size"), out->cell_size));
    out->distance = SDL_max(1.0f, (float)json_number(json_object_get(value, "distance"), out->distance));
    out->pixel_error = SDL_max(0.1f, (float)json_number(json_object_get(value, "pixel_error"), out->pixel_error));
    out->max_texture_size = SDL_clamp(json_int(json_object_get(value, "max_texture_size"), out->max_texture_size), 64, 8192);
    out->foliage = json_int(json_object_get(value, "foliage"), out->foliage) != 0;
}

static void read_static(const JsonValue* value, SceneObject* out)
{
    const char* mode = json_string(json_object_get(value, "mode"), static_names[SCENE_STATIC_AUTOMATIC]);

    for (int i = 0; i < (int)SDL_arraysize(static_names); i++)
    {
        if (SDL_strcmp(mode, static_names[i]) == 0)
        {
            out->static_mode = i;
        }
    }

    for (int u = 0; u < (int)SDL_arraysize(static_uses); u++)
    {
        if (!json_int(json_object_get(value, static_uses[u].name), 1))
        {
            out->static_exclude |= static_uses[u].use;
        }
    }
}

static void read_string(const JsonValue* object, const char* key, char* out, size_t out_size)
{
    const char* value = json_string(json_object_get(object, key), NULL);

    if (value)
    {
        SDL_snprintf(out, out_size, "%s", value);
    }
}

static void read_scripts(const JsonValue* scripts, SceneObject* object)
{
    for (size_t i = 0; i < json_array_count(scripts); i++)
    {
        const JsonValue* entry = json_array_get(scripts, i);
        const JsonValue* values = json_object_get(entry, "values");
        SceneScript* script = scene_object_add_script(object, json_string(json_object_get(entry, "class"), ""));

        if (!script)
        {
            continue;
        }

        script->disabled = json_int(json_object_get(entry, "disabled"), 0) != 0;

        for (size_t v = 0; values && values->type == JSON_OBJECT && v < values->as.object.count; v++)
        {
            script_set_text(script, values->as.object.keys[v], json_string(values->as.object.values[v], ""));
        }
    }
}

int scene_load(Scene* scene, const char* path)
{
    char* text = SDL_LoadFile(path, NULL);

    if (!text)
    {
        return 0;
    }

    JsonValue* root = json_parse(text);
    SDL_free(text);

    if (!root)
    {
        printf("Scene '%s' is not valid JSON.\n", path);
        return 0;
    }

    scene_init(scene);

    read_string(root, "skybox", scene->skybox, sizeof(scene->skybox));

    const JsonValue* sun = json_object_get(root, "sun");
    scene->sun_yaw = (float)json_number(json_object_get(sun, "yaw"), scene->sun_yaw);
    scene->sun_pitch = (float)json_number(json_object_get(sun, "pitch"), scene->sun_pitch);
    scene->sun_intensity = (float)json_number(json_object_get(sun, "intensity"), scene->sun_intensity);
    scene->use_environment_sun = json_int(json_object_get(sun, "from_environment"), scene->use_environment_sun);

    const JsonValue* clouds = json_object_get(root, "clouds");
    scene->clouds.coverage = (float)json_number(json_object_get(clouds, "coverage"), scene->clouds.coverage);
    scene->clouds.density = (float)json_number(json_object_get(clouds, "density"), scene->clouds.density);
    scene->clouds.altitude = (float)json_number(json_object_get(clouds, "altitude"), scene->clouds.altitude);
    scene->clouds.scale = (float)json_number(json_object_get(clouds, "scale"), scene->clouds.scale);
    scene->clouds.wind[0] = (float)json_number(json_array_get(json_object_get(clouds, "wind"), 0), scene->clouds.wind[0]);
    scene->clouds.wind[1] = (float)json_number(json_array_get(json_object_get(clouds, "wind"), 1), scene->clouds.wind[1]);
    scene->clouds.shadows = (float)json_number(json_object_get(clouds, "shadows"), scene->clouds.shadows);

    const JsonValue* view = json_object_get(root, "view");

    if (view)
    {
        scene->has_view = 1;
        read_doubles(json_object_get(view, "target"), scene->view_target, 3);
        scene->view_yaw = (float)json_number(json_object_get(view, "yaw"), 0.75);
        scene->view_pitch = (float)json_number(json_object_get(view, "pitch"), 0.45);
        scene->view_distance = (float)json_number(json_object_get(view, "distance"), 12.0);
    }

    read_partition(json_object_get(root, "partition"), &scene->partition);
    read_hlod(json_object_get(root, "hlod"), &scene->hlod);

    const JsonValue* objects = json_object_get(root, "objects");

    for (size_t i = 0; i < json_array_count(objects) && scene->count < SCENE_MAX_OBJECTS; i++)
    {
        const JsonValue* entry = json_array_get(objects, i);
        SceneObject* o = &scene->objects[scene->count++];

        scene_object_init(o, json_string(json_object_get(entry, "name"), "Object"));
        read_doubles(json_object_get(entry, "position"), o->position, 3);
        read_floats(json_object_get(entry, "rotation"), o->rotation, 3);
        read_floats(json_object_get(entry, "scale"), o->scale, 3);
        read_string(entry, "scene", o->scene, sizeof(o->scene));
        o->always_loaded = json_int(json_object_get(entry, "always_loaded"), 0);
        read_static(json_object_get(entry, "static"), o);
        read_string(entry, "model", o->model, sizeof(o->model));
        read_string(entry, "sprite", o->sprite, sizeof(o->sprite));
        read_string(entry, "terrain", o->terrain, sizeof(o->terrain));
        read_floats(json_object_get(entry, "sprite_size"), o->sprite_size, 2);
        read_floats(json_object_get(entry, "sprite_region"), o->sprite_region, 4);
        read_floats(json_object_get(entry, "tint"), o->base_color, 4);
        o->is_2d = json_int(json_object_get(entry, "is_2d"), 0);
        o->hidden = json_int(json_object_get(entry, "hidden"), 0);
        o->state = json_int(json_object_get(entry, "inactive"), 0) ? SCENE_OBJECT_INACTIVE : SCENE_OBJECT_ACTIVE;

        const JsonValue* tilemap = json_object_get(entry, "tilemap");

        if (tilemap)
        {
            read_string(tilemap, "map", o->tilemap, sizeof(o->tilemap));
            o->tile_size = SDL_max(1e-3f, (float)json_number(json_object_get(tilemap, "tile_size"), o->tile_size));
            o->tilemap_depth = (float)json_number(json_object_get(tilemap, "depth"), o->tilemap_depth);
        }

        const JsonValue* impostor = json_object_get(entry, "impostor");

        if (impostor)
        {
            read_string(impostor, "asset", o->impostor, sizeof(o->impostor));
            o->impostor_distance = SDL_max(0.0f, (float)json_number(json_object_get(impostor, "distance"), 0.0));
        }

        const JsonValue* mesh = json_object_get(entry, "mesh");

        if (mesh)
        {
            EditMesh* loaded = edit_mesh_from_json(mesh);
            o->mesh = loaded ? edit_mesh_store_add(loaded) : 0;
        }

        // Scenes from before projects named a built-in primitive directly.
        const char* primitive = json_string(json_object_get(entry, "primitive"), NULL);

        if (primitive)
        {
            SDL_snprintf(o->model, sizeof(o->model), SCENE_BUILTIN_PREFIX "%s", primitive);
        }

        const JsonValue* material = json_object_get(entry, "material");

        if (material)
        {
            o->override_material = 1;
            read_floats(json_object_get(material, "base_color"), o->base_color, 4);
            read_floats(json_object_get(material, "emissive"), o->emissive, 3);
            o->metallic = (float)json_number(json_object_get(material, "metallic"), o->metallic);
            o->roughness = (float)json_number(json_object_get(material, "roughness"), o->roughness);
            read_floats(json_object_get(material, "uv_scale"), o->uv_scale, 2);
            read_string(material, "asset", o->material, sizeof(o->material));
            read_string(material, "albedo", o->albedo_texture, sizeof(o->albedo_texture));
            read_string(material, "normal", o->normal_texture, sizeof(o->normal_texture));
            read_string(material, "metallic_roughness", o->metallic_roughness_texture, sizeof(o->metallic_roughness_texture));
        }

        const JsonValue* animation = json_object_get(entry, "animation");

        if (animation)
        {
            read_string(animation, "clip", o->animation, sizeof(o->animation));
            o->animation_speed = (float)json_number(json_object_get(animation, "speed"), o->animation_speed);
            o->animation_start = (float)json_number(json_object_get(animation, "start"), o->animation_start);
            o->animation_loop = json_int(json_object_get(animation, "loop"), o->animation_loop) != 0;
        }

        const JsonValue* light = json_object_get(entry, "light");

        if (light)
        {
            o->light_type = SDL_clamp(json_int(json_object_get(light, "type"), SCENE_LIGHT_POINT), SCENE_LIGHT_NONE, SCENE_LIGHT_SPOT);
            const JsonValue* color = json_object_get(light, "color");

            for (int c = 0; c < 3; c++)
            {
                o->light_color[c] = (float)json_number(json_array_get(color, c), o->light_color[c]);
            }

            o->light_intensity = (float)json_number(json_object_get(light, "intensity"), o->light_intensity);
            o->light_range = (float)json_number(json_object_get(light, "range"), o->light_range);
            o->light_spot_angle = (float)json_number(json_object_get(light, "spot_angle"), o->light_spot_angle);
            o->light_spot_softness = (float)json_number(json_object_get(light, "spot_softness"), o->light_spot_softness);
            o->light_shadows = json_int(json_object_get(light, "shadows"), 0);
            o->light_mode = SDL_clamp(json_int(json_object_get(light, "mode"), o->light_mode), SCENE_LIGHT_REALTIME, SCENE_LIGHT_BAKED);
        }

        const JsonValue* probe = json_object_get(entry, "reflection_probe");

        if (probe)
        {
            o->reflection_probe = 1;

            for (int c = 0; c < 3; c++)
            {
                o->probe_box[c] = (float)json_number(json_array_get(json_object_get(probe, "box"), c), o->probe_box[c]);
            }

            o->probe_blend = (float)json_number(json_object_get(probe, "blend"), o->probe_blend);
            o->probe_resolution = SDL_clamp(json_int(json_object_get(probe, "resolution"), o->probe_resolution), 32, 1024);
        }

        const JsonValue* volume = json_object_get(entry, "probe_volume");

        if (volume)
        {
            const JsonValue* levels = json_object_get(volume, "levels");
            o->probe_volume = SDL_clamp(json_int(json_object_get(volume, "type"), SCENE_PROBE_VOLUME_LOCAL), SCENE_PROBE_VOLUME_LOCAL, SCENE_PROBE_VOLUME_WORLD);
            read_floats(json_object_get(volume, "size"), o->probe_volume_size, 3);
            o->probe_volume_override = json_int(json_object_get(volume, "override"), 0) != 0;
            o->probe_volume_levels[0] = SDL_clamp(json_int(json_array_get(levels, 0), o->probe_volume_levels[0]), 0, BAKE_MAX_PROBE_LEVELS - 1);
            o->probe_volume_levels[1] = SDL_clamp(json_int(json_array_get(levels, 1), o->probe_volume_levels[1]), o->probe_volume_levels[0], BAKE_MAX_PROBE_LEVELS - 1);
        }

        const JsonValue* physics = json_object_get(entry, "physics");

        if (physics)
        {
            o->body_type = json_int(json_object_get(physics, "body"), SCENE_BODY_NONE);
            o->collider = json_int(json_object_get(physics, "collider"), SCENE_COLLIDER_AUTO);
            o->is_2d = json_int(json_object_get(physics, "is_2d"), o->is_2d);
            o->density = (float)json_number(json_object_get(physics, "density"), o->density);
            o->friction = (float)json_number(json_object_get(physics, "friction"), o->friction);
            o->restitution = (float)json_number(json_object_get(physics, "restitution"), o->restitution);
            read_string(physics, "material", o->physics_material, sizeof(o->physics_material));
            o->layer = json_int(json_object_get(physics, "layer"), 0);
            o->is_trigger = json_int(json_object_get(physics, "trigger"), 0) != 0;
        }

        read_scripts(json_object_get(entry, "scripts"), o);

        // Scenes from before scripts.
        if (json_int(json_object_get(physics, "character"), 0) && !scene_object_find_script(o, CHARACTER_SCRIPT))
        {
            scene_object_add_script(o, CHARACTER_SCRIPT);
            o->body_type = SCENE_BODY_NONE;
        }

        const JsonValue* audio = json_object_get(entry, "audio");

        if (audio)
        {
            read_string(audio, "clip", o->audio, sizeof(o->audio));
            o->audio_volume = (float)json_number(json_object_get(audio, "volume"), o->audio_volume);
            o->audio_loop = json_int(json_object_get(audio, "loop"), 0);
            o->audio_autoplay = json_int(json_object_get(audio, "autoplay"), 0);
            o->audio_is_music = json_int(json_object_get(audio, "music"), 0);
            o->audio_3d = json_int(json_object_get(audio, "spatial"), 0);
        }
    }

    json_destroy(root);

    DEBUG_LOG("[scene] loaded \"%s\" (%d objects)\n", path, scene->count);

    return 1;
}
