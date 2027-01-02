#ifndef _RENDER3D_INTERNAL_H_
#define _RENDER3D_INTERNAL_H_

// What the 3D renderer's files share : render3d.c (the API, and the passes both pipelines run),
// forward_plus.c and deferred_plus.c. Not part of the public API.

#include <stdint.h>

#include "renderer/gpu.h"
#include "renderer/render3d/render3d.h"
#include "renderer/render3d/render3d_debug_view.h"

#define R3_MAX_DRAWS RENDER3D_MAX_DRAWS // Deferred+'s visibility buffer ID holds 12 bits of draw (all ones means "empty")
#define R3_MAX_CASCADES 4
#define R3_NO_TEXTURE 0xFFFFFFFFu
#define R3_MAX_LIGHTS 16384
#define R3_MAX_REFLECTION_PROBES 64

// Mirrors Frame in render3d_common.slang, field for field.
typedef struct
{
    float view_projection[16];
    float inverse_view_projection[16];
    float view[16];
    float inverse_projection[16];
    float camera_position[4];
    float sun_direction[4];
    float sun_color[4];
    float sh[9][4];
    float environment[4];
    uint32_t environment_textures[4];
    float fog_inscatter[4];
    float fog_sun[4];
    float fog_params[4];
    float shadow_view_projection[R3_MAX_CASCADES][16];
    float cascade_far[4];
    uint32_t shadow_textures[4];
    float shadow_texel_world[4];
    float shadow_depth_range[4];
    float shadow_params[4];
    float resolution[4];
    float cluster_params[4];
    uint32_t cluster_grid[4];
    uint32_t light_data[4];
    uint32_t local_shadows[4];
    float reprojection[16];
    float jitter[4];
    float clouds[4];
    float clouds_motion[4];
    float volumetrics[4];
    float probe_origin[4];
    uint32_t probe_grid[4];
    uint32_t probe_layout[4];
    uint32_t reflection_probes[4];
    float gi_origin[4];
    uint32_t gi_grid[4];
    uint32_t gi_textures[4];
    float probe_params[4];
    float probe_sky[9][4];
} R3Frame;

// Mirrors ReflectionProbe in render3d_common.slang.
typedef struct
{
    float position[4];
    float box_min[4];
    float box_max[4];
} R3ReflectionProbe;

// Mirrors Light in render3d_common.slang.
typedef struct
{
    float position_range[4];
    float color[4];
    float direction_type[4];
    float spot_shadow[4];
} R3Light;

// Mirrors ShadowTile.
typedef struct
{
    float view_projection[16];
    float rect[4];
    float params[4];
} R3ShadowTile;

// Mirrors Instance in render3d_common.slang.
typedef struct
{
    float model[12];
    float normal_matrix[12];
    uint32_t geometry[4];
    float base_color[4];
    float emissive[4];
    float surface[4];
    uint32_t textures[4];
    uint32_t textures2[4];
    float uv_transform[4];
    uint32_t lightmap[4];
    float lightmap_transform[4];
} R3Instance;

// What every pass pushes (see Push in render3d_common.slang).
typedef struct
{
    uint32_t ids[4];    // x : frame buffer ; y : frame data offset ; z : instances offset ; w : draw index
    uint32_t inputs[4]; // the pass's textures
    float params[4];
    float params2[4];
} R3PassConstants;

typedef struct
{
    Mesh* mesh;
    int first_index;
    int index_count;
    float center[3];  // world-space bounding sphere
    float radius;     // < 0 : no bounds, never culled
    float extent[3];  // world-space box : center +- extent
    int hidden;       // occlusion culling : not from the camera
    const Render3DSkin* skin; // NULL : not animated
    int static_shadow; // its sun shadows are baked : not drawn into the cascades when they are in use
    int no_shadows;
} R3Draw;

// What a draw goes through, in each pass : a pipeline of its own.
typedef enum
{
    R3_OPAQUE,
    R3_MASKED,         // alpha-tested, with a texture to cut holes with ; or fading away
    R3_IMPOSTOR,       // shaders/impostor_common.slang
    R3_KIND_COUNT
} R3DrawKind;

