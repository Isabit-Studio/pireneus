#ifndef _BAKE_H_
#define _BAKE_H_

// Baked lighting and visibility, computed on the CPU (every core) by ray tracing the static geometry :
//
// - Lightmaps : each lightmapped mesh is unwrapped (its charts : faces, or a model's flat surfaces), the
//   charts packed into pages, a page per part (a material's triangles) ;
//   every texel then gathers the direct light of the baked lights, and the indirect light of all of them
//   and of the sky, bouncing around the scene (path tracing). Stored as irradiance / PI.
// - An adaptive probe volume (after Unity's) : irradiance probes (L1 spherical harmonics) for everything
//   without a lightmap, or for the whole scene (BakeSettings::lightmaps). Bricks of 4 x 4 x 4 probes, each
//   split into 27 three times denser ones where there's geometry, down to the finest spacing. Each probe
//   also knows how much of the sky reaches it, so that the sky can change without baking again.
// - The sun's static shadows : how much of its disk each texel and probe sees past the static geometry,
//   so that the renderer needn't draw that geometry into its shadow maps.
// - Occlusion culling : the space cut into cells, and for each the static objects visible from it
//   (a potentially visible set), sampled with rays.
//
// A bake runs on its own thread : bake_start() copies everything it needs, so the scene can change
// meanwhile. The result is saved next to the scene, and read back by bake_load().

#include <stdint.h>

#include "renderer/renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

// A range of a static object's triangles, drawn with one material : each has its own lightmap page.
typedef struct
{
    int first_index;
    int index_count;
    int lightmapped;         // 0 : no lightmap (the probes light it)
    int occludes;            // 0 : only lit, never blocks light (glass, alpha-tested foliage...)
} BakePart;

// A static object : its triangles, in the GPU mesh's own vertex order (lightmap UVs are per vertex).
typedef struct
{
    uint32_t key;            // identifies it from one bake to the next (its name's hash)
    const MeshVertex* vertices; // object space ; their colors are its albedo
    int vertex_count;
    const uint32_t* indices;
    int index_count;
    const int* vertex_charts; // the chart of each vertex (vertices of a chart share a plane) ; NULL : no lightmap
    float model[16];         // row-major, to world space
    float albedo[3];         // multiplies the vertex colors
    float emissive[3];
    int occludes;            // 0 : only lit, never blocks light (glass...)
    const BakePart* parts;   // NULL : one part, the whole mesh, with `occludes`
    int part_count;
} BakeMesh;

typedef enum
{
    BAKE_LIGHT_DIRECTIONAL,
    BAKE_LIGHT_POINT,
    BAKE_LIGHT_SPOT
} BakeLightType;

typedef struct
{
    BakeLightType type;
    float position[3];
    float direction[3];      // where it points ; for the directional light, where its light goes
    float color[3];          // times the intensity : the irradiance at 1 m, or the sun's
    float range;
    float spot_angle;        // degrees, full
    float spot_softness;
    int baked;               // 1 : its direct light too is baked ; 0 (mixed) : only its indirect light
    int static_shadows;      // directional : its shadows from the static geometry are baked (bake_sun_shadows())
    float angular_radius;    // directional : the sun's disk, radians : how soft those shadows are
} BakeLight;

#define BAKE_MAX_PROBE_LEVELS 4

typedef struct
{
    int lightmaps;           // 0 : none, the probes light the static objects too (a fast bake) ; the sun's
                             // shadows then stay realtime, probes are too coarse for them
    float texels_per_meter;  // lightmap density
    int page_size;           // lightmap pages, texels per side
    int samples;             // rays per texel
    int bounces;
    float probe_spacing;     // the finest probes' spacing, meters ; 0 : no probe volume
    int probe_levels;        // 1 to BAKE_MAX_PROBE_LEVELS densities, each three times coarser, away from geometry
    int probe_rays;
    float culling_cell;      // occlusion culling cells' size, meters ; 0 : none
    int sun_shadows;         // bake the sun's static shadows too (its light needs static_shadows)
    float sky_sh[9][3];      // the environment's irradiance / PI (Environment::sh) : what rays escaping see
    float sky_intensity;
} BakeSettings;

