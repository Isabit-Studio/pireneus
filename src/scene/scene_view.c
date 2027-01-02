#include "scene/scene_view.h"

#include <SDL3/SDL.h>

// The image is always rendered over the whole window, but framed on the area : a perspective with the area's aspect
// ratio, whose clip space is then scaled and offset into the area's sub-rectangle of the window's clip space. The
// optical center stays in the middle of the area, wherever it is.
void scene_view_compute(SceneView* out, const SceneCamera* camera, WorldPos origin, const float area[4], float window_width, float window_height)
{
    float x = area[0], y = area[1], width = area[2], height = area[3];
    window_width = SDL_max(window_width, 1.0f);
    window_height = SDL_max(window_height, 1.0f);

    if (width < 1.0f || height < 1.0f)
    {
        x = y = 0.0f;
        width = window_width;
        height = window_height;
    }

    float center_x = ((x + width * 0.5f) / window_width) * 2.0f - 1.0f;
    float center_y = 1.0f - ((y + height * 0.5f) / window_height) * 2.0f; // clip +Y up, window +Y down

    Mat4 to_area = { {
        width / window_width, 0.0f, 0.0f, center_x,
        0.0f, height / window_height, 0.0f, center_y,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    } };

    float aspect = width / height;
    float half_height = camera->half_height;

    out->origin = origin;
    out->eye = world_sub(camera->eye, origin);
    out->target = world_sub(camera->target, origin);
    out->orthographic = camera->orthographic;
    out->half_height = half_height;
    out->field_of_view = camera->field_of_view > 0.0f ? camera->field_of_view : SCENE_FIELD_OF_VIEW;
    out->far_plane = camera->orthographic ? 200.0f : camera->view_distance > 0.0f ? camera->view_distance : SCENE_VIEW_DISTANCE;
    // Further for the longer views : the depth buffer's precision is that of their ratio.
    out->near_plane = camera->orthographic ? 0.1f : 0.05f * SDL_max(1.0f, out->far_plane / SCENE_VIEW_DISTANCE);

    Vec3 up = vec3_dot(camera->up, camera->up) > 0.0f ? camera->up : vec3(0.0f, 1.0f, 0.0f);
    out->view = mat4_look_at(out->eye, out->target, up);

    Mat4 projection = camera->orthographic
        ? mat4_orthographic(-half_height * aspect, half_height * aspect, -half_height, half_height, out->near_plane, out->far_plane)
        : mat4_perspective(out->field_of_view * SDL_PI_F / 180.0f, aspect, out->near_plane, out->far_plane);

    out->projection = mat4_multiply(to_area, projection);
    out->view_projection = mat4_multiply(out->projection, out->view);
    out->area[0] = x;
    out->area[1] = y;
    out->area[2] = width;
    out->area[3] = height;
    out->window[0] = window_width;
    out->window[1] = window_height;
}

// The clip space is the whole window's : pixels of the area are offset from its corner.
int scene_view_to_screen(const SceneView* view, WorldPos position, float out[2])
{
    Vec3 point = world_sub(position, view->origin);
    float clip[4];
    out[0] = out[1] = 0.0f;
    mat4_transform(view->view_projection, point.x, point.y, point.z, 1.0f, clip);

    if (clip[3] <= 0.0f || view->window[0] <= 0.0f)
    {
        return 0;
    }

    out[0] = (clip[0] / clip[3] * 0.5f + 0.5f) * view->window[0] - view->area[0];
    out[1] = (0.5f - clip[1] / clip[3] * 0.5f) * view->window[1] - view->area[1];
    return 1;
}

void scene_view_ray(const SceneView* view, float x, float y, WorldPos* out_origin, Vec3* out_direction)
{
    if (view->window[0] <= 0.0f)
    {
        *out_origin = world_add(view->origin, view->eye);
        *out_direction = vec3(0.0f, 0.0f, -1.0f);
        return;
    }

    Mat4 inverse = mat4_inverse(view->view_projection);
    float clip_x = (x + view->area[0]) / view->window[0] * 2.0f - 1.0f;
    float clip_y = 1.0f - (y + view->area[1]) / view->window[1] * 2.0f;
    float from[4];
    float to[4];
    mat4_transform(inverse, clip_x, clip_y, 0.0f, 1.0f, from);
    mat4_transform(inverse, clip_x, clip_y, 1.0f, 1.0f, to);

    Vec3 start = vec3(from[0] / from[3], from[1] / from[3], from[2] / from[3]);
    *out_origin = world_add(view->origin, start);
    *out_direction = vec3_normalize(vec3_sub(vec3(to[0] / to[3], to[1] / to[3], to[2] / to[3]), start));
}

WorldPos scene_view_orbit(WorldPos target, float yaw, float pitch, float distance)
{
    Vec3 offset = vec3(SDL_cosf(pitch) * SDL_sinf(yaw), SDL_sinf(pitch), SDL_cosf(pitch) * SDL_cosf(yaw));
    return world_add(target, vec3_scale(offset, distance));
}
