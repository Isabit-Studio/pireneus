#include "meshedit/edit_mesh_gpu.h"

#include <SDL3/SDL.h>

#include "meshedit/edit_mesh.h"

// With two frames in flight, a mesh last drawn three frames ago is no longer read by the GPU.
#define RETIRE_DELAY 3

typedef struct
{
    uint32_t handle;
    const EditMesh* source; // with its revision : what the GPU mesh was built from
    uint32_t revision;
    int last_used;
    EditMeshGpu gpu;
} Entry;

typedef struct
{
    Mesh* mesh;
    int frame;
} Retired;

static Entry* entries;
static int entry_count;
static int entry_capacity;
static Retired* retired;
static int retired_count;
static int retired_capacity;
static int frame_number;

static void retire(Mesh* mesh)
{
    if (!mesh)
    {
        return;
    }

    if (retired_count == retired_capacity)
    {
        retired_capacity = SDL_max(16, retired_capacity * 2);
        retired = SDL_realloc(retired, sizeof(Retired) * (size_t)retired_capacity);
    }

    retired[retired_count].mesh = mesh;
    retired[retired_count].frame = frame_number;
    retired_count++;
}

static void build(Entry* entry, const EditMesh* mesh)
{
    EditMeshGpu* gpu = &entry->gpu;
    EditMeshGeometry* geometry = &gpu->geometry;
    edit_mesh_geometry_create(mesh, geometry);

    gpu->level.mesh = geometry->index_count > 0 ? create_mesh(geometry->vertices, geometry->vertex_count, geometry->indices, geometry->index_count) : NULL;
    gpu->level.vertex_count = geometry->vertex_count;
    gpu->level.parts = geometry->parts;
    gpu->level.part_count = geometry->part_count;
    gpu->level.shape = edit_mesh_geometry_shape(geometry);
    SDL_memcpy(gpu->level.bounds, geometry->bounds, sizeof(gpu->level.bounds));
}

const EditMeshGpu* edit_mesh_gpu_get(uint32_t handle)
{
    const EditMesh* mesh = edit_mesh_store_get(handle);

    if (!mesh)
    {
        return NULL;
    }

    Entry* entry = NULL;

    for (int i = 0; i < entry_count && !entry; i++)
    {
        if (entries[i].handle == handle)
        {
            entry = &entries[i];
        }
    }

    if (entry && entry->source == mesh && entry->revision == mesh->revision)
    {
        entry->last_used = frame_number;
        return &entry->gpu;
    }

    if (!entry)
    {
        if (entry_count == entry_capacity)
        {
            entry_capacity = SDL_max(64, entry_capacity * 2);
            entries = SDL_realloc(entries, sizeof(Entry) * (size_t)entry_capacity);
        }

        entry = &entries[entry_count++];
        SDL_zerop(entry);
        entry->handle = handle;
    }
    else
    {
        retire(entry->gpu.level.mesh);
        edit_mesh_geometry_free(&entry->gpu.geometry);
        SDL_zero(entry->gpu);
    }

    entry->source = mesh;
    entry->revision = mesh->revision;
    entry->last_used = frame_number;
    build(entry, mesh);

    return &entry->gpu;
}

void edit_mesh_gpu_end_frame(void)
{
    frame_number++;

    int kept = 0;

    for (int i = 0; i < entry_count; i++)
    {
        if (frame_number - entries[i].last_used > RETIRE_DELAY)
        {
            retire(entries[i].gpu.level.mesh);
            edit_mesh_geometry_free(&entries[i].gpu.geometry);
        }
        else
        {
            entries[kept++] = entries[i];
        }
    }

    entry_count = kept;
    kept = 0;

    for (int i = 0; i < retired_count; i++)
    {
        if (frame_number - retired[i].frame > RETIRE_DELAY)
        {
            destroy_mesh(retired[i].mesh);
        }
        else
        {
            retired[kept++] = retired[i];
        }
    }

    retired_count = kept;
}

void edit_mesh_gpu_clear(void)
{
    for (int i = 0; i < entry_count; i++)
    {
        if (entries[i].gpu.level.mesh)
        {
            destroy_mesh(entries[i].gpu.level.mesh);
        }

        edit_mesh_geometry_free(&entries[i].gpu.geometry);
    }

    for (int i = 0; i < retired_count; i++)
    {
        destroy_mesh(retired[i].mesh);
    }

    SDL_free(entries);
    SDL_free(retired);
    entries = NULL;
    retired = NULL;
    entry_count = entry_capacity = 0;
    retired_count = retired_capacity = 0;
}
