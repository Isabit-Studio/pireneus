// The 2D renderer (render2d.h). Sprites and layers of tiles are sorted back to front, then batched : consecutive
// quads sharing a texture go out in one draw_vertices() call.

#include "renderer/render2d/render2d.h"

#include <SDL3/SDL.h>
#include <stdlib.h>

#define BATCH_SPRITES 512
#define TARGET_WIDTH_STEP 64 // the pixel-perfect target only grows, by this much : no reallocation per pixel of a resize

typedef struct
{
    float corners[4][3]; // world space : top-left, top-right, bottom-right, bottom-left
    float uv[4];
} Quad;

// What's sorted : a sprite, or a whole layer of tiles.
typedef struct
{
    Texture* texture;
    float color[4];
    float z;
    int order;           // ties keep the order they were added in
    int first_quad;
    int quad_count;
} Item;

static Quad* quads;
static int quad_count;
static int quad_capacity;
static Item* items;
static int item_count;
static int item_capacity;

static Render2DCamera camera;
static Render2DSettings settings;

static RenderTarget* target;
static int target_capacity_width;
static int target_capacity_height;
static int target_ready;  // the pixel-perfect image of this frame exists
static int target_used[2]; // the part of the target drawn into
static int target_scale;
static float target_origin[2]; // where its top-left corner goes in the window

static Vertex batch[BATCH_SPRITES * 6];
static int batch_count;
static Texture* batch_texture;

void render2d_default_settings(Render2DSettings* out_settings)
{
    SDL_zerop(out_settings);
    out_settings->pixel_perfect = 0;
    out_settings->pixel_height = 216;
    out_settings->background[0] = 0.12f;
    out_settings->background[1] = 0.13f;
    out_settings->background[2] = 0.16f;
    out_settings->background[3] = 1.0f;
}

void render2d_begin(const Render2DCamera* new_camera, const Render2DSettings* new_settings)
{
    camera = *new_camera;
    settings = *new_settings;
    quad_count = 0;
    item_count = 0;
    target_ready = 0;
}

