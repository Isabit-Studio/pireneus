#include "hlod/hlod_file.h"

#include <stdio.h>

#include <SDL3/SDL.h>
#include <lz4.h>

#include "assets/pak.h"
#include "render/texture_compiler.h"

#define ALIGNMENT 16

struct HlodFile
{
    SDL_IOStream* stream;
    SDL_Mutex* mutex;        // of the stream's position
    HlodHeader* header;
};

// --- The file ---------------------------------------------------------------------------------------------------

HlodFile* hlod_file_open(const char* path)
{
    SDL_IOStream* stream = SDL_IOFromFile(path, "rb");
    HlodHeader header;

    if (!stream)
    {
        return NULL;
    }

    if (SDL_ReadIO(stream, &header, sizeof(header)) != sizeof(header) || SDL_memcmp(header.magic, HLOD_MAGIC, sizeof(header.magic)) != 0 ||
        header.layout != hlod_layout() || header.node_count < 0 || header.member_count < 0 ||
        (Sint64)hlod_header_size(&header) > SDL_GetIOSize(stream))
    {
        SDL_CloseIO(stream);
        return NULL;
    }

    size_t size = hlod_header_size(&header);
    HlodFile* file = SDL_calloc(1, sizeof(HlodFile));
    file->stream = stream;
    file->mutex = SDL_CreateMutex();
    file->header = SDL_malloc(size);
    *file->header = header;

    if (SDL_ReadIO(stream, file->header + 1, size - sizeof(header)) != size - sizeof(header) || !hlod_header_valid(file->header, size))
    {
        hlod_file_close(file);
        return NULL;
    }

    return file;
}

void hlod_file_close(HlodFile* file)
{
    if (file)
    {
        SDL_CloseIO(file->stream);
        SDL_DestroyMutex(file->mutex);
        SDL_free(file->header);
        SDL_free(file);
    }
}

const HlodHeader* hlod_file_header(const HlodFile* file)
{
    return file->header;
}

void* hlod_file_read_packed(HlodFile* file, int index)
{
    const HlodNode* node = &hlod_nodes(file->header)[index];

    if (node->kind != HLOD_NODE_PROXY)
    {
        return NULL;
    }

    void* packed = SDL_malloc((size_t)node->packed_size);
    SDL_LockMutex(file->mutex);
    int read = packed && SDL_SeekIO(file->stream, (Sint64)node->offset, SDL_IO_SEEK_SET) >= 0 &&
        SDL_ReadIO(file->stream, packed, (size_t)node->packed_size) == (size_t)node->packed_size;
    SDL_UnlockMutex(file->mutex);

    if (!read)
    {
        SDL_free(packed);
        return NULL;
    }

    return packed;
}

HlodMesh* hlod_file_read(HlodFile* file, int index)
{
    const HlodNode* node = &hlod_nodes(file->header)[index];
    void* packed = hlod_file_read_packed(file, index);
    HlodMesh* mesh = packed ? hlod_mesh_unpack(packed, (size_t)node->packed_size, (size_t)node->size) : NULL;
    SDL_free(packed);
    return mesh;
}

int hlod_file_write(const char* path, HlodHeader* header, void* const* packed)
{
    SDL_IOStream* stream = SDL_IOFromFile(path, "wb");

    if (!stream)
    {
        printf("Could not write '%s': %s\n", path, SDL_GetError());
        return 0;
    }

    HlodNode* nodes = (HlodNode*)(header + 1);
    uint64_t offset = hlod_header_size(header);

    for (int n = 0; n < header->node_count; n++)
    {
        nodes[n].offset = nodes[n].kind == HLOD_NODE_PROXY ? offset : 0;
        offset += nodes[n].kind == HLOD_NODE_PROXY ? nodes[n].packed_size : 0;
    }

    size_t size = hlod_header_size(header);
    int written = SDL_WriteIO(stream, header, size) == size;

    for (int n = 0; n < header->node_count && written; n++)
    {
        if (nodes[n].kind == HLOD_NODE_PROXY)
        {
            written = SDL_WriteIO(stream, packed[n], (size_t)nodes[n].packed_size) == (size_t)nodes[n].packed_size;
        }
    }

    written = SDL_CloseIO(stream) && written;

    if (!written)
    {
        printf("Could not write '%s': %s\n", path, SDL_GetError());
        SDL_RemovePath(path);
    }

    return written;
}

// --- A proxy ----------------------------------------------------------------------------------------------------

typedef struct
{
    uint8_t* data;
    size_t size;
    size_t capacity;
} Blob;

static uint64_t blob_add(Blob* blob, const void* data, size_t size)
{
    size_t offset = (blob->size + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);

    if (offset + size > blob->capacity)
    {
        blob->capacity = SDL_max(offset + size, blob->capacity * 2);
        blob->data = SDL_realloc(blob->data, blob->capacity);
    }

    SDL_memset(blob->data + blob->size, 0, offset - blob->size);
    SDL_memcpy(blob->data + offset, data, size);
    blob->size = offset + size;
    return offset;
}

static void add_texture(Blob* blob, const ProxyMesh* proxy, ProxyTextureSlot slot, HlodTexture* out)
{
    PbrImage image;
    size_t size;
    proxy_mesh_image(proxy, slot, &image);
    PakTexture* texture = texture_compile(&image, slot == PROXY_NORMAL, 1, &size);
    out->width = texture->width;
    out->height = texture->height;
    out->format = texture->format;
    out->mip_count = texture->mip_count;
    out->offset = blob_add(blob, texture + 1, size - sizeof(PakTexture));
    SDL_free(texture);
    pbr_image_free(&image);
}

