#ifndef _WORLD_POSITION_H_
#define _WORLD_POSITION_H_

// Where things are in the world : 64-bit positions, for worlds of any size.
//
// A float only has 24 bits of precision : 16 km away from the origin it moves by steps of 1 mm, and by 6 cm 1000 km
// away. So the simulation (scenes, physics, scripts) has its positions in doubles, the same on a server and on its
// clients, and everything else in floats : directions, speeds, sizes, and differences between two positions, which are
// small. world_sub() is the way from one to the other.
//
// What's drawn is relative to an origin that follows the camera (world_follow_origin()) : the GPU never sees a large
// number. Only the renderer and the views know of that origin ; the simulation doesn't, so nothing in it ever has to be
// shifted, whoever's camera moves.

#include "math/math3d.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    double x, y, z;
} WorldPos;

static inline WorldPos world_pos(double x, double y, double z)
{
    WorldPos p = { x, y, z };
    return p;
}

static inline WorldPos world_from_array(const double p[3]) { return world_pos(p[0], p[1], p[2]); }
static inline WorldPos world_from_vec3(Vec3 v) { return world_pos(v.x, v.y, v.z); }

static inline void world_to_array(WorldPos p, double out[3])
{
    out[0] = p.x;
    out[1] = p.y;
    out[2] = p.z;
}

static inline WorldPos world_add(WorldPos p, Vec3 v) { return world_pos(p.x + v.x, p.y + v.y, p.z + v.z); }

// From b to a : subtracted in 64 bits, so exact however far they both are.
static inline Vec3 world_sub(WorldPos a, WorldPos b)
{
    return vec3((float)(a.x - b.x), (float)(a.y - b.y), (float)(a.z - b.z));
}

static inline double world_distance(WorldPos a, WorldPos b)
{
    double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return sqrt(x * x + y * y + z * z);
}

static inline WorldPos world_lerp(WorldPos a, WorldPos b, double t)
{
    return world_pos(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
}

// --- The origin of what's drawn -----------------------------------------------------------------------

#define WORLD_ORIGIN_STEP 1024.0     // a power of two : moving it changes no bit of what's relative to it
#define WORLD_ORIGIN_DISTANCE 2048.0 // it stays while the camera is closer than that, where floats are 0.2 mm apart

// Moves the origin next to `eye` if it went too far from it. Returns whether it did. Starts from zero : a scene that
// stays around there is drawn exactly as without it.
static inline int world_follow_origin(WorldPos* origin, WorldPos eye)
{
    if (fabs(eye.x - origin->x) < WORLD_ORIGIN_DISTANCE && fabs(eye.y - origin->y) < WORLD_ORIGIN_DISTANCE &&
        fabs(eye.z - origin->z) < WORLD_ORIGIN_DISTANCE)
    {
        return 0;
    }

    origin->x = floor(eye.x / WORLD_ORIGIN_STEP + 0.5) * WORLD_ORIGIN_STEP;
    origin->y = floor(eye.y / WORLD_ORIGIN_STEP + 0.5) * WORLD_ORIGIN_STEP;
    origin->z = floor(eye.z / WORLD_ORIGIN_STEP + 0.5) * WORLD_ORIGIN_STEP;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif // _WORLD_POSITION_H_
