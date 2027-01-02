#include "impostor/impostor.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "math/math3d.h"

uint32_t impostor_layout(void)
{
    return (uint32_t)(sizeof(ImpostorHeader) * 31u + sizeof(ImpostorTexture) * 7u + offsetof(ImpostorHeader, textures) + IMPOSTOR_TEXTURE_COUNT);
}

int impostor_valid(const ImpostorHeader* header, size_t size)
{
    if (!header || size < sizeof(*header) || SDL_memcmp(header->magic, IMPOSTOR_MAGIC, sizeof(header->magic)) != 0 ||
        header->layout != impostor_layout())
    {
        return 0;
    }

    if (header->frames < IMPOSTOR_MIN_FRAMES || header->frames > IMPOSTOR_MAX_FRAMES || header->frame_size < IMPOSTOR_MIN_FRAME_SIZE ||
        header->frame_size > IMPOSTOR_MAX_FRAME_SIZE || !(header->radius > 0.0f))
    {
        return 0;
    }

    for (int i = 0; i < IMPOSTOR_TEXTURE_COUNT; i++)
    {
        const ImpostorTexture* texture = &header->textures[i];

        if (texture->mip_count == 0)
        {
            if (i < IMPOSTOR_EMISSIVE)
            {
                return 0;
            }

            continue;
        }

        if (texture->mip_count < 0 || texture->mip_count > GPU_MAX_MIPS || texture->width <= 0 || texture->height <= 0 ||
            texture->width > IMPOSTOR_MAX_FRAMES * IMPOSTOR_MAX_FRAME_SIZE || texture->height > IMPOSTOR_MAX_FRAMES * IMPOSTOR_MAX_FRAME_SIZE ||
            texture->offset < sizeof(*header) || texture->offset > size)
        {
            return 0;
        }

        size_t needed = 0;

        for (int m = 0; m < texture->mip_count; m++)
        {
            needed += gpu_format_level_size((GpuFormat)texture->format, SDL_max(1, texture->width >> m), SDL_max(1, texture->height >> m));
        }

        if (needed > size - (size_t)texture->offset)
        {
            return 0;
        }
    }

    return 1;
}

// The directions are spread over an octahedron, unfolded into the grid's square : +Y is at its center, and with views
// from below, -Y is at its corners. From above only, the square is the upper pyramid alone.
void impostor_view(int frames, int from_above, int x, int y, float out_toward[3], float out_right[3], float out_up[3])
{
    float u = (float)x / (float)(frames - 1) * 2.0f - 1.0f;
    float v = (float)y / (float)(frames - 1) * 2.0f - 1.0f;
    Vec3 d;

    if (from_above)
    {
        float px = (u + v) * 0.5f;
        float pz = (u - v) * 0.5f;
        d = vec3(px, 1.0f - SDL_fabsf(px) - SDL_fabsf(pz), pz);
    }
    else
    {
        d = vec3(u, 1.0f - SDL_fabsf(u) - SDL_fabsf(v), v);
        float t = SDL_clamp(-d.y, 0.0f, 1.0f);
        d.x += d.x >= 0.0f ? -t : t;
        d.z += d.z >= 0.0f ? -t : t;
    }

    d = vec3_normalize(d);

    // Upright, but for the views from right above and right below.
    Vec3 top = SDL_fabsf(d.y) > 0.9999f ? vec3(0.0f, 0.0f, -1.0f) : vec3(0.0f, 1.0f, 0.0f);
    Vec3 right = vec3_normalize(vec3_cross(top, d));
    Vec3 up = vec3_cross(d, right);

    SDL_memcpy(out_toward, &d, sizeof(float) * 3);
    SDL_memcpy(out_right, &right, sizeof(float) * 3);
    SDL_memcpy(out_up, &up, sizeof(float) * 3);
}

// --- On the GPU -----------------------------------------------------------------------------------------

