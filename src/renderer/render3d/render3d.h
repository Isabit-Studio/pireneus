#ifndef _RENDER3D_H_
#define _RENDER3D_H_

// The engine's 3D renderer, written once on top of the GPU layer (renderer/gpu.h), with two pipelines
// that share almost everything : lighting, shadows, sky, ambient occlusion, post-processing.
//
// - Forward+ (RENDER3D_FORWARD_PLUS) : a depth prepass, then each object shaded where it is drawn.
//   The cheapest of the two, meant to rely on baked lighting.
// - Deferred+ (RENDER3D_DEFERRED_PLUS) : a triangle visibility buffer (The Forge), then one
//   full-screen pass shading every pixel exactly once, whatever the overdraw.
//
// Lighting is physically based (GGX, split-sum image-based lighting) ; the outdoors treatment (sun, sky,
// bounce light, height fog, contrast curve, vignette) comes from Inigo Quilez's articles.
//
// Per frame, after begin_frame() and before drawing into the window :
//     render3d_begin(&camera);
//     render3d_add(mesh, ...);        // every visible object
//     render3d_render(width, height); // every pass
//     render3d_present();             // draws the result into the window

#include "renderer/renderer.h"
#include "renderer/gpu.h"
#include "renderer/render3d/environment.h"
#include "math/math3d.h"
#include "math/world_position.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    RENDER3D_FORWARD_PLUS,
    RENDER3D_DEFERRED_PLUS
} Render3DPipeline;

// Where animated meshes are deformed (Render3DSkin).
typedef enum
{
    RENDER3D_SKINNING_AUTO,  // the GPU where it can, else the CPU
    RENDER3D_SKINNING_CPU,   // on every core (jobs/jobs.h)
    RENDER3D_SKINNING_GPU    // compute shaders ; where there are none, the CPU all the same
} Render3DSkinning;

typedef enum
{
    RENDER3D_TONEMAP_ACES,
    RENDER3D_TONEMAP_NEUTRAL,
    RENDER3D_TONEMAP_REINHARD,
    RENDER3D_TONEMAP_NONE
} Render3DTonemapper;

// How much GPU time to spend : project settings' quality presets fill this in.
typedef struct
{
    float render_scale;      // internal resolution, relative to the window
    int shadow_resolution;   // of each cascade
    int shadow_cascades;     // 1 to 4
    int shadow_samples;      // filter taps
    float shadow_distance;   // how far from the camera shadows reach, in meters
    int local_shadow_atlas;  // point and spot lights' shadows : the atlas' size (8 x 8 tiles)
    int local_shadow_lights; // at most this many lights cast shadows at once, the most important ones
    int ao_enabled;          // screen-space ambient occlusion (GTAO)
    int ao_slices;
    int ao_steps;
    int bloom_enabled;
    int fxaa_enabled;
    int msaa_samples;        // Forward+ : 1 (off), 2, 4 or 8
    int taa_enabled;         // temporal anti-aliasing, both pipelines
    float sharpness;         // contrast adaptive sharpening of the final image : 0 = off, to 1
    int ssr_enabled;         // Deferred+ : screen-space reflections
    int ssr_steps;
    int volumetrics_enabled; // light scattered by the fog (shafts, halos), in place of the analytic fog
    int volumetric_steps;
    int volumetric_local_lights; // the point and spot lights scatter too, not only the sun
    int gpu_driven;          // the GPU culls the objects and issues their draws (where it can, else the CPU)
    int gpu_occlusion_culling; // with gpu_driven : skips what's hidden behind the rest, with no baking
    int skinning;            // Render3DSkinning
    int lightmap_bicubic;    // lightmaps filtered with a cubic B-spline : their texels don't show. Else bilinear
    int gi_enabled;          // realtime global illumination (ray tracing GPUs) : replaces the baked lighting
    int gi_rays;             // per probe and frame
    float gi_spacing;        // meters between probes (coarser for big scenes)
    int gi_lights;           // how many point and spot lights bounce (the first ones added)
} Render3DQuality;

// The image's look.
typedef struct
{
    float exposure_ev;       // on top of the automatic exposure derived from the environment
    Render3DTonemapper tonemapper;
    float bloom_strength;
    float contrast;          // Quilez's S-curve, 0 to 1
    float saturation;        // 1 = unchanged
    float vignette;
    float ao_radius;         // meters
    float ao_power;
    float sky_intensity;
    float bounce_strength;   // Quilez's bounce light
    float sun_softness;      // penumbra width, relative to the real sun's
    float fog_density;       // 0 = off
    float fog_height_falloff;
    float fog_base_height;
    float fog_color[3];
    float fog_sun_color[3];
    float fog_sun_power;
    float ssr_distance;      // meters : how far reflection rays go
    float ssr_thickness;     // meters : how thick surfaces are, for rays passing behind them
    float volumetric_distance;   // meters : how far the volumetric fog is computed
    float volumetric_anisotropy; // 0 = scatters evenly, toward 1 = mostly forward (glow around lights)
    float volumetric_intensity;
    float cloud_coverage;    // procedural clouds : 0 = none, to 1 = overcast
    float cloud_density;
    float cloud_altitude;    // meters
    float cloud_scale;       // meters : the size of their features
    float cloud_wind[2];     // m/s, along X and Z
    float cloud_shadows;     // 0 to 1 : how much they shade the ground
} Render3DLook;