void bake_default_settings(BakeSettings* out_settings);

// Where the probes go, and how dense : several may overlap. Where they do, the first type below wins, then
// the smallest volume.
typedef enum
{
    BAKE_VOLUME_LOCAL,       // a box
    BAKE_VOLUME_SCENE,       // the static geometry, whatever its size
    BAKE_VOLUME_WORLD        // the static geometry, and the box
} BakeVolumeType;

typedef struct
{
    BakeVolumeType type;
    float center[3];         // the box ; ignored for BAKE_VOLUME_SCENE
    float half_axes[3][3];   // from its center to the middle of three faces, perpendicular to one another
    int min_level;           // its densities, among the settings' : 0 is probe_spacing, each next one three
    int max_level;           // times coarser. The finest where there's geometry, the coarsest elsewhere
} BakeVolume;

typedef struct BakeJob BakeJob;
typedef struct BakeResult BakeResult;

// No volume : the whole scene, with all of the settings' densities (as one BAKE_VOLUME_SCENE).
BakeJob* bake_start(const BakeMesh* meshes, int mesh_count, const BakeLight* lights, int light_count, const BakeVolume* volumes, int volume_count,
    const BakeSettings* settings);
float bake_progress(const BakeJob* job, const char** out_stage); // 0 to 1, and what it's doing
int bake_done(const BakeJob* job);
void bake_cancel(BakeJob* job);
BakeResult* bake_finish(BakeJob* job); // waits for it ; NULL if cancelled or failed. Frees the job.

int bake_save(const BakeResult* result, const char* path); // absolute ; 0 on failure
BakeResult* bake_load(const char* path);                   // NULL if absent or unreadable
void bake_free(BakeResult* result);

// Lightmaps : RGBA16F pages. Alpha : the sun's static shadows (1 : lit), with bake_sun_shadows().
int bake_page_count(const BakeResult* result);
int bake_page_size(const BakeResult* result);
const uint16_t* bake_page_pixels(const BakeResult* result, int page);

// An object's lightmap : a UV per vertex (in page space), and each part's page (-1 : that part has none).
// 0 if it has none, or if its mesh changed since (a different vertex count).
int bake_object_lightmap(const BakeResult* result, uint32_t key, int vertex_count, const float** out_uvs, const int** out_part_pages,
    int* out_part_count);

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

// The volume's probes and bricks, for debug tools to show : those in use, not what finer bricks replace.
// Levels : 0 is the finest density. Laid out as Render3DDebug::probe_points wants them.
typedef struct
{
    float position[3];
    uint32_t probe;          // its number in the volume's data ; the top 2 bits : its level
} BakeProbePoint;

typedef struct
{
    float corner[3];
    uint32_t level;          // it is spacing * 3^(level + 1) wide
} BakeProbeBrick;

// Fills whichever array isn't NULL ; their sizes : call it with NULLs first. 0 if there's no volume.
int bake_probe_layout(const BakeResult* result, BakeProbePoint* out_probes, int* out_probe_count, BakeProbeBrick* out_bricks, int* out_brick_count);

// Occlusion culling : whether an object is potentially visible from a point. 1 when unknown (no data,
// the point outside the cells, an object baked without culling data).
int bake_object_visible(const BakeResult* result, uint32_t key, const float point[3]);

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

void bake_set_reflection_probe(BakeResult* result, const BakeReflectionProbe* probe); // copies ; replaces the key's
int bake_reflection_probe_count(const BakeResult* result);
const BakeReflectionProbe* bake_reflection_probe(const BakeResult* result, int index);
BakeResult* bake_empty(void); // nothing baked yet : for captures alone

uint32_t bake_key(const char* name); // FNV-1a

#ifdef __cplusplus
}
#endif

#endif // _BAKE_H_
