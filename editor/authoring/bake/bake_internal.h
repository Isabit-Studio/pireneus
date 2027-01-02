#ifndef _BAKE_INTERNAL_H_
#define _BAKE_INTERNAL_H_

// What the baker's two halves share : bake.c, everything on the CPU, and bake_gpu.c, which has the graphics
// card trace the rays instead (lightmapper.slang).

#include "bake/bake.h"

#include <SDL3/SDL.h>

#include "bake/bake_data_internal.h"

#define PI_F 3.14159265f
#define MAX_BVH_DEPTH 48      // what lightmapper.slang's stack holds
#define RAY_OFFSET 2e-3f      // meters : how far off a surface the rays from it start
#define MAX_TEXEL_TRIANGLES 16
#define PROBE_VALUES 17       // a probe's, validity aside : the first 16 of those, and the sun
#define PROBE_SUN 16
#define BURIED_RAYS 64        // to tell whether a probe is inside geometry
#define VIRTUAL_OFFSET 0.35f  // finest spacings : how far a buried probe may be moved out to be baked
#define OFFSET_VALIDITY 0.05f // of those : they may have come out on the wrong side of a wall
#define MAX_PAGES 256
#define MAX_LAYERS 16         // leaves that a ray goes through before it has to stop at one
#define SUN_SAMPLES 16        // rays toward the sun's disk, per probe

// --- Small vector helpers ------------------------------------------------------------------------

typedef struct
{
    float x, y, z;
} V3;

static inline V3 v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static inline V3 add(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline V3 sub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline V3 mul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline V3 hadamard(V3 a, V3 b) { return v3(a.x * b.x, a.y * b.y, a.z * b.z); }
static inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline float length(V3 a) { return SDL_sqrtf(dot(a, a)); }
static inline V3 normalize(V3 a) { float l = length(a); return l > 1e-12f ? mul(a, 1.0f / l) : v3(0.0f, 1.0f, 0.0f); }
static inline float component(V3 a, int axis) { return axis == 0 ? a.x : axis == 1 ? a.y : a.z; }

static inline V3 transform_point(const float m[16], const float p[3])
{
    return v3(m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3],
        m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
        m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]);
}

// PCG32 (O'Neill).
typedef struct
{
    uint64_t state;
} Random;

static inline uint32_t random_next(Random* r)
{
    uint64_t old = r->state;
    r->state = old * 6364136223846793005ull + 1442695040888963407ull;
    uint32_t shifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    uint32_t rotation = (uint32_t)(old >> 59u);
    return (shifted >> rotation) | (shifted << ((32u - rotation) & 31u));
}

static inline float random_float(Random* r)
{
    return (float)(random_next(r) >> 8) * (1.0f / 16777216.0f);
}

static inline Random random_seed(uint64_t seed)
{
    Random r = { seed * 0x9E3779B97F4A7C15ull + 1 };
    random_next(&r);
    return r;
}

// --- The scene -----------------------------------------------------------------------------------

typedef struct
{
    V3 v0, e1, e2;
    V3 normal;          // geometric, unit, from the winding (outside)
    V3 albedo[3];
    V3 emissive;
    int object;
    int occludes;
    float see_through;  // BakePart's
} Triangle;

typedef struct
{
    float min[3];
    float max[3];
    int first;          // leaf : first triangle ; inner : left child (right = left + 1)
    int count;          // 0 : inner node
} Node;

typedef struct
{
    float t;
    float u, v;
    int triangle;
    int place;          // -1 : one of the scene's own ; else its crowd's, seen from there
} Hit;

// Where one of a crowd is.
typedef struct
{
    float to_world[12];
    float to_local[12];
    float normals[9];   // its normals, to the world's
    int crowd;
    int index;          // in its crowd
} Place;

typedef struct Scene
{
    Triangle* triangles;
    int triangle_count;
    Node* nodes;
    int node_count;
    struct Scene* crowds;   // each one's triangles and their tree, in its own space
    int crowd_count;
    Place* places;          // all of them together, in the order of their tree's leaves
    int place_count;
    struct Scene* place_tree; // its "triangles" are boxes, whose bounds are the places' ; NULL : there's none
    BakeLight* lights;
    float* light_clearance; // per light, meters : what's this close to it doesn't shadow it (its own fixture)
    int light_count;
    const BakeLight* sun;   // the directional light whose static shadows are baked ; NULL : none
    BakeSettings settings;
} Scene;

// --- Jobs -----------------------------------------------------------------------------------------

typedef void (*WorkFunction)(void* context, int index, Random* random);

