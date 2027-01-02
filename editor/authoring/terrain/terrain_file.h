#ifndef _TERRAIN_FILE_H_
#define _TERRAIN_FILE_H_

#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// Terrain assets : terrain_serialize()'s bytes, compressed.

#define TERRAIN_EXTENSION ".terrain"

Terrain* terrain_load(const char* path); // NULL on failure
int terrain_save(const Terrain* terrain, const char* path); // 0 on failure

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_FILE_H_
