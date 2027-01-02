#ifndef _TERRAIN_GENERATE_H_
#define _TERRAIN_GENERATE_H_

#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// Makes a terrain out of noise : where sculpting starts from. The same settings always give the same terrain.

void terrain_default_generation(int kind, TerrainGeneration* out_generation);
float terrain_default_voxel_size(int kind);

// How many chunks it takes along each axis, and about how many of them have some ground to draw. 0 : it's too large.
int terrain_generation_chunks(int kind, float voxel_size, const TerrainGeneration* generation, int out_chunks[3], int* out_drawn);

// NULL if it's too large, or there's no memory left.
Terrain* terrain_generate(int kind, float voxel_size, const TerrainGeneration* generation);

// The same, in place of what was sculpted and painted : its layers, its other settings and its plants
// stay, on the new ground.
Terrain* terrain_regenerate(const Terrain* from, const TerrainGeneration* generation);

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_GENERATE_H_
