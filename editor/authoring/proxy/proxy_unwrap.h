#ifndef _PROXY_UNWRAP_H_
#define _PROXY_UNWRAP_H_

#include <stdint.h>

#include "proxy/proxy_simplify.h"

#ifdef __cplusplus
extern "C" {
#endif

// Lays a surface out flat, to bake a texture for it : cut into charts (connected triangles facing about the same way,
// that a plane projects without overlaps), then packed into a rectangle.

typedef struct
{
    float normal[3];         // the plane it's projected on
    float axis_u[3];         // its axes : cross(axis_u, axis_v) is the normal
    float axis_v[3];
    float min[2];            // along both
    float size[2];
} ProxyChart;

typedef struct
{
    ProxyChart* charts;
    int chart_count;
    int* triangle_charts;    // per triangle
} ProxyCharts;

// `texel_size` : about how large the texture's texels will be, which is how finely overlaps are looked for.
void proxy_charts_create(const ProxyGeometry* geometry, float texel_size, ProxyCharts* out_charts);
void proxy_charts_free(ProxyCharts* charts);

typedef struct
{
    int width, height;
    int x, y;                // found by proxy_pack()
    int padding;             // the caller's : how much of it, on each side, isn't used
} ProxyRect;

// Finds each rectangle a place, without rotating them. 0 if they don't all fit.
int proxy_pack(ProxyRect* rects, int count, int width, int height);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_UNWRAP_H_
