#ifndef _PROXY_SIMPLIFY_H_
#define _PROXY_SIMPLIFY_H_

#include <stdint.h>

#include "proxy/proxy_bvh.h"

#ifdef __cplusplus
extern "C" {
#endif

// Fewer triangles for the same shape, seen from far enough : edges are collapsed in the order of what each costs,
// measured with quadric errors (Garland and Heckbert).
//
// Only positions matter here. What's simplified gets new texture coordinates and its surface baked again
// (proxy/proxy_bake.h), so that neither texture seams nor hard edges hold the collapses back, and separate objects that
// touch each other become one surface.

typedef struct
{
    float* positions;       // xyz per vertex, SDL_malloc()ed
    int vertex_count;
    uint32_t* indices;      // SDL_malloc()ed
    int index_count;
} ProxyGeometry;

typedef struct
{
    float max_error;        // how far the surface may move, in the positions' unit ; 0 : only what changes nothing
    float weld_distance;    // first, vertices closer than about this become one ; 0 : only those at the same place
    float drop_size;        // connected pieces smaller than this go away, unless they cover a surface together ; 0 : none do
    int max_triangles;      // goes past max_error to get there ; 0 : no limit
    const ProxyBvh* source; // the surface as it was : nothing appears away from it, as a sheet over a lattice's holes
                            // would ; NULL : not checked
} ProxySimplifySettings;

// In place. Returns how far the surface moved, at most.
float proxy_simplify(ProxyGeometry* geometry, const ProxySimplifySettings* settings);

void proxy_geometry_free(ProxyGeometry* geometry);

// Each vertex's first one at the same place (or itself), SDL_malloc()ed : what connects triangles whatever their normals
// and texture coordinates. `stride` : floats from a position to the next.
int* proxy_weld(const float* positions, int stride, int vertex_count);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_SIMPLIFY_H_
