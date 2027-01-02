#include "meshedit/edit_mesh_geometry.h"

#include <SDL3/SDL.h>

#include "assets/asset_database.h"
#include "assets/builtin_materials.h"

void edit_mesh_geometry_create(const EditMesh* mesh, EditMeshGeometry* out)
{
    // Corners and triangles : a face of n vertices has n corners (flat shading : nothing's shared
    // between faces) and n - 2 triangles.
    int corner_count = mesh->loop_count;
    int index_capacity = 0;

    for (int f = 0; f < mesh->face_count; f++)
    {
        index_capacity += (mesh->faces[f].count - 2) * 3;
    }

    MeshVertex* vertices = SDL_malloc(sizeof(MeshVertex) * (size_t)SDL_max(1, corner_count));
    uint32_t* indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, index_capacity));
    int* vertex_faces = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, corner_count));
    int* triangles = SDL_malloc(sizeof(int) * 3 * (size_t)SDL_max(1, corner_count));
    int vertex_count = 0;
    int index_count = 0;

    LevelMeshPart* parts = SDL_malloc(sizeof(LevelMeshPart) * (size_t)SDL_max(1, mesh->material_count));
    int part_count = 0;

    // One part per material : its faces' triangles, one after the other.
    for (int material = 0; material < mesh->material_count; material++)
    {
        int first = index_count;
        float color[3];
        asset_material_color(mesh->materials[material], color);

        for (int f = 0; f < mesh->face_count; f++)
        {
            const EditFace* face = &mesh->faces[f];

            if (face->style.material != material)
            {
                continue;
            }

            float normal[3];
            float u[4];
            float v[4];
            edit_mesh_face_normal(mesh, f, normal);
            edit_mesh_texture_axes(mesh, f, u, v);

            // The tangent follows u ; its sign says whether v runs along normal x tangent or against it.
            float tangent[3] = { u[0], u[1], u[2] };
            float length = SDL_sqrtf(tangent[0] * tangent[0] + tangent[1] * tangent[1] + tangent[2] * tangent[2]);

            if (length > 1e-9f)
            {
                tangent[0] /= length;
                tangent[1] /= length;
                tangent[2] /= length;
            }

            float bitangent[3] = {
                normal[1] * tangent[2] - normal[2] * tangent[1],
                normal[2] * tangent[0] - normal[0] * tangent[2],
                normal[0] * tangent[1] - normal[1] * tangent[0]
            };
            float sign = bitangent[0] * v[0] + bitangent[1] * v[1] + bitangent[2] * v[2] < 0.0f ? -1.0f : 1.0f;

            int base = vertex_count;

            for (int i = 0; i < face->count; i++)
            {
                const float* p = edit_mesh_position(mesh, mesh->loops[face->first + i]);
                vertex_faces[vertex_count] = f;
                MeshVertex* vertex = &vertices[vertex_count++];
                vertex->x = p[0];
                vertex->y = p[1];
                vertex->z = p[2];
                vertex->nx = normal[0];
                vertex->ny = normal[1];
                vertex->nz = normal[2];
                vertex->r = color[0];
                vertex->g = color[1];
                vertex->b = color[2];
                vertex->a = 1.0f;
                vertex->u = p[0] * u[0] + p[1] * u[1] + p[2] * u[2] + u[3];
                vertex->v = p[0] * v[0] + p[1] * v[1] + p[2] * v[2] + v[3];
                vertex->tx = tangent[0];
                vertex->ty = tangent[1];
                vertex->tz = tangent[2];
                vertex->tw = sign;
            }

            int count = edit_mesh_triangulate_face(mesh, f, triangles);

            for (int t = 0; t < count * 3; t++)
            {
                indices[index_count++] = (uint32_t)(base + triangles[t]);
            }
        }

        if (index_count > first)
        {
            LevelMeshPart* part = &parts[part_count++];
            part->first_index = first;
            part->index_count = index_count - first;
            part->material = mesh->materials[material];
            part->tool = asset_is_tool_material(mesh->materials[material]);
        }
    }

    out->parts = parts;
    out->part_count = part_count;
    out->vertices = vertices;
    out->vertex_count = vertex_count;
    out->indices = indices;
    out->index_count = index_count;
    out->vertex_faces = vertex_faces;
    edit_mesh_bounds(mesh, out->bounds);

    SDL_free(triangles);
}

void edit_mesh_geometry_free(EditMeshGeometry* geometry)
{
    SDL_free(geometry->parts);
    SDL_free(geometry->vertices);
    SDL_free(geometry->indices);
    SDL_free(geometry->vertex_faces);
    SDL_zerop(geometry);
}

uint32_t edit_mesh_geometry_shape(const EditMeshGeometry* geometry)
{
    // As edit_mesh_to_json() writes them. Writing that many numbers takes time, and this is done at each change : some of
    // a large mesh's are skipped.
    enum { MAX_VERTICES = 2000 };
    int step = (geometry->vertex_count + MAX_VERTICES - 1) / MAX_VERTICES;
    uint32_t hash = 2166136261u ^ (uint32_t)geometry->vertex_count;

    for (int v = 0; v < geometry->vertex_count; v += step)
    {
        const MeshVertex* vertex = &geometry->vertices[v];
        char text[64];
        SDL_snprintf(text, sizeof(text), "%.7g %.7g %.7g", vertex->x, vertex->y, vertex->z);

        for (const char* c = text; *c; c++)
        {
            hash = (hash ^ (uint8_t)*c) * 16777619u;
        }
    }

    return hash;
}
