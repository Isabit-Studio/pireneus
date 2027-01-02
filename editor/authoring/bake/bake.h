#ifndef _BAKE_H_
#define _BAKE_H_

// Baked lighting and visibility, computed by ray tracing the static geometry, on the graphics card or on the CPU
// (BakeDevice) :
//
// - Lightmaps : each lightmapped mesh is unwrapped (its charts : faces, or a model's flat surfaces), the
//   charts packed into pages, a page per part (a material's triangles) ;
//   every texel then gathers the direct light of the baked lights, and the indirect light of all of them
//   and of the sky, bouncing around the scene (path tracing). Stored as irradiance / PI.
//   Each of its samples starts from a random point of the texel (stochastic anti-aliasing), so that shadows
//   have no stairs ; the noise is then filtered, the whole sharpened for the bicubic filtering it's read
//   with, and given a light grain.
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
// meanwhile. What the graphics card does goes through bake_update(), a slice per frame, so that the program
// stays usable. The result is saved next to the scene, and read back by bake_load().

#include <stdint.h>

#include "bake/bake_data.h"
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
    float see_through;       // 0 : solid, and what sees its back is inside something ; else leaves, seen from both sides,
                             // and how much of the light that bounces around goes through them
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

// The same static object, in thousands of places : vegetation. However many there are, its triangles are there once. Each
// place has a small lightmap of its own, as detailed as BakeSettings::crowd_memory lets them be.
typedef struct
{
    BakeMesh mesh;           // all of its parts are lightmapped ; its key is BakeCrowdLightmaps', its matrix isn't used
    const float (*places)[12]; // to world space : 3 rows each, scaled the same along its three axes
    int count;
    int lightmapped;         // 0 : it only blocks and bounces light
    const BakeCrowdGroup* groups; // all of its places, in order ; their `crowd` isn't used
    int group_count;
} BakeCrowd;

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

// What traces the rays. Whatever can't be had (hardware, drivers, memory) is replaced by the next one down,
// and the results only differ by their noise.
typedef enum
{
    BAKE_DEVICE_AUTO,        // the first of these that works
    BAKE_DEVICE_RAYTRACING,  // the graphics card's ray tracing hardware (DXR 1.1, VK_KHR_ray_query)
    BAKE_DEVICE_COMPUTE,     // the same with its ray tracing emulated : compute shaders going through a BVH
    BAKE_DEVICE_CPU          // every core, in any program : needs no renderer
} BakeDevice;

typedef struct
{
    BakeDevice device;
    int lightmaps;           // 0 : none, the probes light the static objects too (a fast bake) ; the sun's
                             // shadows then stay realtime, probes are too coarse for them
    float texels_per_meter;  // lightmap density
    int page_size;           // lightmap pages, texels per side
    int crowd_memory;        // MB that the crowds' lightmaps may take : they're less dense than the others' if needed
    int samples;             // rays per texel
    int aa_samples;          // how many of them also look at the baked lights and the sun : what smooths
                             // direct shadows' edges. At most `samples`
    int sharpness_enabled;   // 0 : the lightmaps stay as gathered, whatever `sharpness`
    float sharpness;         // 1 : makes up for what the bicubic filtering blurs ; beyond : crisper
    int grain_enabled;       // 0 : none, whatever `grain`
    float grain;             // noise left on purpose, relative to the light : 0.05 is light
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

// No volume : the whole scene, with all of the settings' densities (as one BAKE_VOLUME_SCENE).
BakeJob* bake_start(const BakeMesh* meshes, int mesh_count, const BakeCrowd* crowds, int crowd_count, const BakeLight* lights, int light_count,
    const BakeVolume* volumes, int volume_count, const BakeSettings* settings);
// Does what the bake waits for from the graphics card, for a few dozen milliseconds : to be called regularly,
// between frames, on the renderer's thread. Without it, a bake on the graphics card doesn't advance.
void bake_update(BakeJob* job);
float bake_progress(const BakeJob* job, const char** out_stage); // 0 to 1, and what it's doing
BakeDevice bake_device(const BakeJob* job); // what it runs on, never BAKE_DEVICE_AUTO
int bake_done(const BakeJob* job);
void bake_cancel(BakeJob* job);

// Waits for it, doing bake_update()'s work meanwhile (on the same thread, then) ; NULL if cancelled or
// failed. Frees the job.
BakeResult* bake_finish(BakeJob* job);

int bake_save(const BakeResult* result, const char* path); // absolute ; 0 on failure
BakeResult* bake_load(const char* path);                   // NULL if absent or unreadable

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

// The renderer itself captures reflection probes (the editor does it, after the rest) : added to a result.
void bake_set_reflection_probe(BakeResult* result, const BakeReflectionProbe* probe); // copies ; replaces the key's
BakeResult* bake_empty(void); // nothing baked yet : for captures alone

#ifdef __cplusplus
}
#endif

#endif // _BAKE_H_
