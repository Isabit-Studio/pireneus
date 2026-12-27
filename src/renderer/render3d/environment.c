#include "renderer/render3d/environment.h"

#include <SDL3/SDL.h>

#include "renderer/gpu.h"

int environment_create(const EnvironmentData* data, Environment* out)
{
    SDL_zerop(out);

    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = data->width;
    desc.height = data->height;
    desc.mip_count = 1;
    desc.format = GPU_FORMAT_RGBA16F;
    desc.usage = GPU_USAGE_SAMPLED;
    desc.mips[0] = data->panorama;
    out->panorama = gpu_create_texture(&desc);

    desc.width = data->prefiltered_width;
    desc.height = data->prefiltered_height;
    desc.mip_count = data->prefiltered_mips;

    for (int mip = 0; mip < data->prefiltered_mips; mip++)
    {
        desc.mips[mip] = data->prefiltered[mip];
    }

    out->prefiltered = gpu_create_texture(&desc);
    out->prefiltered_mips = data->prefiltered_mips;

    if (!out->panorama || !out->prefiltered)
    {
        environment_destroy(out);
        return 0;
    }

    SDL_memcpy(out->sh, data->sh, sizeof(out->sh));
    out->average_luminance = data->average_luminance;
    out->has_sun = data->has_sun;
    SDL_memcpy(out->sun_direction, data->sun_direction, sizeof(out->sun_direction));
    SDL_memcpy(out->sun_color, data->sun_color, sizeof(out->sun_color));
    out->show_sun_disk = data->show_sun_disk;

    return 1;
}

void environment_destroy(Environment* environment)
{
    if (environment->panorama)
    {
        destroy_texture(environment->panorama);
    }

    if (environment->prefiltered)
    {
        destroy_texture(environment->prefiltered);
    }

    SDL_zerop(environment);
}