void render3d_default_quality(Render3DQuality* out_quality);
void render3d_default_look(Render3DLook* out_look);

typedef struct
{
    float base_color[4];
    float emissive[3];
    float metallic;
    float roughness;
    float normal_scale;
    float occlusion_strength;
    float alpha_cutoff;              // 0 : opaque
    int ignore_vertex_color;         // base_color alone, rather than multiplied by the mesh's vertex colors
    int normal_y_down;               // the normal map's green points down (DirectX's convention) ; else up
    float uv_scale[2];
    float uv_offset[2];
    Texture* base_color_texture;     // NULL : none. sRGB-encoded
    Texture* normal_texture;         // tangent space ; its blue is ignored (rebuilt : two-channel BC5 works)
    Texture* metallic_roughness_texture; // G = roughness, B = metallic
    Texture* emissive_texture;
    Texture* occlusion_texture;
    GpuBuffer* terrain_layers;       // a terrain's (scene/scene_terrain.h), in place of all the above ; NULL : it isn't one.
                                     // Vertex colors are then how much of each layer there is
} PbrMaterial;

void render3d_default_material(PbrMaterial* out_material);

// Everything the renderer is given has its position in floats, relative to an origin in the world that the caller moves
// along with the camera (world_follow_origin()). What outlives a frame (temporal anti-aliasing, the realtime GI's
// probes, the clouds) follows when it changes. All zeros : the world's own.
typedef struct
{
    WorldPos origin;
    Mat4 view;
    Mat4 projection;
    Vec3 eye;
    float near_plane;
    float far_plane;
    float gi_distance;       // realtime GI : its probes are around the camera, this far (meters) ; 0 : over all that's drawn,
                             // for scenes that are there whole
} Render3DCamera;

typedef enum
{
    RENDER3D_LIGHT_POINT,
    RENDER3D_LIGHT_SPOT
} Render3DLightType;

// A point or spot light ; the sun is the environment's (render3d_set_environment()). There's no set limit
// to how many a frame has : they're sorted into clusters of the view, and each pixel only goes through
// those near it.
typedef struct
{
    Render3DLightType type;
    float position[3];
    float direction[3];      // spot : where it points, normalized
    float color[3];
    float intensity;         // the irradiance it gives at 1 m (on its axis), in the sun's units
    float range;             // meters : nothing is lit farther than this
    float spot_angle;        // spot : the cone's full angle, in degrees
    float spot_softness;     // spot : 0 = a hard edge, 1 = fading all the way from the axis
    int cast_shadows;
    uint32_t id;             // the same from frame to frame (an object's index...) : shadows that didn't change are kept
} Render3DLight;

void render3d_default_light(Render3DLight* out_light);

#define RENDER3D_MAX_DRAWS 4095 // render3d_add() ignores the ones after that

int render3d_create(void); // after create_renderer() ; 0 if the GPU can't run it
int render3d_realtime_gi_supported(void);
void render3d_destroy(void);

void render3d_set_pipeline(Render3DPipeline pipeline);
Render3DPipeline render3d_pipeline(void);
void render3d_set_settings(const Render3DQuality* quality, const Render3DLook* look);

// The sky and the light. `sun_direction` (toward the sun) and `sun_color` are what light the scene ; an
// HDR environment's own sun (Environment::has_sun) is usually what to pass. May not be NULL.
void render3d_set_environment(const Environment* environment, const float sun_direction[3], const float sun_color[3]);

void render3d_begin(const Render3DCamera* camera);

// Baked lighting (see bake/bake.h) : an object's lightmap, its diffuse light from afar (direct light of
// baked lights, and every light's indirect one), irradiance / PI in RGBA16F. Alpha : the sun's static
// shadows, read with Render3DDrawOptions::static_shadows.
typedef struct
{
    Texture* texture;        // the atlas page
    GpuBuffer* uvs;          // a float2 per vertex of the mesh, in the object's chart space
    float scale_offset[4];   // that space into the page : xy scale, zw offset
    GpuBuffer* rects;        // 4 uint16 per vertex : the first and last texels (x, y, x, y, of `texture` itself) that
                             // its triangles may read : what's next to them is another surface's. NULL : no limit
} Render3DLightmap;

