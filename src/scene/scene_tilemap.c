#include "scene/scene_tilemap.h"

#include <SDL3/SDL.h>

#include "renderer/render2d/render2d.h"

static Render2DTile* tiles; // the layer being drawn
static int tile_capacity;

void scene_tilemap_tileset_path(const char* map_path, const TiledMap* map, char* out, int out_size)
{
    const char* image = tiled_map_tileset_image(map);
    const char* slash = SDL_strrchr(map_path, '/');
    int folder = slash ? (int)(slash - map_path) + 1 : 0;

    // Up from the map's folder.
    while (SDL_strncmp(image, "../", 3) == 0 && folder > 0)
    {
        image += 3;
        folder--;

        while (folder > 0 && map_path[folder - 1] != '/')
        {
            folder--;
        }
    }

    SDL_snprintf(out, (size_t)out_size, "%.*s%s", folder, map_path, image);
}

// A tile's size : as tall as the object says, as wide as the map's are.
static void tile_size(const SceneObject* object, const TiledMap* map, float out[2])
{
    out[0] = object->tile_size * (float)tiled_map_tile_width(map) / (float)SDL_max(1, tiled_map_tile_height(map));
    out[1] = object->tile_size;
}

void scene_tilemap_size(const SceneObject* object, const TiledMap* map, float out_size[2])
{
    float tile[2];
    tile_size(object, map, tile);
    out_size[0] = tile[0] * (float)tiled_map_width(map);
    out_size[1] = tile[1] * (float)tiled_map_height(map);
}

int scene_tilemap_raycast(const SceneObject* object, const TiledMap* map, WorldPos origin, Vec3 direction, float out_tile[2])
{
    Mat4 to_local = mat4_inverse(scene_object_matrix(object, origin)); // from where the ray starts
    float a[4], b[4], size[2], tile[2];
    mat4_transform(to_local, 0.0f, 0.0f, 0.0f, 1.0f, a);
    mat4_transform(to_local, direction.x, direction.y, direction.z, 1.0f, b);

    float dz = b[2] - a[2];

    if (SDL_fabsf(dz) < 1e-9f)
    {
        return 0;
    }

    float t = -a[2] / dz;
    scene_tilemap_size(object, map, size);
    tile_size(object, map, tile);
    out_tile[0] = (a[0] + (b[0] - a[0]) * t + size[0] * 0.5f) / tile[0];
    out_tile[1] = (size[1] * 0.5f - a[1] - (b[1] - a[1]) * t) / tile[1];
    return t >= 0.0f;
}

// The tiles a view sees, as a range of columns and rows : where the rays through the window's corners meet the map.
static void visible_tiles(const SceneObject* object, const TiledMap* map, const SceneView* view, int range[4])
{
    Mat4 to_world = mat4_inverse(view->view_projection);
    float low[2] = { 1e30f, 1e30f };
    float high[2] = { -1e30f, -1e30f };
    int whole = 0;

    for (int c = 0; c < 4; c++)
    {
        float near_point[4], far_point[4], tile[2];
        float x = (c & 1) ? 1.0f : -1.0f;
        float y = (c & 2) ? 1.0f : -1.0f;
        mat4_transform(to_world, x, y, 0.0f, 1.0f, near_point);
        mat4_transform(to_world, x, y, 1.0f, 1.0f, far_point);
        Vec3 origin = vec3(near_point[0] / near_point[3], near_point[1] / near_point[3], near_point[2] / near_point[3]);
        Vec3 end = vec3(far_point[0] / far_point[3], far_point[1] / far_point[3], far_point[2] / far_point[3]);

        if (!scene_tilemap_raycast(object, map, world_add(view->origin, origin), vec3_sub(end, origin), tile))
        {
            whole = 1; // the horizon is in view
            break;
        }

        for (int a = 0; a < 2; a++)
        {
            low[a] = SDL_min(low[a], tile[a]);
            high[a] = SDL_max(high[a], tile[a]);
        }
    }

    int size[2] = { tiled_map_width(map), tiled_map_height(map) };

    for (int a = 0; a < 2; a++)
    {
        // A tile more on every side, for layers at another depth.
        range[a] = whole ? 0 : (int)SDL_clamp(SDL_floorf(low[a]) - 1.0f, 0.0f, (float)size[a]);
        range[a + 2] = whole ? size[a] : (int)SDL_clamp(SDL_ceilf(high[a]) + 1.0f, 0.0f, (float)size[a]);
    }
}

void scene_tilemap_add(const SceneObject* object, const TiledMap* map, Texture* tileset, int tileset_width, int tileset_height,
    const SceneView* view, uint32_t layer_mask)
{
    int columns = tiled_map_tileset_columns(map);

    if (!tileset || columns <= 0 || tileset_width <= 0 || tileset_height <= 0)
    {
        return;
    }

    int range[4];
    visible_tiles(object, map, view, range);
    int capacity = (range[2] - range[0]) * (range[3] - range[1]);

    if (capacity <= 0)
    {
        return;
    }

    if (capacity > tile_capacity)
    {
        SDL_free(tiles);
        tiles = SDL_malloc(sizeof(Render2DTile) * (size_t)capacity);
        tile_capacity = tiles ? capacity : 0;

        if (!tiles)
        {
            return;
        }
    }

    float tile[2], size[2];
    tile_size(object, map, tile);
    scene_tilemap_size(object, map, size);

    int width = tiled_map_width(map);
    float left = -size[0] * 0.5f;
    float top = size[1] * 0.5f;
    float pixels[2] = { (float)tiled_map_tile_width(map), (float)tiled_map_tile_height(map) };
    int margin = tiled_map_tileset_margin(map);
    int step_x = tiled_map_tile_width(map) + tiled_map_tileset_spacing(map);
    int step_y = tiled_map_tile_height(map) + tiled_map_tileset_spacing(map);
    Mat4 matrix = scene_object_matrix(object, view->origin);

    for (int layer = 0; layer < tiled_map_layer_count(map); layer++)
    {
        const uint32_t* cells = tiled_map_layer_tiles(map, layer);
        int count = 0;

        for (int y = range[1]; y < range[3] && ((layer_mask >> layer) & 1); y++)
        {
            for (int x = range[0]; x < range[2]; x++)
            {
                uint32_t gid = cells[y * width + x];

                if (!gid)
                {
                    continue;
                }

                int index = (int)gid - 1;
                float u = (float)(margin + index % columns * step_x);
                float v = (float)(margin + index / columns * step_y);

                Render2DTile* out = &tiles[count++];
                out->min[0] = left + (float)x * tile[0];
                out->max[0] = left + (float)(x + 1) * tile[0];
                out->min[1] = top - (float)(y + 1) * tile[1];
                out->max[1] = top - (float)y * tile[1];
                out->uv[0] = u / (float)tileset_width;
                out->uv[1] = v / (float)tileset_height;
                out->uv[2] = (u + pixels[0]) / (float)tileset_width;
                out->uv[3] = (v + pixels[1]) / (float)tileset_height;
            }
        }

        render2d_add_tiles(matrix.m, tileset, tiles, count, object->base_color);

        for (int row = 0; row < 3; row++)
        {
            matrix.m[row * 4 + 3] += matrix.m[row * 4 + 2] * object->tilemap_depth;
        }
    }
}
