#include "proxy/proxy_export.h"

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

// https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html
#define GLB_MAGIC 0x46546C67u  // "glTF"
#define GLB_JSON 0x4E4F534Au   // "JSON"
#define GLB_BINARY 0x004E4942u // "BIN"
#define GL_FLOAT 5126
#define GL_UNSIGNED_INT 5125
#define GL_ARRAY_BUFFER 34962
#define GL_ELEMENT_ARRAY_BUFFER 34963
#define MAX_VIEWS 8
#define MAX_JSON 16384

typedef struct
{
    SDL_IOStream* binary;    // in memory
    Sint64 offsets[MAX_VIEWS];
    Sint64 sizes[MAX_VIEWS];
    int targets[MAX_VIEWS];  // 0 : none, for images
    int view_count;
    char json[MAX_JSON];
    int json_length;
} Glb;

static void add_json(Glb* glb, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    size_t left = sizeof(glb->json) - (size_t)glb->json_length;
    int length = SDL_vsnprintf(glb->json + glb->json_length, left, format, arguments);
    glb->json_length += SDL_min(length, (int)left - 1);
    va_end(arguments);
}

static void add_text(Glb* glb, const char* text)
{
    add_json(glb, "\"");

    for (const char* c = text; *c; c++)
    {
        if ((unsigned char)*c >= 0x20)
        {
            add_json(glb, *c == '"' || *c == '\\' ? "\\%c" : "%c", *c);
        }
    }

    add_json(glb, "\"");
}

// Returns its number. Each one starts where what it holds may be read from : on 4 bytes.
static int begin_view(Glb* glb, int target)
{
    static const uint8_t zeros[4];
    Sint64 offset = SDL_TellIO(glb->binary);
    SDL_WriteIO(glb->binary, zeros, (size_t)(-offset & 3));
    glb->offsets[glb->view_count] = (offset + 3) & ~(Sint64)3;
    glb->targets[glb->view_count] = target;
    return glb->view_count++;
}

static void end_view(Glb* glb, int view)
{
    glb->sizes[view] = SDL_TellIO(glb->binary) - glb->offsets[view];
}

static void add_floats(Glb* glb, const ProxyMesh* mesh, size_t offset, int count)
{
    int view = begin_view(glb, GL_ARRAY_BUFFER);

    for (int v = 0; v < mesh->vertex_count; v++)
    {
        SDL_WriteIO(glb->binary, (const uint8_t*)&mesh->vertices[v] + offset, sizeof(float) * (size_t)count);
    }

    end_view(glb, view);
}

// 0 if it couldn't be.
static int add_image(Glb* glb, const ProxyMesh* mesh, const uint8_t* pixels, int has_alpha)
{
    int view = begin_view(glb, 0);
    SDL_Surface* surface = SDL_CreateSurfaceFrom(mesh->width, mesh->height, SDL_PIXELFORMAT_RGBA32, (void*)pixels, mesh->width * 4);
    SDL_Surface* opaque = surface && !has_alpha ? SDL_ConvertSurface(surface, SDL_PIXELFORMAT_RGB24) : NULL; // a smaller file
    int written = surface && (has_alpha || opaque) && IMG_SavePNG_IO(opaque ? opaque : surface, glb->binary, false);
    SDL_DestroySurface(opaque);
    SDL_DestroySurface(surface);
    SDL_SeekIO(glb->binary, 0, SDL_IO_SEEK_END);
    end_view(glb, view);
    return written;
}

