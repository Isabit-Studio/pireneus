#ifndef _PHYSICS_TERRAIN_H_
#define _PHYSICS_TERRAIN_H_

#include "box3d/box3d.h"
#include "terrain/terrain.h"

// A terrain's collisions, for physics.c only : a shape per chunk, on the same body, made of the same triangles as what's
// drawn up close, and one per plant whose type collides (terrain/terrain_plants.h). They're made here rather than cooked beforehand, as a game can change its terrains while it runs.

typedef struct TerrainShapes TerrainShapes;

// A model's convex hull, that stays as long as the shapes ; NULL : it has none.
typedef const b3HullData* (*TerrainHullSource)(void* context, const char* model);

// NULL if there's no memory left. `body` : a static one, as Box3D's meshes only collide on those.
TerrainShapes* terrain_shapes_create(const Terrain* terrain, b3BodyId body, const b3ShapeDef* def, b3Vec3 scale, TerrainHullSource hulls,
    void* context);

// Makes again the shapes of the chunks that changed, their plants' apart. `on_end` : two shapes stop touching, as one of them goes.
void terrain_shapes_update(TerrainShapes* shapes, const Terrain* terrain, void (*on_end)(void* context, b3ShapeId a, b3ShapeId b), void* context);

void terrain_shapes_destroy(TerrainShapes* shapes); // once its body is

#endif // _PHYSICS_TERRAIN_H_
