#ifndef _MESH_SIMPLIFY_H_
#define _MESH_SIMPLIFY_H_

#include <stdint.h>

#include "renderer/renderer.h" // MeshVertex only
#include "streaming/mesh_detail.h"

#ifdef __cplusplus
extern "C" {
#endif

// The same surface with fewer and fewer triangles, out of the same vertices : those of a level are among those of the one
// before, unchanged, so that anything there is per vertex (lightmap coordinates, skins) works for all of them.
//
// Edges are collapsed onto one of their ends, cheapest first : quadric errors (Garland and Heckbert) for the shape, and
// how far off the normals, colors and texture coordinates end up. Where vertices share a place but not the rest (texture
// seams, hard edges), all of them move together along that line, or each to the one that's the most like it, if it costs
// little. Nothing ever goes from a lightmap chart to another : what's between the two in the lightmap is someone else's.
//
// Not proxy/proxy_simplify.h, which only keeps the shape, for a surface that's baked again.

typedef struct
{
    uint32_t* indices;     // SDL_malloc()ed
    int index_count;
    float error;           // meters : how far from the surface, or how much its texture slides over it
} SimplifiedLevel;

// Fills `out_levels` with the surface itself, then simplified ones : each has about half the triangles of the one before,
// for as long as that works. Returns how many there are ; at most `max_levels`. `is_locked` : per vertex, those to leave
// where they are (what another mesh touches) ; may be NULL. `charts` : per vertex, NULL without a lightmap. Thread-safe.
int mesh_simplify(const MeshVertex* vertices, const uint32_t* indices, int index_count, const uint8_t* is_locked, const int* charts,
    SimplifiedLevel* out_levels, int max_levels);

#ifdef __cplusplus
}
#endif

#endif // _MESH_SIMPLIFY_H_
