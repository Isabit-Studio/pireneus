#ifndef _PHYSICS_H_
#define _PHYSICS_H_

#include <stdint.h>

#include "math/math3d.h"
#include "math/world_position.h"
#include "physics/physics_body.h"
#include "project/project_settings.h"
#include "scene/scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// Rigid body simulation of a scene : Box3D for 3D objects, Box2D for 2D ones (in the XY plane).
//
// Each object has at most one body : its own (SceneObject's "Physics" fields), made with the world, or one that a
// script gives it. Bodies are known by their object's index in the scene. Rotations are in degrees, like the scene's,
// and speeds in m/s and degrees per second. In 2D, only X and Y count, and turning around Z.
//
// Positions are in 64 bits, for bodies as for queries : the same simulation at any distance from the world's origin.

typedef struct PhysicsWorld PhysicsWorld;

// The shape an object collides as : its own choice, or what SCENE_COLLIDER_AUTO means for it.
int physics_collider(const SceneObject* object); // SceneColliderShape

// Half the size of an object's bounds and their center relative to it, scale applied, rotation not.
void physics_object_extent(const SceneObject* object, float out_half[3], float out_center[3]);
// The same, for who knows the bounds of its geometry (min xyz, max xyz) ; NULL : it has none.
void physics_extent_of_bounds(const SceneObject* object, const float* bounds, float out_half[3], float out_center[3]);

// Builds bodies from the scene's active objects. The world keeps pointers to `scene` and `settings`.
PhysicsWorld* physics_create(Scene* scene, const ProjectSettings* settings);
void physics_destroy(PhysicsWorld* world);

void physics_step(PhysicsWorld* world, float time_step);

// Writes objects' transforms back into the scene, between the last two steps (alpha in [0, 1]) : rendering
// stays smooth whatever the difference between the frame rate and the simulation's fixed rate.
void physics_update_scene(PhysicsWorld* world, float alpha);

// --- Bodies --------------------------------------------------------------------------------------------

// What an object's own fields ask for ; type SCENE_BODY_NONE : no body.
void physics_default_body(const SceneObject* object, PhysicsBodyDef* out_def);

// Gives an object a body, in place of the one it has, if any : this one keeps its speed. 0 on failure.
int physics_set_body(PhysicsWorld* world, int object, const PhysicsBodyDef* def);
void physics_remove_body(PhysicsWorld* world, int object);
const PhysicsBodyDef* physics_body(const PhysicsWorld* world, int object); // NULL : it has none

// Out of the simulation, and back into it.
void physics_enable_body(PhysicsWorld* world, int object, int enabled);

// At once, wherever that is. NULL : as it is.
void physics_teleport(PhysicsWorld* world, int object, const double position[3], const float rotation[3]);
// By giving it the speed to be there after the next step : it pushes what's in its way. For kinematic bodies.
void physics_move_to(PhysicsWorld* world, int object, const double position[3], const float rotation[3], float time_step);

Vec3 physics_velocity(const PhysicsWorld* world, int object);
Vec3 physics_velocity_at(const PhysicsWorld* world, int object, WorldPos point); // its turning included
Vec3 physics_angular_velocity(const PhysicsWorld* world, int object);
void physics_set_velocity(PhysicsWorld* world, int object, Vec3 velocity);
void physics_set_angular_velocity(PhysicsWorld* world, int object, Vec3 velocity);
float physics_mass(const PhysicsWorld* world, int object); // 0 : it isn't dynamic

// An impulse (kg.m/s) changes the speed at once ; a force (N) over the next step. `point` : NULL for its center.
void physics_add_impulse(PhysicsWorld* world, int object, Vec3 impulse, const WorldPos* point);
void physics_add_force(PhysicsWorld* world, int object, Vec3 force, const WorldPos* point);
void physics_add_torque(PhysicsWorld* world, int object, Vec3 torque);
void physics_add_angular_impulse(PhysicsWorld* world, int object, Vec3 impulse);

Vec3 physics_gravity(const PhysicsWorld* world, int is_2d);
void physics_set_gravity(PhysicsWorld* world, int is_2d, Vec3 gravity);
Vec3 physics_gravity_at(const PhysicsWorld* world, int is_2d, WorldPos point); // that of the planet it's around, if it is (terrain/terrain.h)

// --- Queries -------------------------------------------------------------------------------------------

typedef struct
{
    int is_2d;           // among 2D objects, rather than 3D ones
    uint32_t layers;     // the ones it can meet, a bit each ; 0 : all
    int ignore;          // an object it can't ; -1 : none
} PhysicsQuery;

typedef struct
{
    int object;
    WorldPos point;
    Vec3 normal;         // out of what was hit
    float distance;      // travelled until there
} PhysicsHit;

// The first thing on the way of a sphere (3D) or a circle (2D), or of a ray without a radius. Triggers aren't.
int physics_cast(const PhysicsWorld* world, const PhysicsQuery* query, WorldPos from, WorldPos to, float radius, PhysicsHit* out_hit);

// The objects touching a box, with its corners rounded by `radius` (a sphere, if its size is 0). Triggers included.
// Returns how many were found, up to `max`.
int physics_overlap(const PhysicsWorld* world, const PhysicsQuery* query, WorldPos center, Vec3 half, float radius, int* out_objects, int max);

// The layers that an object's collides with, a bit each.
uint32_t physics_layers(const PhysicsWorld* world, int layer);

// --- Contacts ------------------------------------------------------------------------------------------

typedef struct
{
    int objects[2];
    int begin;           // 1 : they start touching ; 0 : they stopped
    int is_trigger;      // one of them is a trigger : objects[0]
    WorldPos point;      // where, when they start ; not for triggers
    Vec3 normal;         // from objects[0] to objects[1]
    float speed;         // how fast they were getting closer
} PhysicsContact;

// What touched, or stopped touching, since the last call : one at a time, until it returns 0. Removing a body ends
// its contacts.
int physics_next_contact(PhysicsWorld* world, PhysicsContact* out_contact);

#ifdef __cplusplus
}
#endif

#endif // _PHYSICS_H_