HlodMesh* hlod_mesh_create(const ProxyMesh* proxy, size_t* out_size)
{
    Blob blob;
    HlodMesh mesh;
    SDL_zero(blob);
    SDL_zero(mesh);
    blob_add(&blob, &mesh, sizeof(mesh));
    mesh.vertex_count = proxy->vertex_count;
    mesh.index_count = proxy->index_count;
    mesh.opaque_index_count = proxy->opaque_index_count;
    mesh.tile_count = proxy->tile_count;
    mesh.emissive_scale = proxy->emissive_scale;
    mesh.vertices = blob_add(&blob, proxy->vertices, sizeof(MeshVertex) * (size_t)proxy->vertex_count);
    mesh.indices = blob_add(&blob, proxy->indices, sizeof(uint32_t) * (size_t)proxy->index_count);
    mesh.tiles = blob_add(&blob, proxy->tiles, sizeof(ProxyTile) * (size_t)proxy->tile_count);
    add_texture(&blob, proxy, PROXY_BASE_COLOR, &mesh.textures[HLOD_BASE_COLOR]);
    add_texture(&blob, proxy, PROXY_NORMAL, &mesh.textures[HLOD_NORMAL]);
    add_texture(&blob, proxy, PROXY_OCCLUSION, &mesh.textures[HLOD_SURFACE]);

    if (proxy->emissive)
    {
        add_texture(&blob, proxy, PROXY_EMISSIVE, &mesh.textures[HLOD_EMISSIVE]);
    }

    if (proxy->light)
    {
        HlodTexture* light = &mesh.textures[HLOD_LIGHT];
        light->width = proxy->light_width;
        light->height = proxy->light_height;
        light->format = GPU_FORMAT_RGBA16F;
        light->mip_count = 1;
        light->offset = blob_add(&blob, proxy->light, sizeof(uint16_t) * 4 * (size_t)proxy->light_width * (size_t)proxy->light_height);
        mesh.light_rects = blob_add(&blob, proxy->light_rects, sizeof(uint16_t) * 4 * (size_t)proxy->vertex_count);
    }

    SDL_memcpy(blob.data, &mesh, sizeof(mesh));
    *out_size = blob.size;
    return (HlodMesh*)blob.data;
}

static void* copy(const HlodMesh* mesh, uint64_t offset, size_t size)
{
    return SDL_memcpy(SDL_malloc(SDL_max((size_t)1, size)), (const uint8_t*)mesh + offset, size);
}

// A texture's first level, in RGBA8.
static uint8_t* read_texture(const HlodMesh* mesh, int slot)
{
    const HlodTexture* texture = &mesh->textures[slot];
    const uint8_t* data = (const uint8_t*)mesh + texture->offset;

    if (texture->format == GPU_FORMAT_RGBA8 || texture->format == GPU_FORMAT_RGBA8_SRGB)
    {
        return copy(mesh, texture->offset, (size_t)texture->width * (size_t)texture->height * 4);
    }

    return pbr_decode_bc((GpuFormat)texture->format, data, texture->width, texture->height);
}

int hlod_mesh_read(const HlodMesh* mesh, ProxyMesh* out)
{
    SDL_zerop(out);
    out->vertex_count = mesh->vertex_count;
    out->index_count = mesh->index_count;
    out->opaque_index_count = mesh->opaque_index_count;
    out->tile_count = mesh->tile_count;
    out->emissive_scale = mesh->emissive_scale;
    out->width = mesh->textures[HLOD_BASE_COLOR].width;
    out->height = mesh->textures[HLOD_BASE_COLOR].height;
    out->vertices = copy(mesh, mesh->vertices, sizeof(MeshVertex) * (size_t)mesh->vertex_count);
    out->indices = copy(mesh, mesh->indices, sizeof(uint32_t) * (size_t)mesh->index_count);
    out->tiles = copy(mesh, mesh->tiles, sizeof(ProxyTile) * (size_t)mesh->tile_count);
    out->base_color = read_texture(mesh, HLOD_BASE_COLOR);
    out->normal = read_texture(mesh, HLOD_NORMAL);
    out->surface = read_texture(mesh, HLOD_SURFACE);
    out->emissive = mesh->textures[HLOD_EMISSIVE].offset ? read_texture(mesh, HLOD_EMISSIVE) : NULL;

    if (mesh->textures[HLOD_LIGHT].offset)
    {
        const HlodTexture* light = &mesh->textures[HLOD_LIGHT];
        out->light_width = light->width;
        out->light_height = light->height;
        out->light = copy(mesh, light->offset, sizeof(uint16_t) * 4 * (size_t)light->width * (size_t)light->height);
        out->light_rects = copy(mesh, mesh->light_rects, sizeof(uint16_t) * 4 * (size_t)mesh->vertex_count);
    }

    if (!out->base_color || !out->normal || !out->surface)
    {
        proxy_mesh_free(out);
        return 0;
    }

    return 1;
}

void* hlod_mesh_pack(const HlodMesh* mesh, size_t size, size_t* out_packed_size)
{
    int capacity = LZ4_compressBound((int)size);
    void* packed = SDL_malloc((size_t)capacity);
    *out_packed_size = (size_t)LZ4_compress_default((const char*)mesh, packed, (int)size, capacity);
    return packed;
}

HlodMesh* hlod_mesh_unpack(const void* packed, size_t packed_size, size_t size)
{
    HlodMesh* mesh = SDL_malloc(size);

    if (mesh && LZ4_decompress_safe(packed, (char*)mesh, (int)packed_size, (int)size) != (int)size)
    {
        printf("Could not read an HLOD's proxy\n");
        SDL_free(mesh);
        return NULL;
    }

    return mesh;
}
