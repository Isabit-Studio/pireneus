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
    float area[4];          // x, y, width, height in pixels
} SceneView;

typedef struct
{
    Vec3 eye;
    Vec3 target;
    int orthographic;       // 2D scenes
    float half_height;      // orthographic : half the world height it shows
} SceneCamera;

// `area` may be empty : the whole window then.
void scene_view_compute(SceneView* out_view, const SceneCamera* camera, const float area[4], float window_width, float window_height);

// Where a camera orbiting a point is, from its angles in radians : around +Y, and above the horizon.
Vec3 scene_view_orbit(Vec3 target, float yaw, float pitch, float distance);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_VIEW_H_