// An animated object, in its pose of this frame (animation/animation.h computes it). It must stay as it is until
// render3d_render(), which deforms the mesh once for all the draws of the object : give them the same pointer,
// one draw after the other. Realtime GI lights animated objects, but its rays don't see them.
typedef struct
{
    const MeshVertex* vertices; // the mesh's, in their bind pose : what the CPU starts from
    const VertexSkin* skins;    // one per vertex, the strongest influence first
    int vertex_count;
    GpuBuffer* skins_buffer;    // `skins`, in a gpu_create_buffer() ; NULL : always skinned on the CPU
    const float* joints;        // 12 floats each : from the mesh's bind pose to the object's space (animator_joint_matrices())
    int joint_count;
    float bounds[6];            // around the pose : used in place of render3d_add()'s
    uint32_t revision;          // changes with the pose : cached shadows are drawn again
} Render3DSkin;

typedef struct
{
    const Render3DLightmap* lightmap; // NULL : lit by the probe volume, or the environment
    int hidden_from_view;    // occlusion culling : not drawn from the camera, its shadows still are
    int static_shadows;      // static, its sun shadows baked : left out of the shadow maps while the probe
                             // volume has the sun's (Render3DProbeVolume::sun_shadows) ; its lightmap's
                             // alpha shadows it
    const Render3DSkin* skin; // NULL : the mesh as it is
    int has_skirts;          // some of its triangles only fill the cracks next to it, with the normals of the surface
                             // they go down from : seen from behind, they're still lit as that surface
    const struct Render3DCrowdLightmap* crowd_lightmap; // a crowd's, in place of `lightmap` ; only read by the call, but for its groups
    int no_shadows;          // casts none : neither the sun's nor a light's
    float fade;              // 0 : whole. To 1 : how many of its pixels are left to what's taking its place, an impostor drawn
                             // with the same value
} Render3DDrawOptions;

// One object to draw this frame : `index_count` indices of `mesh` from `first_index`, `model` being its
// world matrix (row-major), `bounds` its local bounds (min xyz, max xyz) or NULL to never cull it.
// `options` may be NULL.
void render3d_add(Mesh* mesh, int first_index, int index_count, const float model[16], const float bounds[6], const PbrMaterial* material,
    const Render3DDrawOptions* options);

// What's drawn in place of an object that's far away, from images of it taken all around (impostor/impostor.h).
typedef struct
{
    Mesh* box;               // around the object : where to look for it
    float bounds[6];         // the same : min xyz, max xyz
    Texture* base_color;     // the views, in a grid ; alpha : their coverage
    Texture* normal;
    Texture* surface;        // occlusion, roughness, metallic ; alpha : depth
    Texture* emissive;       // NULL : none
    Texture* light;          // its lightmap's ; NULL : none, lit like what has no lightmap
    int frames;              // the grid is frames * frames
    int frame_size;          // texels
    int from_above;          // no view from below
    float center[3];         // the sphere they're around
    float radius;
    float emissive_scale;
} Render3DImpostor;

// `options` : its lightmap and its skin are ignored. Realtime GI lights it, but its rays don't see it.
void render3d_add_impostor(const Render3DImpostor* impostor, const float model[16], const Render3DDrawOptions* options);

// --- Crowds ---------------------------------------------------------------------------------------------
// The same object, tens of thousands of times : a forest, a meadow. Each of its members is a few bytes in a buffer that stays
// as it is from frame to frame ; what the camera sees of them is found at each frame, and drawn in a few calls. Each may have
// a lightmap of its own (Render3DCrowdLightmap) ; realtime GI lights them, but its rays don't see them.

// Where a member is, in the crowd's space. In a gpu_create_buffer(), one after the other.
typedef struct
{
    float position[3];
    float scale;
    int16_t rotation[4];     // a quaternion (x, y, z, w) : 32767 for 1
} Render3DCrowdMember;

// Members next to each other, that are culled together first.
typedef struct
{
    const Render3DCrowdMember* members;
    const float* spheres;    // 4 floats each : around the member, center and radius, in the crowd's space
    int first;               // of them in the buffer
    int count;
    float sphere[4];         // around all of them
    float scale[2];          // the smallest and the largest
} Render3DCrowdGroup;

typedef struct
{
    GpuBuffer* members;
    const Render3DCrowdGroup* groups;
    int group_count;
} Render3DCrowd;

// A member's light : a rectangle in a lightmap page, and for an impostor, which has no texel of it to read, what there is in
// it on average.
typedef struct
{
    uint32_t page;           // gpu_texture_index() + 1 ; 0 : none, it's lit like what has no lightmap
    uint16_t corner[2];      // in texels
    uint16_t up[4];          // halves : what faces its own +Y gets, and how much of the sun there is, as a lightmap's alpha
    uint16_t down[4];        // what faces the other way does
} Render3DCrowdLight;

