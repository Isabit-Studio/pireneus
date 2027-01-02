#ifndef _BAKE_DATA_H_
#define _BAKE_DATA_H_

// Baked lighting and visibility, as the game uses it : lightmaps, the probe volume, the sun's static shadows,
// what's visible from where, and reflection probes. The editor bakes them (editor/authoring/bake/bake.h) ; a compiled
// game holds them in a format of its own, below.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BAKE_MAX_PROBE_LEVELS 4

typedef struct BakeResult BakeResult;

void bake_free(BakeResult* result);

// The object a mesh was baked as, from its key : bake_key() of its name. -1 : it wasn't.
uint32_t bake_key(const char* name); // FNV-1a
int bake_find_object(const BakeResult* result, uint32_t key);
int bake_object_count(const BakeResult* result);

// What tells its lightmaps from another bake's, or from the same scene's baked again. Never 0.
uint32_t bake_id(const BakeResult* result);

// Lightmaps : RGBA16F pages. Alpha : the sun's static shadows (1 : lit), with bake_sun_shadows() ; a little below 0 or
// above 1 along their edges, sharpened for filtering : to be clamped once filtered.
int bake_page_count(const BakeResult* result);
int bake_page_size(const BakeResult* result);
const uint16_t* bake_page_pixels(const BakeResult* result, int page);

// An object's lightmap : a UV per vertex (in page space), and each part's page (-1 : that part has none).
// 0 if it has none, or if its mesh changed since (a different vertex count).
int bake_object_lightmap(const BakeResult* result, int object, int vertex_count, const float** out_uvs, const int** out_part_pages,
    int* out_part_count);

// The chart each of its vertices is on, as its first and last texels in the page : x, y, x, y. Charts touch each
// other, and bicubic filtering reads farther than a texel away : it keeps to this rectangle
// (Render3DLightmap::rects). NULL : not known (an older bake).
const uint16_t* bake_object_lightmap_rects(const BakeResult* result, int object);

// Crowds : the same mesh in many places, vegetation. Each place has a rectangle of its own in a page, and they're all laid
// out the same way : an UV per vertex does for all of them.

// A place's light.
typedef struct
{
    uint16_t page;               // BAKE_NO_PAGE : none, the probes light it
    uint16_t x, y;               // its rectangle's corner, in texels
    uint16_t unused;
    uint16_t up[4];              // halves, for what stands for it from afar : what its faces turned up have on average, and how
    uint16_t down[4];            // much of the sun reaches it (fourth) ; those turned down. Up : its own, not the world's
} BakeCrowdLight;

#define BAKE_NO_PAGE 0xFFFFu

// Places that were baked together : a terrain's chunk. Found by their key, as long as they're the same.
typedef struct
{
    uint32_t key;
    int32_t crowd;
    int32_t first;               // in the crowd
    int32_t count;
} BakeCrowdGroup;

typedef struct
{
    uint32_t key;                // its mesh's : bake_key() of the model's path
    int32_t vertex_count;        // the same
    int32_t count;               // places
    const float* uvs;            // per vertex, in texels from a rectangle's corner ; NULL : it has no lightmaps
    const uint16_t* rects;       // the same for bake_object_lightmap_rects()
    const BakeCrowdLight* lights; // per place ; NULL with `uvs`
} BakeCrowdLightmaps;

int bake_crowd_count(const BakeResult* result);
const BakeCrowdLightmaps* bake_crowd(const BakeResult* result, int index);
const BakeCrowdGroup* bake_find_crowd_group(const BakeResult* result, uint32_t key); // NULL : not baked

// Whether the sun's shadows from the static geometry were baked : in the pages' alpha and the probes'
// (BakeProbeVolume). `out_direction` : toward the sun,
// as it was then. Only right while the sun stays there.
int bake_sun_shadows(const BakeResult* result, float out_direction[3]);

