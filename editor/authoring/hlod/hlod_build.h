#ifndef _HLOD_BUILD_H_
#define _HLOD_BUILD_H_

#include <SDL3/SDL_atomic.h>

#include "hlod/hlod_data.h"
#include "proxy/proxy_scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// Builds a scene's HLODs (hlod/hlod_data.h) : sorts its objects' parts into cells, bakes a proxy for each one
// (proxy/proxy_bake.h), then coarser ones from these. Without a GPU, on every core ; called from a thread of its own by
// the editor, which goes on meanwhile, and by pireneus-build.
//
// Only what changed is baked again : the rest is taken from the previous file.

// Where a partitioned scene's objects are (world/world_partition.h) ; without it, parts go where they are, in cells of
// HlodSettings::cell_size, next to each other on the ground.
typedef struct
{
    int divided[3];          // the axes that the grid divides
    float cell_size;
    // An object's cell : x, y, z, level. NULL : as above.
    void (*cell)(const void* context, int object, const double bounds[6], int32_t out_cell[4]);
    const void* context;
    int streamed;            // its cells come and go : all of them need a proxy, to stand for what isn't there
} HlodGrid;

typedef struct
{
    SDL_AtomicInt done;      // proxies
    SDL_AtomicInt total;     // to bake ; 0 : not known yet
    SDL_AtomicInt reused;    // the others, taken from the previous file
    SDL_AtomicInt cancelled; // set to 1 to give up
} HlodProgress;

typedef enum
{
    HLOD_BUILD_FAILED,       // or cancelled
    HLOD_BUILD_UNCHANGED,    // the file is as it should be
    HLOD_BUILD_DONE          // the new one is at hlod_build_commit()'s to put in its place
} HlodBuildResult;

// `proxies` : created, not loaded yet. `grid` : NULL for a scene that isn't partitioned. `path` : the file, absolute.
HlodBuildResult hlod_build(ProxyScene* proxies, const HlodSettings* settings, const HlodGrid* grid, const char* path, HlodProgress* progress);

// Replaces the file by what was just built : nothing may have it open. 0 on failure.
int hlod_build_commit(const char* path);

#ifdef __cplusplus
}
#endif

#endif // _HLOD_BUILD_H_
