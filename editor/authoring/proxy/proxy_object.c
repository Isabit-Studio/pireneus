#include "proxy/proxy_object.h"

#include <SDL3/SDL.h>

#include "proxy/proxy_export.h"

// How sharp textures may be : finer texels than that are of no use, however large the textures.
#define MIN_TEXEL_SIZE 0.001f

void proxy_object_settings(ProxySettings* settings, float max_error, int texture_size)
{
    proxy_default_settings(settings);
    settings->max_error = max_error;
    settings->texel_size = MIN_TEXEL_SIZE; // wider, until it fits
    settings->max_texture_size = texture_size;
    settings->drop_size = 0.0f;
    settings->cutout_size = 0.0f;
    settings->lightmap = 0;
}

int proxy_object_bake(ProxyScene* proxies, const ProxySettings* settings, const char* name, const char* path, double out_position[3])
{
    if (!proxy_scene_load(proxies, settings->cancelled))
    {
        return 0;
    }

    int count = proxy_scene_part_count(proxies);
    int* parts = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, count));
    ProxySource* sources = SDL_malloc(sizeof(ProxySource) * (size_t)SDL_max(1, count));
    double bounds[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
    ProxyMesh mesh;

    for (int p = 0; p < count; p++)
    {
        const double* box = proxy_scene_part(proxies, p)->bounds;
        parts[p] = p;

        for (int axis = 0; axis < 3; axis++)
        {
            bounds[axis] = p == 0 ? box[axis] : SDL_min(bounds[axis], box[axis]);
            bounds[axis + 3] = p == 0 ? box[axis + 3] : SDL_max(bounds[axis + 3], box[axis + 3]);
        }
    }

    out_position[0] = (bounds[0] + bounds[3]) * 0.5;
    out_position[1] = bounds[1];
    out_position[2] = (bounds[2] + bounds[5]) * 0.5;
    int baked = count > 0 && proxy_scene_prepare(proxies, parts, count, settings->max_texture_size, settings->cancelled);

    for (int p = 0; baked && p < count; p++)
    {
        proxy_scene_source(proxies, p, out_position, &sources[p]);
    }

    baked = baked && proxy_bake(sources, count, settings, &mesh);

    if (baked)
    {
        baked = proxy_export_glb(&mesh, name, path);
        proxy_mesh_free(&mesh);
    }

    SDL_free(sources);
    SDL_free(parts);
    return baked;
}
