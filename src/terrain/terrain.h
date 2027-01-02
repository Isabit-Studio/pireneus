#ifndef _TERRAIN_H_
#define _TERRAIN_H_

#include <stddef.h>
#include <stdint.h>

#include "math/math3d.h"

#ifdef __cplusplus
extern "C" {
#endif

// A terrain : a volume, not a height map, so that the same thing makes plains, planets and floating islands, with
// their caves and overhangs. It's a grid of samples a voxel apart, each one's distance to the ground (negative
// inside), cut in all three directions into chunks that are stored, meshed (terrain/terrain_mesh.h), drawn, lit and
// collided with on their own : changing one place costs the same whatever the size of the rest.
//
// This is the volume alone : no GPU, no file, no scene. A SceneObject refers to one by its asset path
// (assets_terrain()), and places it.
//
// Three spaces are used here :
// - voxels : sample (x, y, z) is at (x, y, z), from 0 to terrain_size() ;
// - local : meters, around the terrain's origin : the ground's level in the middle of a plain, the center of the
//   others. What meshes, brushes and rays are in ;
// - the world : the object's matrix, which only its owner knows.

#define TERRAIN_CHUNK_CELLS 32     // voxels along a chunk's side
#define TERRAIN_CHUNK_SAMPLES (TERRAIN_CHUNK_CELLS * TERRAIN_CHUNK_CELLS * TERRAIN_CHUNK_CELLS)
#define TERRAIN_MAX_CHUNKS 8192    // empty ones included : they cost nearly nothing
#define TERRAIN_MAX_AXIS 64        // chunks along an axis
#define TERRAIN_LAYERS 4
#define TERRAIN_PATH_SIZE 192      // ASSET_PATH_SIZE
#define TERRAIN_MAX_PLANT_TYPES 16
#define TERRAIN_MAX_PLANTS (1 << 20) // all types together

// Distances are stored as integers : this many per voxel, up to TERRAIN_BAND voxels away. The same numbers, hence the
// same meshes, on every machine : baked lighting relies on it.
#define TERRAIN_DISTANCE_ONE 2048
#define TERRAIN_BAND 15
#define TERRAIN_DISTANCE_MAX (TERRAIN_BAND * TERRAIN_DISTANCE_ONE)

typedef enum
{
    TERRAIN_FLAT,           // a plain : "up" is +Y, and the ground goes on to its sides
    TERRAIN_PLANET,         // "up" is away from its center
    TERRAIN_ISLAND,         // floating : "up" is +Y, and it's closed underneath
    TERRAIN_KIND_COUNT
} TerrainKind;

// What the ground is made of, painted with the brush. The second layer also covers the slopes (Terrain::auto_cliffs).
typedef enum
{
    TERRAIN_LAYER_GROUND,
    TERRAIN_LAYER_CLIFF,
    TERRAIN_LAYER_LOW,      // shores
    TERRAIN_LAYER_HIGH      // summits
} TerrainLayerUse;

typedef struct
{
    char material[TERRAIN_PATH_SIZE]; // a material asset or a texture ; "" : the color alone
    float color[3];         // linear ; multiplies the material's
    float roughness;        // without a material
    float size;             // meters that its textures cover, before repeating
    float variation;        // 0 to 1 : large stains, that hide the repetition
} TerrainLayer;

// What it was generated from (editor/authoring/terrain/terrain_generate.h), kept so that it can be again.
typedef struct
{
    uint32_t seed;
    float size;             // meters : a plain's side ; a planet's or an island's radius
    float height;           // meters : of its relief ; an island's thickness is `depth`
    float depth;            // meters : how far down the ground goes
    float feature_size;     // meters : of the largest hills
    int octaves;
    float roughness;        // 0 to 1 : how strong the small details are
    float ridges;           // 0 to 1 : from rounded hills to sharp mountains
    float caves;            // 0 to 1
    float low;              // meters above the ground's level : below, TERRAIN_LAYER_LOW
    float high;             // above, TERRAIN_LAYER_HIGH
} TerrainGeneration;

// What stops things from going through a plant.
typedef enum
{
    TERRAIN_PLANT_NO_COLLISION,
    TERRAIN_PLANT_TRUNK,    // an upright capsule : trees, whose leaves don't stop anything
    TERRAIN_PLANT_HULL,     // its model's convex hull : rocks
    TERRAIN_PLANT_COLLISION_COUNT
} TerrainPlantCollision;

// A kind of vegetation : what it looks like, and where it grows. Rocks are one too.
typedef struct
{
    char name[32];
    char model[TERRAIN_PATH_SIZE];    // "" : there's no such type, its place is free
    char material[TERRAIN_PATH_SIZE]; // in place of all of the model's ; "" : its own
    char impostor[TERRAIN_PATH_SIZE]; // what stands for it from afar (impostor/impostor.h) ; "" : nothing
    float impostor_distance; // meters ; 0 : as soon as its images are as sharp as the view
    float draw_distance;     // meters : farther, it isn't there at all ; 0 : as far as the camera sees
    int casts_shadows;
    int no_lightmaps;        // once baked, lit by the probes alone

    // How it's sown. Changing these leaves those that are already there as they are, but for `sink`.
    float density;           // for 100 m2, at most
    float scale[2];          // from, to
    float tilt;              // degrees from its upright, at most
    float align;             // 0 : it grows straight up ; 1 : along the ground's normal
    float slope[2];          // degrees from the horizontal : where it grows
    uint32_t layers;         // a bit per layer where it grows
    float sink;              // meters into the ground, at a scale of 1 : roots on a slope

    int collision;           // TerrainPlantCollision
    float trunk_radius;      // meters, at a scale of 1
    float trunk_height;
} TerrainPlantType;

typedef struct
{
    float position[3];      // local : on the ground
    float scale;
    int16_t up[3];          // its own +Y : 32767 for 1
    uint16_t turn;          // around it : 65536 for a whole turn
    uint16_t type;
    uint16_t reserved;
} TerrainPlant;

typedef struct
{
    int16_t* distances;     // TERRAIN_CHUNK_SAMPLES, x first, then y, z ; NULL : `distance` everywhere
    uint8_t* weights;       // the same, TERRAIN_LAYERS each, whose sum is 255 ; NULL : `weight` everywhere
    int16_t distance;
    uint8_t weight[TERRAIN_LAYERS];
    uint32_t revision;      // changes with what its mesh is made of, its neighbors' samples included

    TerrainPlant* plants;   // those whose position is in the chunk (terrain/terrain_plants.h)
    int plant_count;
    int plant_capacity;
    uint32_t plants_revision; // changes with them, and with nothing else : the ground's mesh isn't made again for a tree
} TerrainChunk;

typedef struct
{
    int kind;               // TerrainKind
    float voxel_size;       // meters
    int chunks[3];          // along X, Y, Z
    float origin[3];        // where the local space's origin is, in voxels

    TerrainLayer layers[TERRAIN_LAYERS];
    int auto_cliffs;        // steep slopes show TERRAIN_LAYER_CLIFF, whatever was painted : they follow the sculpting
    float cliff_angle;      // degrees from the horizontal where they start
    float cliff_blend;      // degrees over which they appear

    float lod_distance;     // how far the full detail goes, in chunks ; each level after goes twice as far

    // A planet pulls what's around it, in place of the world's gravity (physics/physics.h).
    float gravity;          // m/s2, at its surface ; 0 : it doesn't
    float gravity_radius;   // meters from its center, as far as it goes

    TerrainGeneration generation;

    TerrainPlantType plant_types[TERRAIN_MAX_PLANT_TYPES];

    TerrainChunk* data;     // chunks[0] * chunks[1] * chunks[2], x first
    uint32_t revision;      // changes with anything above, but for the plants
    uint32_t plants_revision; // changes with any chunk's
    uint32_t id;            // no other terrain ever had it : what's made from one is found by it, not by its address
} Terrain;

// All of it empty (air). NULL if it's too large, or there's no memory left.
Terrain* terrain_create(int kind, float voxel_size, const int chunks[3]);
void terrain_destroy(Terrain* terrain);
void terrain_default_layers(Terrain* terrain);

int terrain_chunk_count(const Terrain* terrain);
int terrain_chunk_index(const Terrain* terrain, int x, int y, int z); // -1 : outside
void terrain_chunk_position(const Terrain* terrain, int chunk, int out_position[3]);
void terrain_size(const Terrain* terrain, int out_voxels[3]);

Vec3 terrain_to_voxels(const Terrain* terrain, Vec3 local);
Vec3 terrain_to_local(const Terrain* terrain, Vec3 voxels);

// The whole volume's box, local : min xyz, max xyz.
void terrain_bounds(const Terrain* terrain, float out_bounds[6]);
void terrain_chunk_bounds(const Terrain* terrain, int chunk, float out_bounds[6]);

// Away from the ground : +Y, or from a planet's center.
Vec3 terrain_up(const Terrain* terrain, Vec3 local);

// A sample ; outside, the nearest one.
int terrain_sample(const Terrain* terrain, int x, int y, int z);

// Copies a box of samples, `step` voxels apart, from `first` : x first, then y, z. Outside, the nearest ones.
void terrain_read(const Terrain* terrain, const int first[3], const int count[3], int step, int16_t* out_distances);

// How far from the ground a point is, in meters : negative inside. Right near the ground, capped at TERRAIN_BAND
// voxels from it.
float terrain_distance(const Terrain* terrain, Vec3 local);
Vec3 terrain_normal(const Terrain* terrain, Vec3 local);
void terrain_weights(const Terrain* terrain, Vec3 voxels, float out_weights[TERRAIN_LAYERS]); // as painted

// How much of each layer a place shows, the cliffs' included : what's in the meshes' vertex colors.
void terrain_surface_weights(const Terrain* terrain, Vec3 voxels, Vec3 normal, float out_weights[TERRAIN_LAYERS]);

// Where a ray enters the ground. `direction` : normalized. 0 : it doesn't, within `max_distance` meters.
int terrain_raycast(const Terrain* terrain, Vec3 origin, Vec3 direction, float max_distance, float* out_distance, Vec3* out_normal);

// --- Changing it ----------------------------------------------------------------------------------------

typedef enum
{
    TERRAIN_BRUSH_RAISE,    // pushes the ground out, or in with a negative strength (meters)
    TERRAIN_BRUSH_ADD,      // a ball of ground
    TERRAIN_BRUSH_DIG,      // a ball of air : caves, tunnels
    TERRAIN_BRUSH_SMOOTH,   // strength : 0 to 1
    TERRAIN_BRUSH_FLATTEN,  // toward the height of `target` ; strength : 0 to 1
    TERRAIN_BRUSH_NOISE,    // strength : meters
    TERRAIN_BRUSH_PAINT,    // `layer` ; strength : 0 to 1
    TERRAIN_BRUSH_COUNT
} TerrainBrushMode;

typedef struct
{
    int mode;               // TerrainBrushMode
    Vec3 center;            // local
    float radius;           // meters
    float falloff;          // 0 : the same up to its edge ; 1 : fading all the way from its center
    float strength;
    Vec3 target;            // TERRAIN_BRUSH_FLATTEN : a point of the plane (a planet : of the sphere)
    Vec3 normal;            // TERRAIN_BRUSH_FLATTEN : that plane's ; 0 : horizontal
    int layer;              // TERRAIN_BRUSH_PAINT
    uint32_t seed;          // TERRAIN_BRUSH_NOISE
} TerrainBrush;

// What chunks were before they were changed : what undoes it.
typedef struct
{
    int chunk;
    int only_plants;        // the rest of it wasn't changed, and isn't in `before`
    TerrainChunk before;
} TerrainPatchChunk;

typedef struct
{
    TerrainPatchChunk* chunks;
    int count;
    int capacity;
} TerrainPatch;

// Applies a brush once ; the plants around follow the ground. `patch` : gets the chunks it's the first to change since
// it was last empty ; NULL : it can't be undone. Returns whether anything changed.
int terrain_apply_brush(Terrain* terrain, const TerrainBrush* brush, TerrainPatch* patch);

// Puts a patch's chunks back, and what was there in the patch : called again, it redoes it.
void terrain_swap_patch(Terrain* terrain, TerrainPatch* patch);
void terrain_free_patch(TerrainPatch* patch);
size_t terrain_patch_size(const TerrainPatch* patch); // bytes
// For what changes a chunk itself : before it does. `patch` may be NULL.
void terrain_remember_chunk(const Terrain* terrain, TerrainPatch* patch, int chunk, int only_plants);

// For what writes the samples itself (the generators) : a chunk's own, allocated. `compact` frees those that turn out
// to be the same everywhere. `touch` has the meshes depending on a chunk made again.
int terrain_open_chunk(Terrain* terrain, int chunk, int with_weights); // 0 : there's no memory left
void terrain_compact_chunk(Terrain* terrain, int chunk);
void terrain_touch_chunk(Terrain* terrain, int chunk);
// The first and last samples, which must be : air all around what floats, ground under a plain, and air over it.
void terrain_close_borders(Terrain* terrain, int chunk);

// Its settings changed (layers, cliffs) : all the meshes are made again.
void terrain_touch(Terrain* terrain);

// --- Stored ---------------------------------------------------------------------------------------------
// One block of bytes, the same on every machine : what terrain files and games' packs compress.

void* terrain_serialize(const Terrain* terrain, size_t* out_size); // SDL_free() it ; NULL : no memory left
Terrain* terrain_deserialize(const void* data, size_t size);       // NULL : it's no terrain, or another version's

#ifdef __cplusplus
}
#endif

#endif // _TERRAIN_H_
