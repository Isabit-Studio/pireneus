#include "physics/physics_terrain.h"

#include <SDL3/SDL.h>

#include "debug.h"
#include "jobs/jobs.h"
#include "terrain/terrain_mesh.h"

typedef struct
{
    b3ShapeId shape;
    b3MeshData* mesh;        // NULL : no shape. It must outlive it
    uint32_t revision;       // the chunk's, when it was made ; 0 : never
} ChunkShape;

struct TerrainShapes
{
    b3BodyId body;
    b3ShapeDef def;
    b3Vec3 scale;
    uint32_t revision;
    int chunk_count;
    ChunkShape* chunks;
};

typedef struct
{
    const Terrain* terrain;
    const int* chunks;
    b3MeshData** meshes;
} Build;

static void build_meshes(void* context, int begin, int end)
{
    const Build* build = context;

    for (int i = begin; i < end; i++)
    {
        TerrainMesh mesh;
        build->meshes[i] = NULL;

        if (!terrain_mesh_build(build->terrain, build->chunks[i], TERRAIN_MESH_COLLISION, &mesh))
        {
            continue;
        }

        b3Vec3* points = SDL_malloc(sizeof(b3Vec3) * (size_t)mesh.vertex_count);

        if (points)
        {
            for (int v = 0; v < mesh.vertex_count; v++)
            {
                points[v].x = mesh.vertices[v].x;
                points[v].y = mesh.vertices[v].y;
                points[v].z = mesh.vertices[v].z;
            }

            b3MeshDef def;
            SDL_zero(def);
            def.vertices = points;
            def.indices = (int32_t*)mesh.indices;
            def.vertexCount = mesh.vertex_count;
            def.triangleCount = mesh.index_count / 3;
            def.identifyEdges = true;
            def.useMedianSplit = true;
            build->meshes[i] = b3CreateMesh(&def, NULL, 0);
            SDL_free(points);
        }

        terrain_mesh_free(&mesh);
    }
}

// Nothing tells what a shape was touching once it's gone.
static void end_contacts(b3ShapeId shape, void (*on_end)(void* context, b3ShapeId a, b3ShapeId b), void* context)
{
    int capacity = on_end ? b3Shape_GetContactCapacity(shape) : 0;
    b3ContactData* contacts = capacity > 0 ? SDL_malloc(sizeof(b3ContactData) * (size_t)capacity) : NULL;
    int count = contacts ? b3Shape_GetContactData(shape, contacts, capacity) : 0;

    for (int i = 0; i < count; i++)
    {
        if (contacts[i].manifoldCount > 0)
        {
            on_end(context, contacts[i].shapeIdA, contacts[i].shapeIdB);
        }
    }

    SDL_free(contacts);
}

void terrain_shapes_update(TerrainShapes* shapes, const Terrain* terrain, void (*on_end)(void* context, b3ShapeId a, b3ShapeId b), void* context)
{
    if (shapes->revision == terrain->revision || shapes->chunk_count != terrain_chunk_count(terrain))
    {
        return;
    }

    int* changed = SDL_malloc(sizeof(int) * (size_t)shapes->chunk_count);
    b3MeshData** meshes = SDL_calloc((size_t)shapes->chunk_count, sizeof(b3MeshData*));
    int count = 0;

    if (!changed || !meshes)
    {
        SDL_free(changed);
        SDL_free(meshes);
        return;
    }

    for (int i = 0; i < shapes->chunk_count; i++)
    {
        if (shapes->chunks[i].revision != terrain->data[i].revision)
        {
            if (shapes->chunks[i].mesh || terrain_chunk_has_surface(terrain, i))
            {
                changed[count++] = i;
            }

            shapes->chunks[i].revision = terrain->data[i].revision;
        }
    }

    Build build = { terrain, changed, meshes };
    jobs_parallel_for(count, 1, build_meshes, &build);

    for (int i = 0; i < count; i++)
    {
        ChunkShape* chunk = &shapes->chunks[changed[i]];

        if (chunk->mesh)
        {
            end_contacts(chunk->shape, on_end, context);
            b3DestroyShape(chunk->shape, false);
            b3DestroyMesh(chunk->mesh);
        }

        chunk->mesh = meshes[i];

        if (chunk->mesh)
        {
            chunk->shape = b3CreateMeshShape(shapes->body, &shapes->def, chunk->mesh, shapes->scale);
        }
    }

    shapes->revision = terrain->revision;
    SDL_free(changed);
    SDL_free(meshes);
}

TerrainShapes* terrain_shapes_create(const Terrain* terrain, b3BodyId body, const b3ShapeDef* def, b3Vec3 scale)
{
    TerrainShapes* shapes = SDL_calloc(1, sizeof(TerrainShapes));
    int count = terrain_chunk_count(terrain);
    ChunkShape* chunks = SDL_calloc((size_t)count, sizeof(ChunkShape));

    if (!shapes || !chunks)
    {
        SDL_free(shapes);
        SDL_free(chunks);
        return NULL;
    }

    Uint64 start = SDL_GetTicksNS();
    shapes->body = body;
    shapes->def = *def;
    shapes->scale = scale;
    shapes->chunk_count = count;
    shapes->chunks = chunks;
    terrain_shapes_update(shapes, terrain, NULL, NULL);
    DEBUG_LOG("[physics] terrain : %d chunks in %.1f ms\n", count, (double)(SDL_GetTicksNS() - start) / 1e6);
    (void)start;

    return shapes;
}

void terrain_shapes_destroy(TerrainShapes* shapes)
{
    if (!shapes)
    {
        return;
    }

    for (int i = 0; i < shapes->chunk_count; i++)
    {
        if (shapes->chunks[i].mesh)
        {
            b3DestroyMesh(shapes->chunks[i].mesh);
        }
    }

    SDL_free(shapes->chunks);
    SDL_free(shapes);
}
