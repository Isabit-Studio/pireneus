#ifndef _PHYSICS_BODY_H_
#define _PHYSICS_BODY_H_

// What a rigid body is made of. Objects' own (SceneObject's "Physics" fields) become one ; scripts can fill theirs.

// What a body can't do, whatever pushes it. In 2D, only X, Y, and turning around Z mean something.
#define PHYSICS_LOCK_MOVE_X 1u
#define PHYSICS_LOCK_MOVE_Y 2u
#define PHYSICS_LOCK_MOVE_Z 4u
#define PHYSICS_LOCK_TURN_X 8u
#define PHYSICS_LOCK_TURN_Y 16u
#define PHYSICS_LOCK_TURN_Z 32u
#define PHYSICS_LOCK_ROTATION (PHYSICS_LOCK_TURN_X | PHYSICS_LOCK_TURN_Y | PHYSICS_LOCK_TURN_Z)

typedef struct
{
    int type;              // SceneBodyType
    int collider;          // SceneColliderShape : made from the object's model, sprite..., with its scale
    int is_trigger;        // it stops nothing : it only tells what goes through it
    int layer;
    float density;         // the mass of a cubic (3D) or a square (2D) meter
    float mass;            // kg ; 0 : from its density
    float friction;
    float restitution;
    float linear_damping;  // 0 : nothing slows it down
    float angular_damping;
    float gravity_scale;   // 1 : the world's ; 0 : it floats
    unsigned locks;        // PHYSICS_LOCK_...
    int continuous;        // fast and small : it never goes through what moves, either
    int never_sleeps;
} PhysicsBodyDef;

#endif // _PHYSICS_BODY_H_
