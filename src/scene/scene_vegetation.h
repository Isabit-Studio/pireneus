#ifndef _SCENE_VEGETATION_H_
#define _SCENE_VEGETATION_H_

#include "math/math3d.h"
#include "renderer/render3d/render3d.h"
#include "scene/scene.h"
#include "scene/scene_view.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// Draws the vegetation of a scene's terrains (terrain/terrain_plants.h), as crowds (render3d.h). Each type goes from its
// model, at the level of detail that suits how far each plant is, to its impostor, then to nothing : all of it is decided
// plant by plant, the larger ones later than the others.
//
// What's on the GPU follows the terrains' plants, whoever changed them.

// Before begin_frame(), every frame, as scene_terrain_update() ; then scene_vegetation_end_update().
void scene_vegetation_update(const Terrain* terrain);
void scene_vegetation_end_update(void);
void scene_vegetation_clear(void); // the GPU must be idle

// Tells the streaming how closely it's seen. After scene_detail_begin().
void scene_vegetation_want(const Terrain* terrain, const Mat4* matrix, const SceneView* view);

// Gives all of it to render3d.h. After scene_detail_begin() ; `object` : whose terrain it is ; `matrix` : its, from the
// camera's origin. Those that are in the lighting in use (scene/scene_lighting.h) are drawn with it, chunk by chunk : where
// some were added or removed since, the probes light them until it's baked again.
void scene_vegetation_add(const SceneObject* object, const Terrain* terrain, const Mat4* matrix, const SceneView* view);

// An object that looks like a plant of that type : for what only knows objects (scene/scene_impostor.h).
void scene_vegetation_object(const TerrainPlantType* type, SceneObject* out_object);

// Gives render3d.h one of them, alone, where its own space is the world : to bake its impostor. 0 : there's nothing to see.
int scene_vegetation_add_model(const TerrainPlantType* type);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_VEGETATION_H_
