#ifndef _RENDER3D_DEBUG_VIEW_H_
#define _RENDER3D_DEBUG_VIEW_H_

// What the 3D renderer's debug tools can show. The tools themselves aren't part of the engine's runtime : see
// editor/authoring/render/render3d_debug.h.

#include "renderer/gpu.h"

// What the image shows of the scene, in place of its lit surfaces. In both pipelines, without bloom, TAA,
// screen-space reflections nor fog. Light is exposed and tone-mapped as usual ; surfaces without the data
// asked for (no lightmap...) are striped.
typedef enum
{
    RENDER3D_VIEW_LIT,               // the normal image

    // Materials
    RENDER3D_VIEW_ALBEDO,
    RENDER3D_VIEW_NORMALS,           // world space, normal maps included
    RENDER3D_VIEW_ROUGHNESS,
    RENDER3D_VIEW_METALLIC,
    RENDER3D_VIEW_EMISSIVE,
    RENDER3D_VIEW_OBJECTS,           // a color per render3d_add()

    // Light
    RENDER3D_VIEW_LIGHTING,          // everything in the same grey material
    RENDER3D_VIEW_INDIRECT,          // the diffuse light from afar alone
    RENDER3D_VIEW_INDIRECT_SOURCE,   // where it comes from : realtime GI, lightmap, probes, environment
    RENDER3D_VIEW_REFLECTIONS,       // the environment and the reflection probes
    RENDER3D_VIEW_AMBIENT_OCCLUSION,
    RENDER3D_VIEW_SUN_SHADOWS,       // baked and realtime
    RENDER3D_VIEW_SHADOW_CASCADES,
    RENDER3D_VIEW_LIGHT_COUNT,       // point and spot lights in each cluster, red from 16

    // Lightmaps
    RENDER3D_VIEW_LIGHTMAP,
    RENDER3D_VIEW_LIGHTMAP_DENSITY,  // its texels, against Render3DDebug::lightmap_density
    RENDER3D_VIEW_LIGHTMAP_PAGES,    // a color per page
    RENDER3D_VIEW_STATIC_SHADOWS,    // the sun's baked ones, from the lightmaps or the probes

    // The probe volume, on every surface, lightmapped or not
    RENDER3D_VIEW_PROBE_LIGHT,
    RENDER3D_VIEW_PROBE_DENSITY,     // a color per density level
    RENDER3D_VIEW_PROBE_VALIDITY,    // red : interpolated from probes buried in geometry
    RENDER3D_VIEW_PROBE_SKY,         // the share of the sky's light that arrives

    // Textures
    RENDER3D_VIEW_TEXEL_DENSITY,     // base color texels per pixel : what there is, against what shows

    RENDER3D_VIEW_COUNT
} Render3DDebugView;

// What the baked probes drawn in the scene show.
typedef enum
{
    RENDER3D_PROBES_HIDDEN,
    RENDER3D_PROBES_LIGHT,           // in red : buried in geometry
    RENDER3D_PROBES_DENSITY,
    RENDER3D_PROBES_VALIDITY,
    RENDER3D_PROBES_SKY,
    RENDER3D_PROBES_SUN,
    RENDER3D_PROBES_COUNT
} Render3DProbeShading;

typedef struct
{
    Render3DDebugView view;
    float lightmap_density;          // texels per meter : what RENDER3D_VIEW_LIGHTMAP_DENSITY shows in green

    // Drawn over the image, hidden by the scene : probes as spheres.
    Render3DProbeShading probe_shading; // the baked probe volume's (it has to be set)
    int show_bricks;                 // its bricks, a color per density level
    int show_realtime_probes;        // realtime GI's, while it runs
    int show_reflection_probes;      // as mirror balls, with their boxes
    float probe_size;                // the spheres' radius, relative to the probes' spacing
    float distance;                  // from the camera : no probe nor brick farther, meters

    // The volume's probes and bricks (bake_probe_layout()) in one buffer, one after the other ; NULL : none shown.
    GpuBuffer* probe_points;
    int probe_count;
    int brick_count;
} Render3DDebug;

#endif // _RENDER3D_DEBUG_VIEW_H_