static Texture* create_texture(const ImpostorHeader* header, int slot)
{
    const ImpostorTexture* source = &header->textures[slot];
    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = source->width;
    desc.height = source->height;
    desc.mip_count = source->mip_count;
    desc.format = (GpuFormat)source->format;
    desc.usage = GPU_USAGE_SAMPLED;

    if (source->mip_count == 0 || !gpu_format_supported(desc.format))
    {
        return NULL;
    }

    const uint8_t* level = (const uint8_t*)header + source->offset;

    for (int m = 0; m < desc.mip_count; m++)
    {
        desc.mips[m] = level;
        level += gpu_format_level_size(desc.format, SDL_max(1, desc.width >> m), SDL_max(1, desc.height >> m));
    }

    return gpu_create_texture(&desc);
}

// A little larger than the object : what's at its surface is found from the box's own.
static Mesh* create_box(const float bounds[6], float margin)
{
    // Each side's corners, clockwise from outside : only the sides that are seen from inside are drawn (impostor.slang).
    static const uint32_t indices[36] = {
        0, 2, 6, 0, 6, 4, // -x
        1, 5, 7, 1, 7, 3, // +x
        0, 4, 5, 0, 5, 1, // -y
        2, 3, 7, 2, 7, 6, // +y
        0, 1, 3, 0, 3, 2, // -z
        4, 6, 7, 4, 7, 5  // +z
    };
    MeshVertex vertices[8];
    SDL_zeroa(vertices);

    for (int i = 0; i < 8; i++)
    {
        vertices[i].x = i & 1 ? bounds[3] + margin : bounds[0] - margin;
        vertices[i].y = i & 2 ? bounds[4] + margin : bounds[1] - margin;
        vertices[i].z = i & 4 ? bounds[5] + margin : bounds[2] - margin;
    }

    return create_mesh(vertices, 8, indices, 36);
}

Impostor* impostor_create(const void* data, size_t size)
{
    const ImpostorHeader* header = data;

    if (!impostor_valid(header, size))
    {
        printf("An impostor is damaged, or was made by another version of the engine : it has to be baked again.\n");
        return NULL;
    }

    Impostor* impostor = SDL_calloc(1, sizeof(Impostor));

    if (!impostor)
    {
        return NULL;
    }

    Render3DImpostor* draw = &impostor->draw;
    impostor->header = *header;
    SDL_memcpy(draw->bounds, header->bounds, sizeof(draw->bounds));
    SDL_memcpy(draw->center, header->center, sizeof(draw->center));
    draw->radius = header->radius;
    draw->frames = header->frames;
    draw->frame_size = header->frame_size;
    draw->from_above = header->from_above;
    draw->emissive_scale = header->emissive_scale;
    draw->box = create_box(header->bounds, header->radius * 0.01f);
    draw->base_color = create_texture(header, IMPOSTOR_BASE_COLOR);
    draw->normal = create_texture(header, IMPOSTOR_NORMAL);
    draw->surface = create_texture(header, IMPOSTOR_SURFACE);
    draw->emissive = create_texture(header, IMPOSTOR_EMISSIVE);
    draw->light = create_texture(header, IMPOSTOR_LIGHT);

    if (!draw->box || !draw->base_color || !draw->normal || !draw->surface)
    {
        impostor_destroy(impostor);
        return NULL;
    }

    return impostor;
}

void impostor_destroy(Impostor* impostor)
{
    if (!impostor)
    {
        return;
    }

    Texture* textures[IMPOSTOR_TEXTURE_COUNT] = { impostor->draw.base_color, impostor->draw.normal, impostor->draw.surface, impostor->draw.emissive,
        impostor->draw.light };

    for (int i = 0; i < IMPOSTOR_TEXTURE_COUNT; i++)
    {
        if (textures[i])
        {
            destroy_texture(textures[i]);
        }
    }

    if (impostor->draw.box)
    {
        destroy_mesh(impostor->draw.box);
    }

    SDL_free(impostor);
}
