#ifndef _PROXY_BVH_H_
#define _PROXY_BVH_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Triangles sorted in space, to find which one a point of a simplified surface stands for (proxy/proxy_bake.h). Queries
// are thread-safe.
typedef struct ProxyBvh ProxyBvh;

// `positions` : xyz per vertex. Both are copied as needed.
ProxyBvh* proxy_bvh_create(const float* positions, const uint32_t* indices, int triangle_count); // NULL without triangles
void proxy_bvh_free(ProxyBvh* bvh);

typedef struct
{
    int triangle;            // in the order they were given
    float barycentric[3];    // of each corner
    float distance;          // from the query's point, or along its ray (in direction's lengths)
} ProxyHit;

// The first triangle a ray meets, from either side, up to `max_distance`. 0 : none.
int proxy_bvh_raycast(const ProxyBvh* bvh, const float origin[3], const float direction[3], float max_distance, ProxyHit* out_hit);

// The closest one to a point, up to `max_distance`. Triangles whose plane turns away from `normal` (by more than about 70
// degrees, either side) only count if there's no other. 0 : none.
int proxy_bvh_closest(const ProxyBvh* bvh, const float point[3], const float normal[3], float max_distance, ProxyHit* out_hit);

// Whether there's any within `distance` of a point : quicker than finding the closest.
int proxy_bvh_near(const ProxyBvh* bvh, const float point[3], float distance);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_BVH_H_
