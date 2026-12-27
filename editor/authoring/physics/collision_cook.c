#include "physics/collision_cook.h"

#include <SDL3/SDL.h>
#include <box3d/box3d.h>
#include <box3d/collision.h>

// Box3D numbers a hull's half-edges on 8 bits. A closed mesh of V vertices has at most 6 * V - 12 of them : with 44, every
// hull fits.
#define MAX_HULL_VERTICES 44

static void* cook(const b3Vec3* points, int point_count, const int32_t* indices, int index_count, CollisionKind kind)
{
    if (kind == COLLISION_HULL)
    {
        // Every vertex : the hull builder keeps the ones that matter, up to the limit.
        return point_count > 0 ? b3CreateHull(points, point_count, MAX_HULL_VERTICES) : NULL;
    }

    b3MeshDef def;
    SDL_zero(def);
    def.vertices = (b3Vec3*)points;
    def.indices = (int32_t*)indices;
    def.vertexCount = point_count;
    def.triangleCount = index_count / 3;
    def.weldVertices = true;
    def.weldTolerance = 1e-4f;
    def.identifyEdges = true;

    return index_count >= 3 ? b3CreateMesh(&def, NULL, 0) : NULL;
}

void* collision_cook_model(const ModelData* model, CollisionKind kind)
{
    b3Vec3* points = SDL_malloc(sizeof(b3Vec3) * (size_t)SDL_max(1, model->vertex_count));

    for (int i = 0; i < model->vertex_count; i++)
    {
        points[i].x = model->vertices[i].x;
        points[i].y = model->vertices[i].y;
        points[i].z = model->vertices[i].z;
    }

    void* data = cook(points, model->vertex_count, (const int32_t*)model->indices, model->index_count, kind);
    SDL_free(points);

    return data;
}

void* collision_cook_edit_mesh(const EditMesh* mesh, CollisionKind kind)
{
    b3Vec3* points = SDL_malloc(sizeof(b3Vec3) * (size_t)SDL_max(1, mesh->vertex_count));
    int32_t* indices = NULL;
    int index_count = 0;

    for (int i = 0; i < mesh->vertex_count; i++)
    {
        const float* p = edit_mesh_position(mesh, i);
        points[i].x = p[0];
        points[i].y = p[1];
        points[i].z = p[2];
    }

    if (kind == COLLISION_MESH)
    {
        int capacity = 0;

        for (int f = 0; f < mesh->face_count; f++)
        {
            capacity += (mesh->faces[f].count - 2) * 3;
        }

        indices = SDL_malloc(sizeof(int32_t) * (size_t)SDL_max(1, capacity));
        int* corners = SDL_malloc(sizeof(int) * 3 * (size_t)SDL_max(1, mesh->loop_count));

        for (int f = 0; f < mesh->face_count; f++)
        {
            int triangles = edit_mesh_triangulate_face(mesh, f, corners);

            for (int t = 0; t < triangles * 3; t++)
            {
                indices[index_count++] = edit_mesh_face_vertex(mesh, f, corners[t]);
            }
        }

        SDL_free(corners);
    }

    void* data = cook(points, mesh->vertex_count, indices, index_count, kind);
    SDL_free(points);
    SDL_free(indices);

    return data;
}

size_t collision_size(const void* data, CollisionKind kind)
{
    return (size_t)(kind == COLLISION_HULL ? ((const b3HullData*)data)->byteCount : ((const b3MeshData*)data)->byteCount);
}

void collision_free(void* data, CollisionKind kind)
{
    if (!data)
    {
        return;
    }

    if (kind == COLLISION_HULL)
    {
        b3DestroyHull(data);
    }
    else
    {
        b3DestroyMesh(data);
    }
}