// A new item, with room for its quads after the others ; NULL if there's no memory for it.
static Item* add_item(Texture* texture, float z, const float color[4], int count)
{
    if (quad_count + count > quad_capacity)
    {
        int capacity = SDL_max(256, SDL_max(quad_capacity * 2, quad_count + count));
        Quad* grown = SDL_realloc(quads, sizeof(Quad) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        quads = grown;
        quad_capacity = capacity;
    }

    if (item_count == item_capacity)
    {
        int capacity = SDL_max(256, item_capacity * 2);
        Item* grown = SDL_realloc(items, sizeof(Item) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        items = grown;
        item_capacity = capacity;
    }

    Item* item = &items[item_count];
    item->texture = texture;
    SDL_memcpy(item->color, color, sizeof(item->color));
    item->z = z;
    item->order = item_count++;
    item->first_quad = quad_count;
    item->quad_count = count;
    quad_count += count;
    return item;
}

static void place_quad(Quad* quad, const float model[16], const float min[2], const float max[2], const float uv[4])
{
    const float local[4][2] = { { min[0], max[1] }, { max[0], max[1] }, { max[0], min[1] }, { min[0], min[1] } };

    for (int c = 0; c < 4; c++)
    {
        for (int r = 0; r < 3; r++)
        {
            quad->corners[c][r] = model[r * 4 + 0] * local[c][0] + model[r * 4 + 1] * local[c][1] + model[r * 4 + 3];
        }
    }

    SDL_memcpy(quad->uv, uv, sizeof(quad->uv));
}

void render2d_add(const float model[16], const float size[2], Texture* texture, const float uv[4], const float color[4])
{
    const float max[2] = { size[0] * 0.5f, size[1] * 0.5f };
    const float min[2] = { -max[0], -max[1] };
    const Item* item = texture ? add_item(texture, model[11], color, 1) : NULL;

    if (item)
    {
        place_quad(&quads[item->first_quad], model, min, max, uv);
    }
}

void render2d_add_tiles(const float model[16], Texture* texture, const Render2DTile* tiles, int count, const float color[4])
{
    const Item* item = texture && count > 0 ? add_item(texture, model[11], color, count) : NULL;

    for (int i = 0; item && i < count; i++)
    {
        place_quad(&quads[item->first_quad + i], model, tiles[i].min, tiles[i].max, tiles[i].uv);
    }
}

static int compare_items(const void* a, const void* b)
{
    const Item* x = (const Item*)a;
    const Item* y = (const Item*)b;

    if (x->z != y->z)
    {
        return x->z < y->z ? -1 : 1;
    }

    return x->order - y->order;
}

static void flush(void)
{
    if (batch_count > 0)
    {
        draw_vertices(batch, batch_count, batch_texture);
    }

    batch_count = 0;
}

// One quad, its corners in pixels of the current pass (window or target), `width` x `height` large.
static void push_quad(const float corners[4][2], Texture* texture, const float uv[4], const float color[4], float width, float height)
{
    // Out of the image : not worth its vertices.
    if (SDL_max(SDL_max(corners[0][0], corners[1][0]), SDL_max(corners[2][0], corners[3][0])) <= 0.0f ||
        SDL_max(SDL_max(corners[0][1], corners[1][1]), SDL_max(corners[2][1], corners[3][1])) <= 0.0f ||
        SDL_min(SDL_min(corners[0][0], corners[1][0]), SDL_min(corners[2][0], corners[3][0])) >= width ||
        SDL_min(SDL_min(corners[0][1], corners[1][1]), SDL_min(corners[2][1], corners[3][1])) >= height)
    {
        return;
    }

    if (texture != batch_texture || batch_count + 6 > BATCH_SPRITES * 6)
    {
        flush();
        batch_texture = texture;
    }

    const float uvs[4][2] = { { uv[0], uv[1] }, { uv[2], uv[1] }, { uv[2], uv[3] }, { uv[0], uv[3] } };
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };

    for (int i = 0; i < 6; i++)
    {
        Vertex* v = &batch[batch_count++];
        v->x = corners[order[i]][0];
        v->y = corners[order[i]][1];
        v->u = uvs[order[i]][0];
        v->v = uvs[order[i]][1];
        v->r = color[0];
        v->g = color[1];
        v->b = color[2];
        v->a = color[3];
    }
}

static void push_rectangle(float x, float y, float w, float h, Texture* texture, const float uv[4], const float color[4])
{
    const float corners[4][2] = { { x, y }, { x + w, y }, { x + w, y + h }, { x, y + h } };
    push_quad(corners, texture, uv, color, x + w + 1.0f, y + h + 1.0f);
}

static const float full_uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

static int ensure_target(int width, int height)
{
    if (target && width <= target_capacity_width && height == target_capacity_height)
    {
        return 1;
    }

    if (target)
    {
        wait_renderer_idle();
        destroy_render_target(target);
    }

    target_capacity_width = (width + TARGET_WIDTH_STEP - 1) / TARGET_WIDTH_STEP * TARGET_WIDTH_STEP;
    target_capacity_height = height;
    target = create_render_target(target_capacity_width, target_capacity_height);

    return target != NULL;
}

void render2d_prepare(void)
{
    if (item_count > 1)
    {
        qsort(items, (size_t)item_count, sizeof(Item), compare_items);
    }

    float view_width = camera.viewport[2];
    float view_height = camera.viewport[3];

    if (!settings.pixel_perfect || !camera.orthographic || camera.half_height <= 0.0f || view_width < 1.0f || view_height < 1.0f)
    {
        return;
    }

    // The largest whole factor that fits the art's height in the view, and as many columns as cover it.
    // One more pixel on every side, for the sub-pixel camera offset below.
    int height = SDL_clamp(settings.pixel_height, 16, 4096);
    int scale = SDL_max(1, (int)(view_height / (float)height));
    int width = (int)SDL_ceilf(view_width / (float)scale);
    int target_width = width + 2;
    int target_height = height + 2;

    if (!ensure_target(target_width, target_height))
    {
        return;
    }

    // The camera snapped to whole art pixels : every sprite edge then falls on a pixel boundary of the
    // target, and moving the camera never makes the art shimmer.
    float unit = (2.0f * camera.half_height) / (float)height; // world units per art pixel
    float snapped_x = SDL_floorf(camera.center[0] / unit) * unit;
    float snapped_y = SDL_floorf(camera.center[1] / unit) * unit;
    float left = snapped_x - (float)target_width * 0.5f * unit;
    float top = snapped_y + (float)target_height * 0.5f * unit;

    if (!begin_render_target_pass(target))
    {
        return;
    }

    batch_count = 0;
    batch_texture = NULL;

    if (settings.background[3] > 0.0f)
    {
        push_rectangle(0.0f, 0.0f, (float)target_width, (float)target_height, white_texture(), full_uv, settings.background);
    }

    for (int i = 0; i < item_count; i++)
    {
        for (int q = 0; q < items[i].quad_count; q++)
        {
            const Quad* quad = &quads[items[i].first_quad + q];
            float corners[4][2];

            for (int c = 0; c < 4; c++)
            {
                corners[c][0] = (quad->corners[c][0] - left) / unit;
                corners[c][1] = (top - quad->corners[c][1]) / unit;
            }

            push_quad(corners, items[i].texture, quad->uv, items[i].color, (float)target_width, (float)target_height);
        }
    }

    flush();
    end_render_target_pass();

    // The snapping's remainder, in whole screen pixels : the scaled image moves smoothly while each art
    // pixel stays exactly `scale` screen pixels wide.
    float center_x = camera.viewport[0] + view_width * 0.5f;
    float center_y = camera.viewport[1] + view_height * 0.5f;
    float pixel_x = (float)target_width * 0.5f + (camera.center[0] - snapped_x) / unit;
    float pixel_y = (float)target_height * 0.5f - (camera.center[1] - snapped_y) / unit;

    target_origin[0] = SDL_roundf(center_x - pixel_x * (float)scale);
    target_origin[1] = SDL_roundf(center_y - pixel_y * (float)scale);
    target_used[0] = target_width;
    target_used[1] = target_height;
    target_scale = scale;
    target_ready = 1;
}

static void present_pixel_perfect(void)
{
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float uv[4] = { 0.0f, 0.0f, (float)target_used[0] / (float)target_capacity_width, (float)target_used[1] / (float)target_capacity_height };

    // The bars above and below the art, if the view's height isn't a whole multiple of it.
    push_rectangle(camera.viewport[0], camera.viewport[1], camera.viewport[2], camera.viewport[3], white_texture(), full_uv, black);
    push_rectangle(target_origin[0], target_origin[1], (float)(target_used[0] * target_scale), (float)(target_used[1] * target_scale),
        render_target_texture(target), uv, white);
}

static void present_direct(void)
{
    int window_width = 0;
    int window_height = 0;
    get_window_size(&window_width, &window_height);

    if (settings.background[3] > 0.0f)
    {
        push_rectangle(camera.viewport[0], camera.viewport[1], camera.viewport[2], camera.viewport[3], white_texture(), full_uv, settings.background);
    }

    for (int i = 0; i < item_count; i++)
    {
        for (int q = 0; q < items[i].quad_count; q++)
        {
            const Quad* quad = &quads[items[i].first_quad + q];
            float corners[4][2];
            int visible = 1;

            for (int c = 0; c < 4 && visible; c++)
            {
                float clip[4];
                mat4_transform(camera.view_projection, quad->corners[c][0], quad->corners[c][1], quad->corners[c][2], 1.0f, clip);
                visible = clip[3] > 0.001f;

                if (visible)
                {
                    corners[c][0] = (clip[0] / clip[3] * 0.5f + 0.5f) * (float)window_width;
                    corners[c][1] = (0.5f - clip[1] / clip[3] * 0.5f) * (float)window_height;
                }
            }

            if (visible)
            {
                push_quad(corners, items[i].texture, quad->uv, items[i].color, (float)window_width, (float)window_height);
            }
        }
    }
}

void render2d_present(void)
{
    int window_width = 0;
    int window_height = 0;
    get_window_size(&window_width, &window_height);

    batch_count = 0;
    batch_texture = NULL;

    set_scissor((int)camera.viewport[0], (int)camera.viewport[1], (int)camera.viewport[2], (int)camera.viewport[3]);

    if (target_ready)
    {
        present_pixel_perfect();
    }
    else
    {
        present_direct();
    }

    flush();
    set_scissor(0, 0, window_width, window_height);
}

void render2d_shutdown(void)
{
    if (target)
    {
        destroy_render_target(target);
        target = NULL;
    }

    target_capacity_width = 0;
    target_capacity_height = 0;
    target_ready = 0;

    SDL_free(quads);
    SDL_free(items);
    quads = NULL;
    items = NULL;
    quad_count = quad_capacity = 0;
    item_count = item_capacity = 0;
}