// R3Instance::geometry[3] (render3d_common.slang).
#define R3_FLAG_MASKED 1u
#define R3_FLAG_IGNORE_VERTEX_COLOR 2u
#define R3_FLAG_NORMAL_Y_DOWN 4u
#define R3_FLAG_TERRAIN 8u
#define R3_FLAG_IMPOSTOR 16u
#define R3_FLAG_FADE_SECOND 32u
#define R3_FLAG_SKIRTS 64u
#define R3_FLAG_CROWD 128u
#define R3_FLAG_FADE_SHIFT 8
#define R3_FLAG_FADE_MASK (0xFFu << R3_FLAG_FADE_SHIFT)

// The frame being rendered, as both pipelines see it.
typedef struct
{
    Render3DQuality quality;
    Render3DLook look;
    Render3DCamera camera;
    Render3DDebug debug;

    R3Instance instances[R3_MAX_DRAWS];
    R3Draw draws[R3_MAX_DRAWS];
    uint8_t in_view[R3_MAX_DRAWS]; // inside the camera's frustum this frame (CPU culling only)
    int gpu_driven;                // this frame : drawn by r3_culling_draw(), not object by object
    int draw_count;
    int crowd_draw_count;          // of the instances, after those of `draws` (render3d_crowd.c)

    Render3DLight lights[R3_MAX_LIGHTS];
    int light_count;

    Render3DReflectionProbe reflection_probes[R3_MAX_REFLECTION_PROBES];
    int reflection_probe_count;

    int width;        // internal resolution
    int height;

    // Shared targets, at the internal resolution : the scene's depth (written by each pipeline's
    // first pass) and its lit HDR image (written by its second).
    Texture* depth_target;
    Texture* hdr_target;

    // What shaders read the scene's depth from : depth_target, or with MSAA its samples resolved.
    Texture* scene_depth;
    int msaa_samples;    // the targets', Forward+ only
    int ssr;             // the targets', Deferred+ only
} R3State;

extern R3State r3;

Texture* r3_create_target(int width, int height, GpuFormat format, unsigned usage);
void r3_destroy_target(Texture** texture);
GpuPipeline* r3_screen_pipeline(const char* fragment_shader, GpuFormat format, GpuBlend blend);
void r3_fullscreen_pass(Texture* target, GpuPipeline* pipeline, const R3PassConstants* constants);
R3DrawKind r3_draw_kind(int draw);
int r3_sun_caster(const R3Draw* draw); // drawn into the sun's cascades : not when its shadows are baked and in use
int r3_sphere_in_frustum(const float center[3], float radius, const Mat4* view_projection);
// The same, for many spheres : the planes (left, right, bottom, top, near ; normalized) computed once.
void r3_frustum_planes(const Mat4* view_projection, float planes[5][4]);
int r3_sphere_in_planes(const float planes[5][4], const float center[3], float radius);
// What render3d_add() and render3d_add_impostor() make of an instance, but for its matrices.
void r3_fill_material(R3Instance* instance, const PbrMaterial* material);
void r3_fill_impostor(R3Instance* instance, const Render3DImpostor* impostor);
void r3_fill_matrices(R3Instance* instance, const float model[16]);
R3DrawKind r3_instance_kind(const R3Instance* instance);

// Crowds (render3d_crowd.c) : culled on the CPU, for every view at once. None of them is in r3.draws : what goes through
// those doesn't see them. r3_crowds_prepare() runs before the instances are uploaded : it adds its own after them.
void r3_crowds_begin(void);
void r3_crowds_destroy(void);
float r3_crowds_top(Vec3 direction);  // how far they go that way ; -1e30 : there are none
int r3_sun_shadows_baked(void);      // whether what has static_shadows is left out of the cascades
int r3_crowds_cast_shadows(void);   // the sun's
void r3_crowds_prepare(const Mat4* view_projection, const float cascade_planes[][6][4], int cascades, Render3DStats* stats);
void r3_crowds_draw(R3PassConstants* constants, R3DrawKind kind); // from the camera, the pipeline bound
int r3_crowds_draw_cascade(R3PassConstants* constants, int cascade, R3DrawKind kind); // how many casters
// Into a tile of a light's shadows : what it depends on, then the drawing itself.
uint64_t r3_crowds_hash_tile(uint64_t hash, const float reach[4], const float planes[5][4], int* out_has_casters);
void r3_crowds_draw_tile(R3PassConstants* constants, const float reach[4], const float planes[5][4], R3DrawKind kind);

