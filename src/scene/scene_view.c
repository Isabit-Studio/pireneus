#include "scene/scene_view.h"

#include <SDL3/SDL.h>

#define FIELD_OF_VIEW (50.0f * SDL_PI_F / 180.0f)

// The image is always rendered over the whole window, but framed on the area : a perspective with the area's aspect
// ratio, whose clip space is then scaled and offset into the area's sub-rectangle of the window's clip space. The
// optical center stays in the middle of the area, wherever it is.
void scene_view_compute(SceneView* out, const SceneCamera* camera, const float area[4], float window_width, float window_height)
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

    out->eye = camera->eye;
    out->target = camera->target;
    out->orthographic = camera->orthographic;
    out->half_height = half_height;
    out->near_plane = camera->orthographic ? 0.1f : 0.05f;
    out->far_plane = camera->orthographic ? 200.0f : 500.0f;
    out->view = mat4_look_at(camera->eye, camera->target, vec3(0.0f, 1.0f, 0.0f));

    Mat4 projection = camera->orthographic
        ? mat4_orthographic(-half_height * aspect, half_height * aspect, -half_height, half_height, out->near_plane, out->far_plane)
        : mat4_perspective(FIELD_OF_VIEW, aspect, out->near_plane, out->far_plane);

    out->projection = mat4_multiply(to_area, projection);
    out->view_projection = mat4_multiply(out->projection, out->view);
    out->area[0] = x;
    out->area[1] = y;
    out->area[2] = width;
    out->area[3] = height;
}

Vec3 scene_view_orbit(Vec3 target, float yaw, float pitch, float distance)
{
    Vec3 offset = vec3(SDL_cosf(pitch) * SDL_sinf(yaw), SDL_sinf(pitch), SDL_cosf(pitch) * SDL_cosf(yaw));
    return vec3_add(target, vec3_scale(offset, distance));
}