static void add_material(Glb* glb, const ProxyMesh* mesh, const char* name, int is_cutout)
{
    add_json(glb, "{\"name\":");
    add_text(glb, name);
    add_json(glb, ",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},\"metallicRoughnessTexture\":{\"index\":2}},"
        "\"normalTexture\":{\"index\":1},\"occlusionTexture\":{\"index\":2}");

    if (mesh->emissive)
    {
        add_json(glb, ",\"emissiveTexture\":{\"index\":3},\"emissiveFactor\":[1,1,1]");

        if (mesh->emissive_scale > 1.0f)
        {
            add_json(glb, ",\"extensions\":{\"KHR_materials_emissive_strength\":{\"emissiveStrength\":%.6g}}", mesh->emissive_scale);
        }
    }

    add_json(glb, is_cutout ? ",\"alphaMode\":\"MASK\",\"alphaCutoff\":0.5,\"doubleSided\":true}" : "}");
}

static void write_json(Glb* glb, const ProxyMesh* mesh, const char* name)
{
    int opaque = mesh->opaque_index_count;
    int cutout = mesh->index_count - opaque;
    int image_count = mesh->emissive ? 4 : 3;
    int written = 0;
    add_json(glb, "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Pireneus\"},");

    if (mesh->emissive && mesh->emissive_scale > 1.0f)
    {
        add_json(glb, "\"extensionsUsed\":[\"KHR_materials_emissive_strength\"],");
    }

    add_json(glb, "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0,\"name\":");
    add_text(glb, name);
    add_json(glb, "}],\"meshes\":[{\"name\":");
    add_text(glb, name);
    add_json(glb, ",\"primitives\":[");

    for (int p = 0; p < 2; p++)
    {
        if ((p == 0 ? opaque : cutout) > 0)
        {
            add_json(glb, "%s{\"attributes\":{\"POSITION\":0,\"NORMAL\":1,\"TANGENT\":2,\"TEXCOORD_0\":3},\"indices\":%d,\"material\":%d}",
                written ? "," : "", 4 + written, written);
            written++;
        }
    }

    // The accessors : one per view of the vertices, then one per primitive, in the same view.
    static const struct { const char* type; int components; } attributes[] = { { "VEC3", 3 }, { "VEC3", 3 }, { "VEC4", 4 }, { "VEC2", 2 } };
    add_json(glb, "]}],\"accessors\":[");

    for (int i = 0; i < 4; i++)
    {
        add_json(glb, "%s{\"bufferView\":%d,\"componentType\":%d,\"count\":%d,\"type\":\"%s\"", i ? "," : "", i, GL_FLOAT, mesh->vertex_count, attributes[i].type);

        if (i == 0)
        {
            add_json(glb, ",\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]", mesh->bounds[0], mesh->bounds[1], mesh->bounds[2],
                mesh->bounds[3], mesh->bounds[4], mesh->bounds[5]);
        }

        add_json(glb, "}");
    }

    for (int p = 0; p < 2; p++)
    {
        int count = p == 0 ? opaque : cutout;

        if (count > 0)
        {
            add_json(glb, ",{\"bufferView\":4,\"byteOffset\":%d,\"componentType\":%d,\"count\":%d,\"type\":\"SCALAR\"}", p == 0 ? 0 : opaque * 4, GL_UNSIGNED_INT, count);
        }
    }

    add_json(glb, "],\"materials\":[");

    if (opaque > 0)
    {
        add_material(glb, mesh, name, 0);
    }

    if (cutout > 0)
    {
        char cutout_name[128];
        SDL_snprintf(cutout_name, sizeof(cutout_name), "%.100s cutout", name);
        add_json(glb, opaque > 0 ? "," : "");
        add_material(glb, mesh, cutout_name, 1);
    }

    // Clamped : its charts go up to the borders.
    add_json(glb, "],\"samplers\":[{\"magFilter\":9729,\"minFilter\":9987,\"wrapS\":33071,\"wrapT\":33071}],\"textures\":[");

    for (int i = 0; i < image_count; i++)
    {
        add_json(glb, "%s{\"sampler\":0,\"source\":%d}", i ? "," : "", i);
    }

    add_json(glb, "],\"images\":[");

    for (int i = 0; i < image_count; i++)
    {
        static const char* const names[] = { "base color", "normal", "occlusion roughness metallic", "emissive" };
        add_json(glb, "%s{\"name\":\"%s\",\"mimeType\":\"image/png\",\"bufferView\":%d}", i ? "," : "", names[i], 5 + i);
    }

    add_json(glb, "],\"bufferViews\":[");

    for (int i = 0; i < glb->view_count; i++)
    {
        add_json(glb, "%s{\"buffer\":0,\"byteOffset\":%lld,\"byteLength\":%lld", i ? "," : "", (long long)glb->offsets[i], (long long)glb->sizes[i]);
        add_json(glb, glb->targets[i] ? ",\"target\":%d}" : "}", glb->targets[i]);
    }

    add_json(glb, "],\"buffers\":[{\"byteLength\":%lld}]}", (long long)((SDL_GetIOSize(glb->binary) + 3) & ~(Sint64)3));
}

