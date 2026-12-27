#include "assets/material_file.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "json/json.h"

void material_default(MaterialAsset* material)
{
    SDL_zerop(material);
    material->base_color[0] = material->base_color[1] = material->base_color[2] = material->base_color[3] = 1.0f;
    material->roughness = 0.5f;
    material->normal_scale = 1.0f;
    material->occlusion_strength = 1.0f;
    material->uv_scale[0] = material->uv_scale[1] = 1.0f;
}

void physics_material_default(PhysicsMaterial* material)
{
    // The same as a new scene object's.
    material->density = 1.0f;
    material->friction = 0.6f;
    material->restitution = 0.0f;
}

static JsonValue* load_json(const char* path)
{
    char* text = SDL_LoadFile(path, NULL);

    if (!text)
    {
        printf("Could not read material '%s': %s\n", path, SDL_GetError());
        return NULL;
    }

    JsonValue* root = json_parse(text);
    SDL_free(text);

    if (!root)
    {
        printf("Material '%s' is not valid JSON.\n", path);
    }

    return root;
}

static int save_text(const char* path, const char* text)
{
    if (!SDL_SaveFile(path, text, SDL_strlen(text)))
    {
        printf("Could not save material '%s': %s\n", path, SDL_GetError());
        return 0;
    }

    return 1;
}

static void read_float(const JsonValue* root, const char* key, float* out)
{
    *out = (float)json_number(json_object_get(root, key), *out);
}

static void read_floats(const JsonValue* root, const char* key, float* out, int count)
{
    const JsonValue* array = json_object_get(root, key);

    for (int i = 0; i < count; i++)
    {
        out[i] = (float)json_number(json_array_get(array, (size_t)i), out[i]);
    }
}

static void read_path(const JsonValue* root, const char* key, char out[MATERIAL_PATH_SIZE])
{
    SDL_snprintf(out, MATERIAL_PATH_SIZE, "%s", json_string(json_object_get(root, key), ""));
}

int material_load(MaterialAsset* material, const char* path)
{
    JsonValue* root = load_json(path);

    if (!root)
    {
        return 0;
    }

    material_default(material);
    read_floats(root, "base_color", material->base_color, 4);
    read_floats(root, "emissive", material->emissive, 3);
    read_float(root, "metallic", &material->metallic);
    read_float(root, "roughness", &material->roughness);
    read_float(root, "normal_scale", &material->normal_scale);
    read_float(root, "occlusion_strength", &material->occlusion_strength);
    read_float(root, "alpha_cutoff", &material->alpha_cutoff);
    material->normal_y_down = json_int(json_object_get(root, "normal_y_down"), 0) != 0;
    read_floats(root, "uv_scale", material->uv_scale, 2);
    read_floats(root, "uv_offset", material->uv_offset, 2);
    read_path(root, "albedo", material->albedo_texture);
    read_path(root, "normal", material->normal_texture);
    read_path(root, "metallic_roughness", material->metallic_roughness_texture);
    read_path(root, "emissive_map", material->emissive_texture);
    read_path(root, "occlusion", material->occlusion_texture);
    json_destroy(root);

    return 1;
}

// A path as JSON text, quotes included.
static const char* quote(const char* path, char out[MATERIAL_PATH_SIZE * 2 + 2])
{
    size_t n = 0;
    out[n++] = '"';

    for (const char* c = path; *c && n < MATERIAL_PATH_SIZE * 2 - 1; c++)
    {
        if (*c == '"' || *c == '\\')
        {
            out[n++] = '\\';
        }

        out[n++] = *c;
    }

    out[n++] = '"';
    out[n] = '\0';

    return out;
}

int material_save(const MaterialAsset* m, const char* path)
{
    char albedo[MATERIAL_PATH_SIZE * 2 + 2];
    char normal[MATERIAL_PATH_SIZE * 2 + 2];
    char metallic_roughness[MATERIAL_PATH_SIZE * 2 + 2];
    char emissive[MATERIAL_PATH_SIZE * 2 + 2];
    char occlusion[MATERIAL_PATH_SIZE * 2 + 2];
    char text[4096];

    SDL_snprintf(text, sizeof(text),
        "{\n"
        "  \"base_color\": [%g, %g, %g, %g],\n"
        "  \"emissive\": [%g, %g, %g],\n"
        "  \"metallic\": %g,\n"
        "  \"roughness\": %g,\n"
        "  \"normal_scale\": %g,\n"
        "  \"occlusion_strength\": %g,\n"
        "  \"alpha_cutoff\": %g,\n"
        "  \"normal_y_down\": %d,\n"
        "  \"uv_scale\": [%g, %g],\n"
        "  \"uv_offset\": [%g, %g],\n"
        "  \"albedo\": %s,\n"
        "  \"normal\": %s,\n"
        "  \"metallic_roughness\": %s,\n"
        "  \"emissive_map\": %s,\n"
        "  \"occlusion\": %s\n"
        "}\n",
        m->base_color[0], m->base_color[1], m->base_color[2], m->base_color[3], m->emissive[0], m->emissive[1], m->emissive[2],
        m->metallic, m->roughness, m->normal_scale, m->occlusion_strength, m->alpha_cutoff, m->normal_y_down,
        m->uv_scale[0], m->uv_scale[1], m->uv_offset[0], m->uv_offset[1],
        quote(m->albedo_texture, albedo), quote(m->normal_texture, normal), quote(m->metallic_roughness_texture, metallic_roughness),
        quote(m->emissive_texture, emissive), quote(m->occlusion_texture, occlusion));

    return save_text(path, text);
}

int physics_material_load(PhysicsMaterial* material, const char* path)
{
    JsonValue* root = load_json(path);

    if (!root)
    {
        return 0;
    }

    physics_material_default(material);
    read_float(root, "density", &material->density);
    read_float(root, "friction", &material->friction);
    read_float(root, "restitution", &material->restitution);
    json_destroy(root);

    return 1;
}

int physics_material_save(const PhysicsMaterial* material, const char* path)
{
    char text[256];
    SDL_snprintf(text, sizeof(text), "{\n  \"density\": %g,\n  \"friction\": %g,\n  \"restitution\": %g\n}\n",
        material->density, material->friction, material->restitution);

    return save_text(path, text);
}