typedef struct
{
    WorkFunction function;
    void* context;
    int count;
    SDL_AtomicInt next;
    SDL_AtomicInt done;
    const SDL_AtomicInt* cancel;
} Work;

// Where a texel's light is gathered : the surface of a chart, seen from above, as its plane's 2D coordinates and
// the height over it. Each sample takes a point of its own there, anywhere in the texel (surface_point()).
typedef struct
{
    V3 origin;
    V3 axes[3];          // the plane's two, and its normal
    float min[2], max[2]; // in meters, what the chart spans
    float density;       // texels per meter
    int x, y;            // placement in its page
    int width, height;   // texels ; 1 : narrower than a texel that way, all of it read at the texel's center
} SurfaceChart;

typedef struct
{
    float corners[3][3]; // on the chart's plane, and above it
    uint32_t normals[3]; // the vertices' own, along the chart's axes (pack_normal())
} SurfaceTriangle;

typedef struct
{
    int page;
    int x, y;
    float position[3];   // the surface's closest point to the texel's center
    float normal[3];     // shading : interpolated from the vertices
    float size;          // meters
    int chart;           // in surface_charts
    int first;           // its triangles, in surface_entries : those it covers, or else the closest one
    int count;
} Texel;

// What a texel gathered, sample by sample : sums. Mirrored in lightmapper.slang.
typedef struct
{
    float indirect[3];   // radiance, over the valid samples
    float squares;       // of its luminance
    float direct[3];     // irradiance / PI, over lit_samples
    float valid;         // samples whose point wasn't inside other geometry
    float brightest[3];  // the single brightest sample of `indirect`
    float sun;           // how many of lit_samples see the sun
    float lit_samples;   // the valid samples that looked at the lights
    float unused[3];
} Gathered;

typedef struct
{
    int mesh;
    int part;
    int chart;
    V3 origin, u, v;     // the chart's plane
    float min[2], max[2]; // in meters, on that plane
    float density;       // texels per meter, this chart's
    int width, height;   // texels ; 1 : narrower than a texel that way, all of it read at the texel's center
    int page, x, y;      // placement
    int* triangles;      // first indices of its triangles in the mesh's index array
    int triangle_count;
    int triangle_capacity;
} Chart;

typedef struct
{
    int page;
    int x, y;            // the next free spot on the current shelf
    int height;          // the current shelf's
} Shelf;

// The probe volume while it's built (see "The probe volume").
typedef struct
{
    int origin[3];       // finest spacings
    int level;           // 0 : the finest
    uint32_t block;      // its children, BAKE_NO_BRICK : none
} ProbeBrick;

typedef struct
{
    int position[3];     // finest spacings
    int level;           // of the coarsest leaf brick touching it
    int base[3];         // the corner of that brick's interval around it
    int hanging;         // that brick has no probe there : interpolated, not baked
    float validity;
    float values[PROBE_VALUES];
} ProbeNode;

// A BakeVolume, ready for the tests : its levels count from the finest density in use.
typedef struct
{
    int automatic;       // sized by the scene : a finest spacing is added around it
    V3 center;
    V3 axes[3];
    float extents[3];    // half sizes
    int min_level;
    int max_level;
} ProbeVolume;

typedef struct
{
    float origin[3];
    float spacing;       // the finest probes'
    int levels;
    int cells[3];        // root bricks
    const ProbeVolume* volumes; // the job's, the ones that win first
    int volume_count;
    uint32_t* roots;     // the root cells' bricks, BAKE_NO_BRICK : outside the volumes
    ProbeBrick* bricks;
    int brick_count;
    int brick_capacity;
    uint32_t* blocks;    // BAKE_BRICK_CHILDREN bricks each, BAKE_NO_BRICK : not subdivided there
    int block_count;
    int block_capacity;
    ProbeNode* nodes;    // the distinct probe positions
    int node_count;
    int* map;            // position -> node, open addressing, -1 : empty
    uint32_t map_mask;
    int* to_bake;        // nodes
    int bake_count;
} ProbeTree;

struct BakeJob
{
    Scene scene;
    BakeMesh* meshes;   // copies
    int mesh_count;
    BakeCrowd* crowds;  // copies
    int crowd_count;
    struct CrowdLayouts* crowd_layouts; // bake_crowd.c's
    SDL_Thread* thread;
    SDL_AtomicInt cancel;
    SDL_AtomicInt finished;
    const char* volatile stage;
    Work* volatile work;  // the current parallel stage, for the progress
    float stage_base;
    float stage_span;
    BakeResult* result;

    BakeDevice device;    // the one in use : never BAKE_DEVICE_AUTO
    struct BakeGpu* gpu;  // what bake_gpu.c keeps, NULL : nothing