static int write_file(Glb* glb, const char* path)
{
    static const char spaces[] = "   ";
    static const uint8_t zeros[4];
    SDL_PropertiesID properties = SDL_GetIOProperties(glb->binary);
    const void* binary = SDL_GetPointerProperty(properties, SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, NULL);
    Uint32 binary_size = (Uint32)SDL_GetIOSize(glb->binary);
    Uint32 json_size = (Uint32)glb->json_length;
    Uint32 json_padding = (0u - json_size) & 3u;
    Uint32 binary_padding = (0u - binary_size) & 3u;
    SDL_IOStream* file = binary ? SDL_IOFromFile(path, "wb") : NULL;

    if (!file)
    {
        return 0;
    }

    int written = SDL_WriteU32LE(file, GLB_MAGIC) && SDL_WriteU32LE(file, 2) &&
        SDL_WriteU32LE(file, 12 + 8 + json_size + json_padding + 8 + binary_size + binary_padding) &&
        SDL_WriteU32LE(file, json_size + json_padding) && SDL_WriteU32LE(file, GLB_JSON) &&
        SDL_WriteIO(file, glb->json, json_size) == json_size && SDL_WriteIO(file, spaces, json_padding) == json_padding &&
        SDL_WriteU32LE(file, binary_size + binary_padding) && SDL_WriteU32LE(file, GLB_BINARY) &&
        SDL_WriteIO(file, binary, binary_size) == binary_size && SDL_WriteIO(file, zeros, binary_padding) == binary_padding;
    written = SDL_CloseIO(file) && written;

    if (!written)
    {
        SDL_RemovePath(path);
    }

    return written;
}

int proxy_export_glb(const ProxyMesh* mesh, const char* name, const char* path)
{
    Glb* glb = SDL_calloc(1, sizeof(Glb));
    glb->binary = SDL_IOFromDynamicMem();
    add_floats(glb, mesh, offsetof(MeshVertex, x), 3);
    add_floats(glb, mesh, offsetof(MeshVertex, nx), 3);
    add_floats(glb, mesh, offsetof(MeshVertex, tx), 4);
    add_floats(glb, mesh, offsetof(MeshVertex, u), 2);

    int indices = begin_view(glb, GL_ELEMENT_ARRAY_BUFFER);
    SDL_WriteIO(glb->binary, mesh->indices, sizeof(uint32_t) * (size_t)mesh->index_count);
    end_view(glb, indices);

    int written = add_image(glb, mesh, mesh->base_color, mesh->index_count > mesh->opaque_index_count) && add_image(glb, mesh, mesh->normal, 0) &&
        add_image(glb, mesh, mesh->surface, 0) && (!mesh->emissive || add_image(glb, mesh, mesh->emissive, 0));

    if (written)
    {
        write_json(glb, mesh, name);
        written = glb->json_length < MAX_JSON - 1 && write_file(glb, path);
    }

    if (!written)
    {
        printf("Could not write '%s': %s\n", path, SDL_GetError());
    }

    SDL_CloseIO(glb->binary);
    SDL_free(glb);
    return written;
}