// Animated meshes (render3d_skinning.c) : r3_skinning_prepare() before any pass and before the instances are
// uploaded (it points them at their deformed vertices), then r3_skinning_dispatch() records the GPU's part.
int r3_skinning_create(void);
void r3_skinning_destroy(void);
int r3_skinning_gpu_available(void);
void r3_skinning_prepare(Render3DStats* stats);
void r3_skinning_dispatch(const R3PassConstants* constants);

// Point and spot lights (render3d_lights.c) : clustering, and their shadows' atlas. r3_lights_prepare()
// runs before any pass is recorded (it may recreate the atlas) and fills the frame's light fields ;
// r3_lights_render_shadows() records the tiles that changed.
int r3_lights_create(void);
void r3_lights_destroy(void);
int r3_lights_prepare(R3Frame* frame, const Mat4* view_projection);
void r3_lights_render_shadows(R3PassConstants* constants);

// Realtime GI (render3d_gi.c) : r3_gi_prepare() before any pass (1 if it runs this frame), then
// r3_gi_update() records its passes, before the pipelines'.
int r3_gi_create(void);
void r3_gi_destroy(void);
int r3_gi_available(void);
int r3_gi_prepare(R3Frame* frame);
void r3_gi_update(R3PassConstants* constants);

// The debug tools, which only the editor has (editor/authoring/render/render3d_debug.c). Without them (NULL), the
// debug views' pipelines aren't created either, and r3.debug stays all zero : the normal image.
typedef struct
{
    int (*create)(void);
    void (*destroy)(void);
    void (*destroy_targets)(void);
    int (*prepare)(void); // before any pass : 1 if there's an overlay to draw
    void (*draw)(R3PassConstants* constants, Texture* target, float exposure, const R3Frame* frame); // over the tone-mapped image
} R3DebugHooks;

extern const R3DebugHooks* r3_debug_hooks;

// GPU-driven rendering (render3d_culling.c). The views objects are culled for, each with its own draws :
// the camera's in two parts with occlusion culling, what was visible last frame, then the rest.
typedef enum
{
    R3_VIEW_CAMERA,
    R3_VIEW_CAMERA_LATE,
    R3_VIEW_CASCADE_0,
    R3_VIEW_COUNT = R3_VIEW_CASCADE_0 + R3_MAX_CASCADES
} R3View;

int r3_culling_create(void);
void r3_culling_destroy(void);
int r3_culling_available(void);
int r3_culling_create_targets(void);
void r3_culling_destroy_targets(void);

// Before any pass : uploads the frame's objects ; 0 if this frame is to be drawn from the CPU. Cascades'
// planes : as r3_frustum_planes(), then the far one.
int r3_culling_prepare(const Mat4* view_projection, const float cascade_planes[][6][4], int cascades);
void r3_culling_begin(const R3PassConstants* constants); // culls every view, the camera's first phase

// Between two passes over the same depth target, the second one drawing R3_VIEW_CAMERA_LATE : tells what that
// depth leaves visible. 0 without occlusion culling : R3_VIEW_CAMERA was everything.
int r3_culling_occlusion(const R3PassConstants* constants, Texture* depth, int samples);
int r3_culling_two_phases(void); // whether R3_VIEW_CAMERA_LATE holds draws this frame
void r3_culling_end(void);       // after the last of them
void r3_culling_draw(R3PassConstants* constants, R3View view, R3DrawKind kind); // inside a pass, its pipeline bound
void r3_culling_stats(Render3DStats* out_stats);

// Each pipeline : its GPU objects (create() does nothing once they exist), its own targets, then two stages of a frame. `geometry` writes
// r3.scene_depth (the shared ambient occlusion runs on it next), `lighting` writes r3.hdr_target.
int forward_plus_create(void);
void forward_plus_destroy(void);
int forward_plus_create_targets(void);
void forward_plus_destroy_targets(void);
void forward_plus_geometry(R3PassConstants* constants);
void forward_plus_lighting(R3PassConstants* constants);

int deferred_plus_create(void);
void deferred_plus_destroy(void);
int deferred_plus_create_targets(void);
void deferred_plus_destroy_targets(void);
void deferred_plus_geometry(R3PassConstants* constants);
void deferred_plus_lighting(R3PassConstants* constants);

#endif // _RENDER3D_INTERNAL_H_
