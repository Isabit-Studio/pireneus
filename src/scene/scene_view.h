#ifndef _SCENE_VIEW_H_
#define _SCENE_VIEW_H_

#include "math/math3d.h"

#ifdef __cplusplus
extern "C" {
#endif

// How a scene is seen : a camera, and the part of the window it is framed on (a game's whole window ; in the editor,
// what its panels leave free).

typedef struct
{
    Mat4 view;
    Mat4 projection;        // to the clip space of the whole window
    Mat4 view_projection;
    Vec3 eye;
    Vec3 target;
    float near_plane;
    float far_plane;
    int orthographic;
    float half_height;      // orthographic : half the world height the view shows
    float field_of_view;    // perspective : vertical, degrees
    float area[4];          // x, y, width, height in pixels
    float window[2];        // width, height in pixels
} SceneView;

typedef struct
{
    Vec3 eye;
    Vec3 target;
    int orthographic;       // 2D scenes
    float half_height;      // orthographic : half the world height it shows
    float field_of_view;    // perspective : vertical, degrees ; 0 : SCENE_FIELD_OF_VIEW
} SceneCamera;

#define SCENE_FIELD_OF_VIEW 50.0f

// `area` may be empty : the whole window then.
void scene_view_compute(SceneView* out_view, const SceneCamera* camera, const float area[4], float window_width, float window_height);

// Where a point of the world is seen : pixels from the area's top left corner. 0 : it's behind the camera.
int scene_view_to_screen(const SceneView* view, Vec3 point, float out_position[2]);
// What's seen there : a ray, from the near plane, and its direction.
void scene_view_ray(const SceneView* view, float x, float y, Vec3* out_origin, Vec3* out_direction);

// Where a camera orbiting a point is, from its angles in radians : around +Y, and above the horizon.
Vec3 scene_view_orbit(Vec3 target, float yaw, float pitch, float distance);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_VIEW_H_