// What's baked of a crowd.
typedef struct Render3DCrowdLightmap
{
    GpuBuffer* lights;       // a Render3DCrowdLight per member ; NULL : none
    GpuBuffer* uvs;          // a float2 per vertex of the mesh, in texels from the corner of a member's rectangle ; not for impostors
    GpuBuffer* rects;        // Render3DLightmap's, from that corner too
    int page_size;           // the pages' sides, in texels
    int shadowed;            // the sun's shadows are in the lightmaps' alpha, as with a mesh's static_shadows
    const uint8_t* baked_groups; // a byte per group : 1 if its members are in the bake, whose shadows static_shadows is then about
} Render3DCrowdLightmap;

// How far from the camera members are drawn : they appear from appear[0] to appear[1], and leave from leave[0] to leave[1],
// as Render3DDrawOptions::fade does ; something else that leaves over the same distances may take their place. Meters, for a
// scale of 1 : twice as far for those that are twice as large.
typedef struct
{
    float appear[2];
    float leave[2];
} Render3DCrowdRange;

#define RENDER3D_ALWAYS { { -2.0f, -1.0f }, { 1e30f, 2e30f } }

// Like render3d_add() : `model` is the crowd's matrix. What `crowd` points at has to stay as it is until render3d_render().
// Of the options, only crowd_lightmap, static_shadows and no_shadows count.
void render3d_add_crowd(Mesh* mesh, int first_index, int index_count, const float model[16], const PbrMaterial* material, const Render3DCrowd* crowd,
    const Render3DCrowdRange* range, const Render3DDrawOptions* options);
void render3d_add_impostor_crowd(const Render3DImpostor* impostor, const float model[16], const Render3DCrowd* crowd, const Render3DCrowdRange* range,
    const Render3DDrawOptions* options);

// The baked probe volume (bake/bake.h's layout, in one GPU buffer) : the diffuse light of everything
// that has no lightmap. NULL : none, the environment's light instead.
typedef struct
{
    GpuBuffer* buffer;
    float origin[3];         // the grid's corner
    float spacing;           // the finest probes', meters ; a root cell is spacing * 3^levels wide
    int levels;              // of density
    int cells[3];            // root cells
    uint32_t blocks_offset;  // in the buffer, bytes : the bricks' children
    uint32_t probes_offset;  // the bricks' probes
    float sky_sh[9][3];      // the sky it was baked with : the current one's difference is added at runtime
    int sun_shadows;         // the probes and lightmaps hold the sun's shadows from the static geometry :
                             // objects with static_shadows aren't drawn into the sun's shadow maps, and
                             // when none is left to draw, there are none at all
} Render3DProbeVolume;

void render3d_set_probe_volume(const Render3DProbeVolume* volume);

// A reflection probe (environment probe), for this frame : a capture of the scene (see
// environment_create_from_pixels()), reflected by what's inside its box, box-projected.
typedef struct
{
    const Environment* environment;
    float position[3];       // where it was captured
    float box_min[3];        // world space
    float box_max[3];
    float blend;             // meters : the fade inside the box's walls
} Render3DReflectionProbe;

void render3d_add_reflection_probe(const Render3DReflectionProbe* probe);

// The last render3d_render()'s lit image (RGBA16F, its internal resolution), before tone mapping : what a
// reflection probe captures. Valid until the next render ; without TAA, it's the final HDR image.
Texture* render3d_hdr_image(void);
void render3d_add_light(const Render3DLight* light);

void render3d_render(int width, int height);
void render3d_present(void);

// A view-projection's planes, normalized, toward the inside : left, right, bottom, top, near, far.
void render3d_frustum_planes(Mat4 view_projection, float out_planes[6][4]);

// What culling did. With the GPU-driven path, the GPU's counts come a frame or two late.
typedef struct
{
    int gpu_driven;          // whether the last frame was
    int objects;             // added by render3d_add()
    int impostors;           // and by render3d_add_impostor(), of them
    int drawn;               // from the camera
    int occluded;            // in the camera's view, but hidden : skipped by the GPU occlusion culling
    int triangles;           // of the drawn ones
    int shadow_casters;      // drawn into the sun's cascades, one count per cascade
    int crowd_members;       // drawn from the camera, not counted above : their triangles are
    int crowd_impostors;     // of them
    float crowds_cpu_ms;     // what finding them took
    int skinned_objects;     // animated ones, and their vertices
    int skinned_vertices;
    int skinned_on_gpu;
    float skinning_cpu_ms;   // the CPU's part : all of it, or only what it takes to ask the GPU
} Render3DStats;

void render3d_get_stats(Render3DStats* out_stats);

int render3d_gpu_driven_supported(void);
int render3d_gpu_skinning_supported(void);

#ifdef __cplusplus
}
#endif

#endif // _RENDER3D_H_
