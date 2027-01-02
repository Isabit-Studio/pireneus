#ifndef _TERRAIN_PLANTS_H_
#define _TERRAIN_PLANTS_H_

#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// The vegetation of a terrain : trees, rocks, grass, by the tens of thousands. They aren't objects of the scene : a
// terrain's chunks hold them (TerrainChunk::plants), a few bytes each, and its types (Terrain::plant_types) tell what they
// are. scene/scene_vegetation.h draws them, physics/physics_terrain.h collides with them.
//
// "Up" is the terrain's own : they grow on planets and floating islands as they do on plains. They stand on the ground :
// when it's sculpted, they go up and down with it, and those that it's dug away from are gone.

// One that suits most models. Its model is yours to set : until then, there's no such type.
void terrain_default_plant_type(TerrainPlantType* out_type);

int terrain_count_plants(const Terrain* terrain, int type); // -1 : all of them

// Its rotation : a quaternion (x, y, z, w), local.
void terrain_plant_rotation(const TerrainPlant* plant, float out_rotation[4]);
// Where its model goes, local : its scale, its rotation, and how far its type sinks into the ground.
Mat4 terrain_plant_matrix(const Terrain* terrain, const TerrainPlant* plant);

// What tells whether a chunk's plants of a type are still those that the lighting was baked with : a hash of them, 0 if
// there are none, and the key they're found by then, for the terrain of an object.
uint32_t terrain_hash_plants(const Terrain* terrain, int chunk, int type);
uint32_t terrain_plants_bake_key(const char* object_name, int chunk, int type, uint32_t hash);

// The closest it may be to another of its type, in meters : what its density comes to.
float terrain_plant_spacing(const TerrainPlantType* type);

typedef struct
{
    uint32_t types;         // a bit each
    int everywhere;         // the whole terrain : the five below aren't used
    Vec3 center;            // local
    Vec3 normal;            // of the ground there
    float radius;           // meters
    float falloff;          // as TerrainBrush::falloff
    float strength;         // 0 to 1 : how much of what's missing is sown, of what's there is erased
    uint32_t seed;          // another one each time it's applied : the same would try the same places
} TerrainSowing;

// Adds plants where their types grow, no closer to each other than these allow : once it's full, it stays as it is.
// `patch` : as terrain_apply_brush()'s. Returns how many were added, or removed.
int terrain_sow(Terrain* terrain, const TerrainSowing* sowing, TerrainPatch* patch);
int terrain_erase_plants(Terrain* terrain, const TerrainSowing* sowing, TerrainPatch* patch);

// Puts the plants standing in a box of samples (included) back on the ground. Sculpting does it.
void terrain_settle_plants(Terrain* terrain, const int lo[3], const int hi[3], TerrainPatch* patch);

// Another terrain's types and plants, on this one's ground : those that don't grow there any more are left out.
void terrain_take_plants(Terrain* terrain, const Terrain* from);

// Their types changed : whoever keeps something made from them makes it again.
void terrain_touch_plants(Terrain* terrain);

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_PLANTS_H_