// The probe volume, laid out as render3d.h's Render3DProbeVolume reads it. 0 if there's none.
//
// `data` : a reference (its brick, its block of children, 2 uint32, ~0 : none) per root cell (no brick :
// outside the volumes) ; at
// blocks_offset, blocks of 27 references, a brick's children (x first, then y, z) ; at probes_offset,
// the bricks, 64 probes each, of 18 halves : red, green, blue and sky coefficients (4 each), validity,
// sun. A brick's outer probes are at its faces, shared with its neighbors.
typedef struct
{
    const void* data;
    uint32_t size;
    float origin[3];
    float spacing;           // the finest probes' ; a root cell is spacing * 3^levels wide
    int levels;
    int cells[3];            // root bricks
    uint32_t blocks_offset;
    uint32_t probes_offset;
    float sky_sh[9][3];      // the sky it was baked with, times its intensity
} BakeProbeVolume;

int bake_probe_volume(const BakeResult* result, BakeProbeVolume* out_volume);

// Whether there are probes around all of the static geometry : 0 if the volumes leave some out. What moves
// out there can't get the sun's baked shadows : the static objects must stay in the shadow maps.
int bake_probes_cover_scene(const BakeResult* result);

// Occlusion culling : the cell a point is in (-1 : outside of them all, or there's no data), and whether an object
// (bake_find_object()) is potentially visible from there. 1 when unknown.
int bake_culling_cell(const BakeResult* result, const float point[3]);
int bake_visible_from(const BakeResult* result, int cell, int object);

// Reflection probes : captured by the renderer itself (the editor does it, after the rest), stored here
// as equirectangular RGBA16F panoramas.
typedef struct
{
    uint32_t key;
    float position[3];
    float box_min[3];
    float box_max[3];
    float blend;
    int width;
    int height;
    const uint16_t* pixels;
} BakeReflectionProbe;

int bake_reflection_probe_count(const BakeResult* result);
const BakeReflectionProbe* bake_reflection_probe(const BakeResult* result, int index);

// --- Compiled (assets/pak.h) ------------------------------------------------------------------------
// The same, ready to be used where it was loaded : offsets are from the start of the header. The lightmap pages,
// the probes' data and the reflection probes' images aren't in it, they go straight to the GPU from entries of their own.

typedef struct
{
    uint32_t key;
    int32_t vertex_count;
    int32_t part_count;          // 0 : no lightmap
    uint32_t part_pages_offset;  // part_count int32
    uint32_t uvs_offset;         // vertex_count * 2 floats
    uint32_t rects_offset;       // vertex_count * 4 uint16 ; 0 : none
} BakeCompiledObject;

typedef struct
{
    uint32_t key;
    int32_t vertex_count;
    int32_t count;
    uint32_t uvs_offset;         // 0 : no lightmaps
    uint32_t rects_offset;
    uint32_t lights_offset;
} BakeCompiledCrowd;

typedef struct
{
    BakeProbeVolume probes;
    int32_t has_probes;
    int32_t probes_cover;
    int32_t page_size;
    int32_t page_count;
    int32_t object_count;
    int32_t has_sun;
    float sun_direction[3];
    int32_t has_culling;
    float culling_origin[3];
    float culling_cell;
    int32_t culling_cells[3];
    int32_t culling_objects;
    int32_t reflection_probe_count;
    uint32_t id;                       // bake_id()
    uint32_t objects_offset;           // BakeCompiledObject
    uint32_t culling_offset;
    uint32_t reflection_probes_offset; // BakeReflectionProbe
    int32_t crowd_count;
    int32_t crowd_group_count;
    uint32_t crowds_offset;            // BakeCompiledCrowd
    uint32_t crowd_groups_offset;      // BakeCrowdGroup
} BakeCompiledHeader;

BakeResult* bake_from_compiled(void* blob, size_t size); // takes the blob (SDL_free()d with the result) ; NULL if it's no such thing

#ifdef __cplusplus
}
#endif

#endif // _BAKE_DATA_H_
