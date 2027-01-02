#include "impostor/impostor_bake.h"

#include <SDL3/SDL.h>

#include "jobs/jobs.h"
#include "render/block_compression.h"
#include "renderer/render3d/half_float.h"

#define ALIGNMENT 16
#define ALPHA_TEST 0.5f // what the shaders keep : render3d_add_impostor()

// A texel, while views are reduced and filled.
enum
{
    COLOR = 0,
    NORMAL = 3,
    DEPTH = 5,
    SURFACE = 6,
    EMISSIVE = 9,
    LIGHT = 12,
    CHANNELS = 16
};

typedef struct
{
    const ImpostorImages* images;
    int frames;
    int frame_size;
    int mip_count;
    float emissive_scale;
    uint8_t* rgba[IMPOSTOR_LIGHT][GPU_MAX_MIPS]; // each texture's levels, before they're compressed ; NULL : none
    uint16_t* light[GPU_MAX_MIPS];
} Build;

void impostor_default_settings(ImpostorSettings* out, int from_above)
{
    out->frames = from_above ? 12 : 16;
    out->frame_size = 128;
    out->from_above = from_above;
}

static int level_count(int frame_size)
{
    int count = 1;

    while (frame_size >> count >= IMPOSTOR_SMALLEST_FRAME)
    {
        count++;
    }

    return count;
}