    SurfaceChart* surface_charts;
    int surface_chart_count;
    SurfaceTriangle* surface_triangles; // the charts', one after the other
    int surface_triangle_count;
    int surface_triangle_capacity;
    int* surface_entries; // texels' triangles, see Texel
    int surface_entry_count;
    int surface_entry_capacity;
    Texel* texels;        // chart by chart
    int texel_count;
    int texel_capacity;
    float* direct;        // per texel : rgb, the baked lights' own light, and how much of the sun it sees
    float* indirect;      // per texel : rgb, and the variance of its luminance : what's denoised
    float* denoised;      // the same, being written
    uint8_t* valid;       // per texel : 0, all of it is inside other geometry : its neighbors' light
    int* texel_map;       // a page's texel -> its index, -1 : none
    int map_first_page;   // the pages being filled
    int map_page_count;
    float light_base;     // the progress that filling them goes through
    float light_span;
    int filter_step;      // texels between the denoiser's taps, or the pass of the filling of invalid texels
    BakeVolume* volumes;  // copies ; none : the whole scene
    int volume_count;
    ProbeVolume* probe_volumes; // the same, ready for the tree
    ProbeTree tree;
    float* culling_objects_bounds; // 6 per mesh
};

// --- bake.c's

// What a mesh is lit by : its charts, in the order of the meshes, and their planes. free_charts() them.
Chart* gather_charts(const BakeMesh* meshes, int mesh_count, int* out_count);
void free_charts(Chart* charts, int count);
void chart_size(Chart* chart, float density, int page);
int compare_charts(const void* a, const void* b); // Chart* : the tallest first
int pack_charts(Chart** charts, int count, int page, Shelf* shelf); // 0 if they don't all fit

// A vertex's place in its page, in texels, and what filtering may read there, past its chart's own corner (x, y).
void chart_vertex(const Chart* chart, const BakeMesh* mesh, uint32_t vertex, float out_uv[2], uint16_t out_rect[4]);

// Adds the texels of some charts to the job's, with their triangles. 0 if cancelled.
int add_texels(BakeJob* job, const Chart* charts, int count);

// Lights the job's texels, all in `map_page_count` pages from `map_first_page`, and writes them there.
void bake_lightmaps(BakeJob* job);

// A direction as 2 x 16 bits (octahedral), precise to a few thousandths of a degree.
uint32_t pack_normal(V3 n);

// Where a texel's samples may fall, on its chart's plane : the texel's square, as far as the chart goes.
void texel_footprint(const SurfaceChart* chart, const Texel* texel, float out_lo[2], float out_hi[2]);

// Averages what a texel gathered into the job's direct and indirect light.
void resolve_texel(BakeJob* job, int index, const Gathered* gathered);

// A probe's position, and its values from the sums of what its rays found (see bake_probe()).
V3 probe_position(const ProbeTree* tree, const ProbeNode* node);
void resolve_probe(ProbeNode* node, float coefficients[4][4], float sun, float validity);

// How much of what's around a point of a crowd's mesh that same mesh leaves open, 0 to 1. In the crowd's space.
float crowd_openness(const BakeJob* job, int crowd, V3 position, V3 normal, Random* random);

void run_parallel(BakeJob* job, WorkFunction function, void* context, int count, const char* stage, float base, float span);

// --- bake_crowd.c

// Gives each of a crowd's places its rectangle, in pages after the meshes'. 0 if cancelled.
int place_crowds(BakeJob* job);
long long crowd_texel_count(const BakeJob* job);
void light_crowds(BakeJob* job); // in place of the job's texels ; the progress goes on to `light_base` + `light_span`
void finish_crowd_texels(BakeJob* job); // if the job's texels are theirs, gathered and not denoised yet : what each place has on average
void free_crowds(BakeJob* job);

// --- bake_gpu.c : on the bake's thread, except where said otherwise

// Finds the best device there is for what the settings ask, and gets ready to use it. On the renderer's thread.
void bake_gpu_open(BakeJob* job, BakeDevice wanted);

// Gathers every texel's light, or every probe's, and resolves it. 0 if the GPU couldn't : to be done another
// way. The job's progress goes from `base` to `base` + `span`.
int bake_gpu_texels(BakeJob* job, float base, float span);
int bake_gpu_probes(BakeJob* job, float base, float span);

// On the renderer's thread : does a slice of what the bake's thread waits for, if anything.
void bake_gpu_update(BakeJob* job);
void bake_gpu_release(BakeJob* job); // everything, once the bake's thread is done

#endif // _BAKE_INTERNAL_H_
