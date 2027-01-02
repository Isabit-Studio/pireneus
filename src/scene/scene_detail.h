#ifndef _SCENE_DETAIL_H_
#define _SCENE_DETAIL_H_

#include "math/math3d.h"
#include "renderer/render3d/render3d.h"
#include "streaming/mesh_detail.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// How closely a camera sees what a scene is made of : which level of detail of each mesh to draw, and what the streaming
// (streaming/asset_streaming.h) has to have of its textures and meshes.
//
// A texture is wanted with about a texel per pixel, where it's the closest : its density over the surface was measured when
// the game was built, a few hundred triangles at a time (streaming/mesh_detail.h). A mesh is wanted, and drawn, with the
// fewest triangles that don't move its surface by more than a pixel or so.

#define SCENE_DETAIL_TEXTURES 5

// Whose eyes. `height` : of the image, in pixels. `mesh_error` : how many of them a surface may move by.
void scene_detail_begin(const Render3DCamera* camera, float height, float mesh_error);

// A material's textures, as the streaming knows them : to be looked for once. -1 : none, or all of it is there.
void scene_detail_find_textures(const PbrMaterial* material, int out_textures[SCENE_DETAIL_TEXTURES]);

// A part of an object, as it's drawn. `bounds` : its box, local. `detail` may be NULL : nothing is known of it, so its
// textures are wanted whole.
typedef struct
{
    const MeshDetail* detail;
    int part;
    int is_hidden;          // something else hides it
    const float* matrix;    // row-major, from the camera's origin
    const float* bounds;
    const float* uv_scale;
    const int* textures;
} SceneDetailUse;

void scene_detail_want(const SceneDetailUse* use);
void scene_detail_want_terrain(const Terrain* terrain, const float* matrix);

// The one to draw, among those that are there.
const DetailLevel* scene_detail_level(const MeshDetail* detail, int part, const float* matrix, const float* bounds);

// The same the other way around, for crowds (render3d.h) : the finest level that's there, and from how far a level with that
// error is enough, for something that goes `reach` meters around where it is.
int scene_detail_finest(const MeshDetail* detail, int part);
float scene_detail_distance(float error, float reach, const float* matrix);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_DETAIL_H_