// Where everything goes in the file. Returns its size.
static size_t place_textures(const ImpostorSettings* settings, int with_light, int with_emissive, ImpostorTexture out[IMPOSTOR_TEXTURE_COUNT])
{
    static const GpuFormat formats[IMPOSTOR_TEXTURE_COUNT] = { GPU_FORMAT_BC3_SRGB, GPU_FORMAT_BC5, GPU_FORMAT_BC3, GPU_FORMAT_BC1_SRGB, GPU_FORMAT_RGBA16F };
    size_t size = sizeof(ImpostorHeader);

    for (int i = 0; i < IMPOSTOR_TEXTURE_COUNT; i++)
    {
        ImpostorTexture* texture = &out[i];
        SDL_zerop(texture);

        if ((i == IMPOSTOR_EMISSIVE && !with_emissive) || (i == IMPOSTOR_LIGHT && !with_light))
        {
            continue;
        }

        int half = i == IMPOSTOR_LIGHT;
        texture->width = texture->height = settings->frames * settings->frame_size >> half;
        texture->format = formats[i];
        texture->mip_count = level_count(settings->frame_size) - half;
        size = (size + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
        texture->offset = size;

        for (int m = 0; m < texture->mip_count; m++)
        {
            size += gpu_format_level_size(formats[i], texture->width >> m, texture->height >> m);
        }
    }

    return size;
}

size_t impostor_file_size(const ImpostorSettings* settings, int with_light, int with_emissive)
{
    ImpostorTexture textures[IMPOSTOR_TEXTURE_COUNT];
    return place_textures(settings, with_light, with_emissive, textures);
}

// --- A view's levels --------------------------------------------------------------------------------------------

static uint8_t to_byte(float value)
{
    return (uint8_t)(SDL_clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

static uint8_t to_srgb(float value)
{
    value = SDL_clamp(value, 0.0f, 1.0f);
    return to_byte(value <= 0.0031308f ? value * 12.92f : 1.055f * SDL_powf(value, 1.0f / 2.4f) - 0.055f);
}

static void load_view(const Build* build, int fx, int fy, float* texels, float* coverage)
{
    const ImpostorImages* images = build->images;
    size_t width = (size_t)build->frames * (size_t)build->frame_size;

    for (int y = 0; y < build->frame_size; y++)
    {
        for (int x = 0; x < build->frame_size; x++)
        {
            size_t from = (((size_t)fy * (size_t)build->frame_size + (size_t)y) * width + (size_t)fx * (size_t)build->frame_size + (size_t)x) * 4;
            float* texel = &texels[(y * build->frame_size + x) * CHANNELS];
            coverage[y * build->frame_size + x] = SDL_clamp(half_to_float(images->color[from + 3]), 0.0f, 1.0f);

            for (int c = 0; c < 3; c++)
            {
                texel[COLOR + c] = half_to_float(images->color[from + (size_t)c]);
                texel[NORMAL + c] = half_to_float(images->geometry[from + (size_t)c]); // the normal, then the depth
                texel[SURFACE + c] = half_to_float(images->surface[from + (size_t)c]);
                texel[EMISSIVE + c] = images->emissive ? half_to_float(images->emissive[from + (size_t)c]) : 0.0f;
            }

            for (int c = 0; c < 4; c++)
            {
                texel[LIGHT + c] = images->light ? half_to_float(images->light[from + (size_t)c]) : 0.0f;
            }
        }
    }
}

// Which of four texels' normal a smaller one gets : any, as often as it covers it.
static int pick(const float coverage[4], float sum, uint32_t seed)
{
    seed = (seed ^ 0x9E3779B9u) * 0x85EBCA6Bu;
    seed = (seed ^ (seed >> 13)) * 0xC2B2AE35u;
    float at = (float)(seed >> 8) / 16777216.0f * sum;
    int picked = 0;

    for (int i = 0; i < 4; i++)
    {
        if (coverage[i] > 0.0f)
        {
            picked = i;
            at -= coverage[i];

            if (at < 0.0f)
            {
                break;
            }
        }
    }

    return picked;
}

// Half as large : what covers a texel counts for as much of it as it covers. But for normals, one of them is kept : leaves
// face everywhere, and their average, that faces the view, would be lit by what's behind it : the farther, the brighter.
static void reduce(const float* texels, const float* coverage, int size, float* out_texels, float* out_coverage)
{
    int half = size / 2;

    for (int y = 0; y < half; y++)
    {
        for (int x = 0; x < half; x++)
        {
            float* out = &out_texels[(y * half + x) * CHANNELS];
            float covered[4];
            float sum = 0.0f;
            SDL_memset(out, 0, sizeof(float) * CHANNELS);

            for (int i = 0; i < 4; i++)
            {
                int from = (y * 2 + i / 2) * size + x * 2 + i % 2;
                covered[i] = coverage[from];

                for (int c = 0; c < CHANNELS && coverage[from] > 0.0f; c++)
                {
                    out[c] += texels[from * CHANNELS + c] * coverage[from];
                }

                sum += coverage[from];
            }

            for (int c = 0; c < CHANNELS && sum > 0.0f; c++)
            {
                out[c] /= sum;
            }

            if (sum > 0.0f)
            {
                int i = pick(covered, sum, (uint32_t)(y * size + x) * 31u + (uint32_t)size);
                SDL_memcpy(&out[NORMAL], &texels[((y * 2 + i / 2) * size + x * 2 + i % 2) * CHANNELS + NORMAL], sizeof(float) * 2);
            }

            out_coverage[y * half + x] = sum * 0.25f;
        }
    }
}

// Where there's nothing, what's around : it's what filtering finds just out of the edges. `scratch` : as large as both.
static void fill_holes(float* texels, const float* coverage, int size, float* scratch)
{
    if (size < 2)
    {
        return;
    }

    int half = size / 2;
    float* reduced = scratch;
    float* reduced_coverage = reduced + half * half * CHANNELS;
    reduce(texels, coverage, size, reduced, reduced_coverage);
    fill_holes(reduced, reduced_coverage, half, reduced_coverage + half * half);

    for (int i = 0; i < size * size; i++)
    {
        if (coverage[i] <= 0.0f)
        {
            SDL_memcpy(&texels[i * CHANNELS], &reduced[(i / size / 2 * half + i % size / 2) * CHANNELS], sizeof(float) * CHANNELS);
        }
    }
}

// What to multiply the coverage by, for as much of the view to pass the alpha test as the object really covers : leaves and
// branches thinner than a texel would be lost, more and more of them with each level.
static float coverage_scale(const float* coverage, int size)
{
    float covered = 0.0f;
    float low = 0.5f;
    float high = 8.0f;

    for (int i = 0; i < size * size; i++)
    {
        covered += coverage[i];
    }

    for (int step = 0; step < 10; step++)
    {
        float middle = (low + high) * 0.5f;
        int kept = 0;

        for (int i = 0; i < size * size; i++)
        {
            kept += coverage[i] * middle >= ALPHA_TEST;
        }

        if ((float)kept > covered)
        {
            high = middle;
        }
        else
        {
            low = middle;
        }
    }

    return (low + high) * 0.5f;
}

static void store_level(const Build* build, int fx, int fy, int mip, const float* texels, const float* coverage)
{
    int size = build->frame_size >> mip;
    size_t width = (size_t)build->frames * (size_t)size;
    float scale = coverage_scale(coverage, size);

    for (int y = 0; y < size; y++)
    {
        for (int x = 0; x < size; x++)
        {
            const float* texel = &texels[(y * size + x) * CHANNELS];
            size_t to = (((size_t)fy * (size_t)size + (size_t)y) * width + (size_t)fx * (size_t)size + (size_t)x) * 4;

            uint8_t* color = &build->rgba[IMPOSTOR_BASE_COLOR][mip][to];
            uint8_t* normal = &build->rgba[IMPOSTOR_NORMAL][mip][to];
            uint8_t* surface = &build->rgba[IMPOSTOR_SURFACE][mip][to];

            // What the half floats rounded past it.
            float nx = texel[NORMAL];
            float ny = texel[NORMAL + 1];
            float length = SDL_sqrtf(nx * nx + ny * ny);
            float shorten = length > 1.0f ? 1.0f / length : 1.0f;

            for (int c = 0; c < 3; c++)
            {
                color[c] = to_srgb(texel[COLOR + c]);
                surface[c] = to_byte(texel[SURFACE + c]);
            }

            color[3] = to_byte(coverage[y * size + x] * scale);
            normal[0] = to_byte(nx * shorten * 0.5f + 0.5f);
            normal[1] = to_byte(ny * shorten * 0.5f + 0.5f);
            normal[2] = 0;
            normal[3] = 255;
            surface[3] = to_byte(texel[DEPTH] * 0.5f + 0.5f);

            if (build->rgba[IMPOSTOR_EMISSIVE][mip])
            {
                uint8_t* emissive = &build->rgba[IMPOSTOR_EMISSIVE][mip][to];

                for (int c = 0; c < 3; c++)
                {
                    emissive[c] = to_srgb(texel[EMISSIVE + c] / build->emissive_scale);
                }

                emissive[3] = 255;
            }

            if (mip > 0 && build->light[mip - 1])
            {
                for (int c = 0; c < 4; c++)
                {
                    build->light[mip - 1][to + (size_t)c] = float_to_half(texel[LIGHT + c]);
                }
            }
        }
    }
}

static void build_views(void* context, int begin, int end)
{
    const Build* build = context;
    size_t texels = (size_t)build->frame_size * (size_t)build->frame_size;
    float* memory = SDL_malloc(sizeof(float) * (CHANNELS + 1) * texels * 4);

    if (!memory)
    {
        return;
    }

    float* current = memory;
    float* coverage = current + texels * CHANNELS;
    float* next = coverage + texels;
    float* next_coverage = next + texels * CHANNELS;
    float* scratch = next_coverage + texels;

    for (int view = begin; view < end; view++)
    {
        int fx = view % build->frames;
        int fy = view / build->frames;
        load_view(build, fx, fy, current, coverage);

        for (int mip = 0; mip < build->mip_count; mip++)
        {
            int size = build->frame_size >> mip;
            fill_holes(current, coverage, size, scratch);
            store_level(build, fx, fy, mip, current, coverage);

            if (mip + 1 < build->mip_count)
            {
                reduce(current, coverage, size, next, next_coverage);
                SDL_memcpy(current, next, sizeof(float) * CHANNELS * (size_t)(size / 2) * (size_t)(size / 2));
                SDL_memcpy(coverage, next_coverage, sizeof(float) * (size_t)(size / 2) * (size_t)(size / 2));
            }
        }
    }

    SDL_free(memory);
}

// --- The file -----------------------------------------------------------------------------------------------------

typedef struct
{
    const uint8_t* rgba;
    int width;
    int height;
    GpuFormat format;
    uint8_t* out;
} Compression;

static void compress_rows(void* context, int begin, int end)
{
    const Compression* job = context;
    size_t row = gpu_format_level_size(job->format, job->width, 4);

    for (int i = begin; i < end; i++)
    {
        block_compress(job->rgba + (size_t)i * 4 * (size_t)job->width * 4, job->width, SDL_min(4, job->height - i * 4), job->format, job->out + (size_t)i * row);
    }
}

// The brightest, for the texture to hold it ; and whether there's anything at all.
static float brightest(const uint16_t* pixels, size_t texels)
{
    float value = 0.0f;

    for (size_t i = 0; pixels && i < texels * 4; i++)
    {
        value = i % 4 < 3 ? SDL_max(value, half_to_float(pixels[i])) : value;
    }

    return value;
}

static int anything_seen(const uint16_t* color, size_t texels)
{
    for (size_t i = 0; i < texels; i++)
    {
        if (color[i * 4 + 3] != 0)
        {
            return 1;
        }
    }

    return 0;
}

void* impostor_build(const ImpostorSource* source, const float bounds[6], const ImpostorImages* images, size_t* out_size)
{
    const ImpostorSettings* settings = &source->settings;
    size_t width = (size_t)settings->frames * (size_t)settings->frame_size;
    ImpostorImages used = *images;
    Build build;
    SDL_zero(build);
    *out_size = 0;

    if (!anything_seen(images->color, width * width))
    {
        return NULL;
    }

    build.emissive_scale = brightest(images->emissive, width * width);
    used.emissive = build.emissive_scale > 1e-4f ? images->emissive : NULL;
    build.images = &used;
    build.frames = settings->frames;
    build.frame_size = settings->frame_size;
    build.mip_count = level_count(settings->frame_size);

    ImpostorHeader header;
    SDL_zero(header);
    size_t size = place_textures(settings, used.light != NULL, used.emissive != NULL, header.textures);
    uint8_t* file = SDL_calloc(1, size);
    int ok = file != NULL;

    for (int i = 0; ok && i < IMPOSTOR_LIGHT; i++)
    {
        for (int m = 0; m < header.textures[i].mip_count; m++)
        {
            build.rgba[i][m] = SDL_malloc((width >> m) * (width >> m) * 4);
            ok &= build.rgba[i][m] != NULL;
        }
    }

    // Straight into the file.
    uint8_t* light = ok ? file + header.textures[IMPOSTOR_LIGHT].offset : NULL;

    for (int m = 0; ok && m < header.textures[IMPOSTOR_LIGHT].mip_count; m++)
    {
        int level = header.textures[IMPOSTOR_LIGHT].width >> m;
        build.light[m] = (uint16_t*)light;
        light += gpu_format_level_size(GPU_FORMAT_RGBA16F, level, level);
    }

    if (ok)
    {
        jobs_parallel_for(settings->frames * settings->frames, 1, build_views, &build);
    }

    for (int i = 0; i < IMPOSTOR_LIGHT; i++)
    {
        uint8_t* out = ok ? file + header.textures[i].offset : NULL;

        for (int m = 0; m < header.textures[i].mip_count; m++)
        {
            int level = header.textures[i].width >> m;

            if (ok)
            {
                Compression job = { build.rgba[i][m], level, level, (GpuFormat)header.textures[i].format, out };
                jobs_parallel_for((level + 3) / 4, 8, compress_rows, &job);
                out += gpu_format_level_size(job.format, level, level);
            }

            SDL_free(build.rgba[i][m]);
        }
    }

    if (!ok)
    {
        SDL_free(file);
        return NULL;
    }

    SDL_memcpy(header.magic, IMPOSTOR_MAGIC, sizeof(header.magic));
    header.layout = impostor_layout();
    header.frames = settings->frames;
    header.frame_size = settings->frame_size;
    header.from_above = settings->from_above;
    SDL_memcpy(header.center, source->center, sizeof(header.center));
    header.radius = source->radius;
    SDL_memcpy(header.bounds, bounds, sizeof(header.bounds));
    header.emissive_scale = used.emissive ? build.emissive_scale : 0.0f;
    header.look = source->look;
    header.light = used.light ? source->light : 0;
    SDL_memcpy(file, &header, sizeof(header));
    *out_size = size;
    return file;
}
