// Box3D (3D) and Box2D (2D) behind physics.h : one body per scene object that has one, with a collider resolved
// from its model, level mesh or sprite, filtered by the project's collision layers.

#include "physics/physics.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "box2d/box2d.h"
#include "box3d/box3d.h"

#include "assets/assets.h"
#include "physics/physics_terrain.h"
#include "scene/scene_tilemap.h"
#include "debug.h"

#define DEGREES (180.0f / SDL_PI_F)
#define PHYSICS_MAX_PLANETS 32

// What queries are filtered as : every shape accepts them, whatever layers it collides with.
#define QUERY_CATEGORY (1ull << 63)

typedef struct
{
    int exists;
    int enabled;
    int is_2d;
    PhysicsBodyDef def;
    b3BodyId body3;
    b2BodyId body2;
    double previous_position[3];
    double current_position[3];
    float previous_rotation[4]; // quaternions (x, y, z, w) ; 2D : only z and w
    float current_rotation[4];
    TerrainShapes* terrain;     // NULL : it isn't one
    int in_planet_gravity;      // the world's own doesn't apply to it, for now
} PhysicsBody;

typedef struct
{
    char model[SCENE_PATH_SIZE]; // what it was made from : a model, or a level mesh
    uint32_t mesh;
    CollisionKind kind;
    void* data;                  // NULL : it couldn't be made
} CollisionData;

typedef struct
{
    int objects[2];
    int is_trigger;
    int count;               // of their shapes touching : a terrain has one per chunk
} Touching;

// A terrain pulling what's around it.
typedef struct
{
    WorldPos center;
    float radius;            // as far as it goes
    float gravity;
} Planet;

struct PhysicsWorld
{
    Scene* scene;
    const ProjectSettings* settings;

    // Created with their first body.
    int has_3d;
    int has_2d;
    b3WorldId world3;
    b2WorldId world2;
    Vec3 gravity_3d;
    Vec3 gravity_2d;

    PhysicsBody* bodies;     // SCENE_MAX_OBJECTS : one per object of the scene

    // The collision geometry in use : one for all the objects sharing it. Meshes must outlive their shapes.
    CollisionData* collisions;
    int collision_count;
    int collision_capacity;

    // What's touching what. The libraries say when it ends, but no longer between what once one is gone.
    Touching* touching;
    int touching_count;
    int touching_capacity;

    Planet planets[PHYSICS_MAX_PLANETS];
    int planet_count;

    PhysicsContact* contacts; // not taken yet : from contact_first to contact_count
    int contact_first;
    int contact_count;
    int contact_capacity;
};

// Room for one more element. 0 : there's no memory left.
static int grow(void** elements, int count, int* capacity, size_t size)
{
    if (count < *capacity)
    {
        return 1;
    }

    int grown_capacity = SDL_max(64, *capacity * 2);
    void* grown = SDL_realloc(*elements, size * (size_t)grown_capacity);

    if (!grown)
    {
        return 0;
    }

    *elements = grown;
    *capacity = grown_capacity;
    return 1;
}

// --- Rotations ----------------------------------------------------------------------------------

static void quaternion_from_matrix(const float r[9], float q[4])
{
    float trace = r[0] + r[4] + r[8];

    if (trace > 0.0f)
    {
        float s = SDL_sqrtf(trace + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (r[7] - r[5]) / s;
        q[1] = (r[2] - r[6]) / s;
        q[2] = (r[3] - r[1]) / s;
    }
    else if (r[0] > r[4] && r[0] > r[8])
    {
        float s = SDL_sqrtf(1.0f + r[0] - r[4] - r[8]) * 2.0f;
        q[3] = (r[7] - r[5]) / s;
        q[0] = 0.25f * s;
        q[1] = (r[1] + r[3]) / s;
        q[2] = (r[2] + r[6]) / s;
    }
    else if (r[4] > r[8])
    {
        float s = SDL_sqrtf(1.0f + r[4] - r[0] - r[8]) * 2.0f;
        q[3] = (r[2] - r[6]) / s;
        q[0] = (r[1] + r[3]) / s;
        q[1] = 0.25f * s;
        q[2] = (r[5] + r[7]) / s;
    }
    else
    {
        float s = SDL_sqrtf(1.0f + r[8] - r[0] - r[4]) * 2.0f;
        q[3] = (r[3] - r[1]) / s;
        q[0] = (r[2] + r[6]) / s;
        q[1] = (r[5] + r[7]) / s;
        q[2] = 0.25f * s;
    }
}

static void matrix_from_quaternion(const float q[4], float r[9])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];

    r[0] = 1.0f - 2.0f * (y * y + z * z);
    r[1] = 2.0f * (x * y - z * w);
    r[2] = 2.0f * (x * z + y * w);
    r[3] = 2.0f * (x * y + z * w);
    r[4] = 1.0f - 2.0f * (x * x + z * z);
    r[5] = 2.0f * (y * z - x * w);
    r[6] = 2.0f * (x * z - y * w);
    r[7] = 2.0f * (y * z + x * w);
    r[8] = 1.0f - 2.0f * (x * x + y * y);
}

// --- Shapes -------------------------------------------------------------------------------------

typedef struct
{
    float half[3];   // half-extents of the object's bounds, scale applied
    float center[3]; // their center, relative to the object, scale applied
    int has_geometry; // a model's or a level mesh's : triangles to collide with
} ObjectExtent;

void physics_extent_of_bounds(const SceneObject* object, const float* bounds, float out_half[3], float out_center[3])
{
    for (int axis = 0; axis < 3; axis++)
    {
        float scale = SDL_fabsf(object->scale[axis]);
        out_center[axis] = 0.0f;

        if (bounds)
        {
            out_half[axis] = (bounds[axis + 3] - bounds[axis]) * 0.5f * scale;
            out_center[axis] = (bounds[axis + 3] + bounds[axis]) * 0.5f * object->scale[axis];
        }
        else if ((object->sprite[0] || object->is_2d) && axis < 2)
        {
            out_half[axis] = object->sprite_size[axis] * 0.5f * scale;
        }
        else
        {
            out_half[axis] = 0.5f * scale;
        }
    }
}

static ObjectExtent object_extent(const SceneObject* object)
{
    ObjectExtent extent;
    SDL_zero(extent);

    float bounds[6] = { 0 };
    int has_bounds = 0;

    if (object->mesh)
    {
        const LevelMesh* mesh = assets_level_mesh(object->mesh);

        if (mesh && mesh->vertex_count > 0)
        {
            SDL_memcpy(bounds, mesh->bounds, sizeof(bounds));
            has_bounds = extent.has_geometry = 1;
        }
    }
    else if (object->model[0])
    {
        const ModelAsset* model = assets_model(object->model);

        if (model)
        {
            SDL_memcpy(bounds, model->bounds, sizeof(bounds));
            has_bounds = extent.has_geometry = 1;
        }
    }
    else if (object->terrain[0])
    {
        const Terrain* terrain = assets_terrain(object->terrain);

        if (terrain)
        {
            terrain_bounds(terrain, bounds);
            has_bounds = 1;
        }
    }
    else if (object->tilemap[0])
    {
        const TiledMap* map = assets_tilemap(object->tilemap);

        if (map)
        {
            float size[2];
            scene_tilemap_size(object, map, size);

            for (int axis = 0; axis < 2; axis++)
            {
                bounds[axis] = -size[axis] * 0.5f;
                bounds[axis + 3] = size[axis] * 0.5f;
            }

            has_bounds = 1;
        }
    }

    physics_extent_of_bounds(object, has_bounds ? bounds : NULL, extent.half, extent.center);
    return extent;
}

// Whether a model is this built-in primitive, flat or smooth.
static int is_builtin(const char* model, const char* name)
{
    size_t prefix = SDL_strlen(SCENE_BUILTIN_PREFIX);
    size_t length = SDL_strlen(name);

    if (SDL_strncmp(model, SCENE_BUILTIN_PREFIX, prefix) != 0 || SDL_strncmp(model + prefix, name, length) != 0)
    {
        return 0;
    }

    const char* rest = model + prefix + length;
    return rest[0] == '\0' || SDL_strcmp(rest, SCENE_BUILTIN_SMOOTH) == 0;
}

// What SCENE_COLLIDER_AUTO means for an object, as this type of body.
static int resolve_collider(const SceneObject* object, int collider, int body_type, int is_trigger)
{
    // A terrain is only ever itself.
    if (object->terrain[0])
    {
        return SCENE_COLLIDER_MESH;
    }

    if (collider != SCENE_COLLIDER_AUTO)
    {
        return collider;
    }

    if (is_builtin(object->model, "sphere") || is_builtin(object->model, "ico-sphere"))
    {
        return SCENE_COLLIDER_SPHERE;
    }

    // A trigger is a volume : triangles only have a surface.
    if (is_trigger)
    {
        return SCENE_COLLIDER_BOX;
    }

    if (object->mesh)
    {
        // Level geometry : its exact faces when it doesn't move, its convex hull when it does.
        return body_type == SCENE_BODY_STATIC ? SCENE_COLLIDER_MESH : SCENE_COLLIDER_CONVEX;
    }

    if (is_builtin(object->model, "cube") || is_builtin(object->model, "plane") || !object->model[0])
    {
        return SCENE_COLLIDER_BOX;
    }

    // Anything else : its triangles when it doesn't move, its convex hull when it does.
    return body_type == SCENE_BODY_STATIC ? SCENE_COLLIDER_MESH : SCENE_COLLIDER_CONVEX;
}

int physics_collider(const SceneObject* object)
{
    return resolve_collider(object, object->collider, object->body_type, object->is_trigger);
}

void physics_object_extent(const SceneObject* object, float out_half[3], float out_center[3])
{
    ObjectExtent extent = object_extent(object);
    SDL_memcpy(out_half, extent.half, sizeof(extent.half));
    SDL_memcpy(out_center, extent.center, sizeof(extent.center));
}

// The object's collision geometry, already cooked for Box3D ; NULL if it can't be made.
static const void* collision_data(PhysicsWorld* world, const SceneObject* object, CollisionKind kind)
{
    const char* model = object->mesh ? "" : object->model;

    for (int i = 0; i < world->collision_count; i++)
    {
        const CollisionData* known = &world->collisions[i];

        if (known->kind == kind && known->mesh == object->mesh && SDL_strcmp(known->model, model) == 0)
        {
            return known->data;
        }
    }

    if (!grow((void**)&world->collisions, world->collision_count, &world->collision_capacity, sizeof(CollisionData)))
    {
        return NULL;
    }

    CollisionData* added = &world->collisions[world->collision_count++];
    SDL_snprintf(added->model, sizeof(added->model), "%s", model);
    added->mesh = object->mesh;
    added->kind = kind;
    added->data = assets_collision(model, object->mesh, kind);
    return added->data;
}

static const b3HullData* plant_hull(void* context, const char* model)
{
    SceneObject object;
    SDL_zero(object);
    SDL_snprintf(object.model, sizeof(object.model), "%s", model);
    return collision_data(context, &object, COLLISION_HULL);
}

// `collider` : already resolved.
static void add_shape_3d(PhysicsWorld* world, b3BodyId body, const SceneObject* object, int collider, const b3ShapeDef* def)
{
    ObjectExtent extent = object_extent(object);
    b3Vec3 center = { extent.center[0], extent.center[1], extent.center[2] };

    if ((collider == SCENE_COLLIDER_CONVEX || collider == SCENE_COLLIDER_MESH) && !extent.has_geometry)
    {
        collider = SCENE_COLLIDER_BOX;
    }

    switch (collider)
    {
    case SCENE_COLLIDER_SPHERE:
    {
        b3Sphere sphere = { center, SDL_max(extent.half[0], SDL_max(extent.half[1], extent.half[2])) };
        b3CreateSphereShape(body, def, &sphere);
        break;
    }

    case SCENE_COLLIDER_CAPSULE:
    {
        float radius = SDL_max(0.01f, SDL_max(extent.half[0], extent.half[2]));
        float segment = SDL_max(0.0f, extent.half[1] - radius);
        b3Capsule capsule = { { center.x, center.y - segment, center.z }, { center.x, center.y + segment, center.z }, radius };
        b3CreateCapsuleShape(body, def, &capsule);
        break;
    }

    case SCENE_COLLIDER_CONVEX:
    {
        const b3HullData* hull = collision_data(world, object, COLLISION_HULL);

        if (hull)
        {
            b3Vec3 scale = { object->scale[0], object->scale[1], object->scale[2] };
            b3CreateTransformedHullShape(body, def, hull, b3Transform_identity, scale);
        }
        else
        {
            b3BoxHull box = b3MakeOffsetBoxHull(SDL_max(extent.half[0], 0.01f), SDL_max(extent.half[1], 0.01f), SDL_max(extent.half[2], 0.01f), center);
            b3CreateHullShape(body, def, &box.base);
        }

        break;
    }

    case SCENE_COLLIDER_MESH:
    {
        const b3MeshData* mesh = collision_data(world, object, COLLISION_MESH);

        if (mesh)
        {
            b3Vec3 scale = { object->scale[0], object->scale[1], object->scale[2] };
            b3CreateMeshShape(body, def, mesh, scale);
        }

        break;
    }

    default:
    {
        // A box. Flat models (a plane) get a thickness, downward so their top stays where it's drawn.
        float hx = SDL_max(extent.half[0], 0.01f);
        float hy = extent.half[1];
        float hz = SDL_max(extent.half[2], 0.01f);

        if (hy < 0.05f)
        {
            center.y -= 0.05f - hy;
            hy = 0.05f;
        }

        b3BoxHull box = b3MakeOffsetBoxHull(hx, hy, hz, center);
        b3CreateHullShape(body, def, &box.base);
        break;
    }
    }
}

static void add_shape_2d(b2BodyId body, const SceneObject* object, int collider, const b2ShapeDef* def)
{
    ObjectExtent extent = object_extent(object);
    b2Vec2 center = { extent.center[0], extent.center[1] };

    switch (collider)
    {
    case SCENE_COLLIDER_SPHERE:
    {
        b2Circle circle = { center, SDL_max(extent.half[0], extent.half[1]) };
        b2CreateCircleShape(body, def, &circle);
        break;
    }

    case SCENE_COLLIDER_CAPSULE:
    {
        float radius = SDL_max(0.01f, extent.half[0]);
        float segment = SDL_max(0.0f, extent.half[1] - radius);

        // As wide as it's high : Box2D makes nothing of a capsule without a length.
        if (segment < 0.01f)
        {
            b2Circle circle = { center, radius };
            b2CreateCircleShape(body, def, &circle);
            break;
        }

        b2Capsule capsule = { { center.x, center.y - segment }, { center.x, center.y + segment }, radius };
        b2CreateCapsuleShape(body, def, &capsule);
        break;
    }

    default:
    {
        b2Polygon box = b2MakeOffsetBox(SDL_max(extent.half[0], 0.01f), SDL_max(extent.half[1], 0.01f), center, b2Rot_identity);
        b2CreatePolygonShape(body, def, &box);
        break;
    }
    }
}

// --- Bodies -------------------------------------------------------------------------------------

static PhysicsBody* find_body(const PhysicsWorld* world, int object)
{
    return world && object >= 0 && object < SCENE_MAX_OBJECTS && world->bodies[object].exists ? &world->bodies[object] : NULL;
}

static b3Vec3 to_b3(Vec3 v)
{
    b3Vec3 r = { v.x, v.y, v.z };
    return r;
}

static b3Pos to_b3_pos(const double v[3])
{
    b3Pos r = { v[0], v[1], v[2] };
    return r;
}

static b2Vec2 to_b2(Vec3 v)
{
    b2Vec2 r = { v.x, v.y };
    return r;
}

static b2Pos to_b2_pos(const double v[3])
{
    b2Pos r = { v[0], v[1] };
    return r;
}

static void quaternion_from_euler(const float degrees[3], int is_2d, float out[4])
{
    if (is_2d)
    {
        out[0] = out[1] = 0.0f;
        out[2] = SDL_sinf(degrees[2] / DEGREES * 0.5f);
        out[3] = SDL_cosf(degrees[2] / DEGREES * 0.5f);
        return;
    }

    float rotation[9];
    scene_rotation_from_euler(degrees, rotation);
    quaternion_from_matrix(rotation, out);
}

static b3Quat to_b3_quaternion(const float q[4])
{
    b3Quat r = { { q[0], q[1], q[2] }, q[3] };
    return r;
}

static b2Rot to_b2_rotation(const float q[4])
{
    return b2MakeRot(2.0f * SDL_atan2f(q[2], q[3]));
}

static void read_body(PhysicsBody* body)
{
    if (body->is_2d)
    {
        b2Pos p = b2Body_GetPosition(body->body2);
        b2Rot q = b2Body_GetRotation(body->body2);
        float half_angle = b2Rot_GetAngle(q) * 0.5f;

        body->current_position[0] = p.x;
        body->current_position[1] = p.y;
        body->current_rotation[0] = 0.0f;
        body->current_rotation[1] = 0.0f;
        body->current_rotation[2] = SDL_sinf(half_angle);
        body->current_rotation[3] = SDL_cosf(half_angle);
    }
    else
    {
        b3Pos p = b3Body_GetPosition(body->body3);
        b3Quat q = b3Body_GetRotation(body->body3);

        body->current_position[0] = p.x;
        body->current_position[1] = p.y;
        body->current_position[2] = p.z;
        body->current_rotation[0] = q.v.x;
        body->current_rotation[1] = q.v.y;
        body->current_rotation[2] = q.v.z;
        body->current_rotation[3] = q.s;
    }
}

void physics_default_body(const SceneObject* object, PhysicsBodyDef* out)
{
    // Its physics material's values, or its own without one.
    const PhysicsMaterial* material = assets_physics_material(object->physics_material);

    SDL_zerop(out);
    out->type = object->body_type;
    out->collider = object->collider;
    out->is_trigger = object->is_trigger;
    out->layer = object->layer;
    out->density = material ? material->density : object->density;
    out->friction = material ? material->friction : object->friction;
    out->restitution = material ? material->restitution : object->restitution;
    out->gravity_scale = 1.0f;
}

static void ensure_world(PhysicsWorld* world, int is_2d)
{
    if (is_2d && !world->has_2d)
    {
        b2WorldDef def = b2DefaultWorldDef();
        def.gravity = to_b2(world->gravity_2d);
        world->world2 = b2CreateWorld(&def);
        world->has_2d = 1;
    }
    else if (!is_2d && !world->has_3d)
    {
        b3WorldDef def = b3DefaultWorldDef();
        def.gravity = to_b3(world->gravity_3d);
        world->world3 = b3CreateWorld(&def);
        world->has_3d = 1;
    }
}

static void create_body_2d(PhysicsWorld* world, int index, PhysicsBody* body, const SceneObject* object)
{
    const PhysicsBodyDef* from = &body->def;

    b2BodyDef def = b2DefaultBodyDef();
    def.type = from->type == SCENE_BODY_DYNAMIC ? b2_dynamicBody : from->type == SCENE_BODY_KINEMATIC ? b2_kinematicBody : b2_staticBody;
    def.position = to_b2_pos(body->current_position);
    def.rotation = to_b2_rotation(body->current_rotation);
    def.linearDamping = from->linear_damping;
    def.angularDamping = from->angular_damping;
    def.gravityScale = from->gravity_scale;
    def.motionLocks.linearX = (from->locks & PHYSICS_LOCK_MOVE_X) != 0;
    def.motionLocks.linearY = (from->locks & PHYSICS_LOCK_MOVE_Y) != 0;
    def.motionLocks.angularZ = (from->locks & PHYSICS_LOCK_TURN_Z) != 0;
    def.enableSleep = !from->never_sleeps;
    def.isBullet = from->continuous != 0;
    def.userData = (void*)(intptr_t)index;

    body->body2 = b2CreateBody(world->world2, &def);

    b2ShapeDef shape = b2DefaultShapeDef();
    shape.density = from->density;
    shape.material.friction = from->friction;
    shape.material.restitution = from->restitution;
    shape.filter.categoryBits = 1ull << from->layer;
    shape.filter.maskBits = physics_layers(world, from->layer) | QUERY_CATEGORY;
    shape.isSensor = from->is_trigger != 0;
    shape.enableSensorEvents = true;
    shape.enableContactEvents = true;
    shape.enableHitEvents = true;

    add_shape_2d(body->body2, object, resolve_collider(object, from->collider, from->type, from->is_trigger), &shape);

    if (from->mass > 0.0f && from->type == SCENE_BODY_DYNAMIC)
    {
        b2MassData data = b2Body_GetMassData(body->body2);
        float ratio = data.mass > 0.0f ? from->mass / data.mass : 0.0f;
        data.mass = from->mass;
        data.rotationalInertia *= ratio;
        b2Body_SetMassData(body->body2, data);
    }
}

static void create_body_3d(PhysicsWorld* world, int index, PhysicsBody* body, const SceneObject* object)
{
    const PhysicsBodyDef* from = &body->def;

    b3BodyDef def = b3DefaultBodyDef();
    def.type = from->type == SCENE_BODY_DYNAMIC ? b3_dynamicBody : from->type == SCENE_BODY_KINEMATIC ? b3_kinematicBody : b3_staticBody;
    def.position = to_b3_pos(body->current_position);
    def.rotation = to_b3_quaternion(body->current_rotation);
    def.linearDamping = from->linear_damping;
    def.angularDamping = from->angular_damping;
    def.gravityScale = from->gravity_scale;
    def.motionLocks.linearX = (from->locks & PHYSICS_LOCK_MOVE_X) != 0;
    def.motionLocks.linearY = (from->locks & PHYSICS_LOCK_MOVE_Y) != 0;
    def.motionLocks.linearZ = (from->locks & PHYSICS_LOCK_MOVE_Z) != 0;
    def.motionLocks.angularX = (from->locks & PHYSICS_LOCK_TURN_X) != 0;
    def.motionLocks.angularY = (from->locks & PHYSICS_LOCK_TURN_Y) != 0;
    def.motionLocks.angularZ = (from->locks & PHYSICS_LOCK_TURN_Z) != 0;
    def.enableSleep = !from->never_sleeps;
    def.isBullet = from->continuous != 0;
    def.userData = (void*)(intptr_t)index;

    body->body3 = b3CreateBody(world->world3, &def);

    b3ShapeDef shape = b3DefaultShapeDef();
    shape.density = from->density;
    shape.baseMaterial.friction = from->friction;
    shape.baseMaterial.restitution = from->restitution;
    shape.filter.categoryBits = 1ull << from->layer;
    shape.filter.maskBits = physics_layers(world, from->layer) | QUERY_CATEGORY;
    shape.isSensor = from->is_trigger != 0;
    shape.enableSensorEvents = true;
    shape.enableContactEvents = true;
    shape.enableHitEvents = true;

    if (object->terrain[0])
    {
        const Terrain* terrain = assets_terrain(object->terrain);
        b3Vec3 scale = { object->scale[0], object->scale[1], object->scale[2] };
        body->terrain = terrain ? terrain_shapes_create(terrain, body->body3, &shape, scale, plant_hull, world) : NULL;
        return;
    }

    add_shape_3d(world, body->body3, object, resolve_collider(object, from->collider, from->type, from->is_trigger), &shape);

    if (from->mass > 0.0f && from->type == SCENE_BODY_DYNAMIC)
    {
        b3MassData data = b3Body_GetMassData(body->body3);
        float ratio = data.mass > 0.0f ? from->mass / data.mass : 0.0f;
        b3Vec3* columns[3] = { &data.inertia.cx, &data.inertia.cy, &data.inertia.cz };
        data.mass = from->mass;

        for (int i = 0; i < 3; i++)
        {
            columns[i]->x *= ratio;
            columns[i]->y *= ratio;
            columns[i]->z *= ratio;
        }

        b3Body_SetMassData(body->body3, data);
    }
}

int physics_set_body(PhysicsWorld* world, int index, const PhysicsBodyDef* def)
{
    if (!world || index < 0 || index >= world->scene->count || def->type == SCENE_BODY_NONE)
    {
        return 0;
    }

    const SceneObject* object = &world->scene->objects[index];
    PhysicsBody* body = &world->bodies[index];
    int is_2d = object->is_2d != 0;
    int replaces = body->exists && body->is_2d == is_2d;
    PhysicsBodyDef wanted = *def; // it may be the current one's
    Vec3 velocity = physics_velocity(world, index);
    Vec3 angular_velocity = physics_angular_velocity(world, index);
    PhysicsBody previous = *body;

    physics_remove_body(world, index);
    ensure_world(world, is_2d);

    *body = previous;
    body->exists = 1;
    body->enabled = 1;
    body->is_2d = is_2d;
    body->def = wanted;
    body->def.layer = SDL_clamp(wanted.layer, 0, PROJECT_MAX_LAYERS - 1);
    body->terrain = NULL;
    body->in_planet_gravity = 0;

    // Box3D's meshes only collide when they don't move.
    if (object->terrain[0])
    {
        body->def.type = SCENE_BODY_STATIC;
    }

    // In place of another, it goes on from where that one was : between two steps, the scene is somewhere behind.
    if (!replaces)
    {
        SDL_memcpy(body->current_position, object->position, sizeof(body->current_position));
        quaternion_from_euler(object->rotation, is_2d, body->current_rotation);
    }

    if (is_2d)
    {
        create_body_2d(world, index, body, object);
    }
    else
    {
        create_body_3d(world, index, body, object);
    }

    if (replaces)
    {
        physics_set_velocity(world, index, velocity);
        physics_set_angular_velocity(world, index, angular_velocity);
    }
    else
    {
        read_body(body);
        SDL_memcpy(body->previous_position, body->current_position, sizeof(body->previous_position));
        SDL_memcpy(body->previous_rotation, body->current_rotation, sizeof(body->previous_rotation));
    }

    return 1;
}

static void end_contacts(PhysicsWorld* world, int object);

void physics_remove_body(PhysicsWorld* world, int object)
{
    PhysicsBody* body = find_body(world, object);

    if (!body)
    {
        return;
    }

    end_contacts(world, object);

    if (body->is_2d)
    {
        b2DestroyBody(body->body2);
    }
    else
    {
        b3DestroyBody(body->body3);
        terrain_shapes_destroy(body->terrain);
        body->terrain = NULL;
    }

    body->exists = 0;
}

const PhysicsBodyDef* physics_body(const PhysicsWorld* world, int object)
{
    const PhysicsBody* body = find_body(world, object);
    return body ? &body->def : NULL;
}

void physics_enable_body(PhysicsWorld* world, int object, int enabled)
{
    PhysicsBody* body = find_body(world, object);

    if (!body || body->enabled == (enabled != 0))
    {
        return;
    }

    body->enabled = enabled != 0;

    if (!enabled)
    {
        end_contacts(world, object);
    }

    if (body->is_2d)
    {
        (enabled ? b2Body_Enable : b2Body_Disable)(body->body2);
    }
    else
    {
        (enabled ? b3Body_Enable : b3Body_Disable)(body->body3);
    }
}

void physics_teleport(PhysicsWorld* world, int object, const double position[3], const float rotation[3])
{
    PhysicsBody* body = find_body(world, object);

    if (!body)
    {
        return;
    }

    // No trip from where it was : both ends of the interpolation are there.
    if (position)
    {
        SDL_memcpy(body->current_position, position, sizeof(body->current_position));
        SDL_memcpy(body->previous_position, position, sizeof(body->previous_position));
    }

    if (rotation)
    {
        quaternion_from_euler(rotation, body->is_2d, body->current_rotation);
        SDL_memcpy(body->previous_rotation, body->current_rotation, sizeof(body->previous_rotation));
    }

    if (body->is_2d)
    {
        b2Body_SetTransform(body->body2, to_b2_pos(body->current_position), to_b2_rotation(body->current_rotation));
        b2Body_SetAwake(body->body2, true);
    }
    else
    {
        b3Body_SetTransform(body->body3, to_b3_pos(body->current_position), to_b3_quaternion(body->current_rotation));
        b3Body_SetAwake(body->body3, true);
    }
}

void physics_move_to(PhysicsWorld* world, int object, const double position[3], const float rotation[3], float time_step)
{
    PhysicsBody* body = find_body(world, object);

    if (!body || time_step <= 0.0f)
    {
        return;
    }

    float q[4];

    if (rotation)
    {
        quaternion_from_euler(rotation, body->is_2d, q);
    }
    else
    {
        SDL_memcpy(q, body->current_rotation, sizeof(q));
    }

    const double* p = position ? position : body->current_position;

    if (body->is_2d)
    {
        b2WorldTransform target = { to_b2_pos(p), to_b2_rotation(q) };
        b2Body_SetTargetTransform(body->body2, target, time_step, true);
    }
    else
    {
        b3WorldTransform target = { to_b3_pos(p), to_b3_quaternion(q) };
        b3Body_SetTargetTransform(body->body3, target, time_step, true);
    }
}

Vec3 physics_velocity(const PhysicsWorld* world, int object)
{
    const PhysicsBody* body = find_body(world, object);

    if (!body)
    {
        return vec3(0.0f, 0.0f, 0.0f);
    }

    if (body->is_2d)
    {
        b2Vec2 v = b2Body_GetLinearVelocity(body->body2);
        return vec3(v.x, v.y, 0.0f);
    }

    b3Vec3 v = b3Body_GetLinearVelocity(body->body3);
    return vec3(v.x, v.y, v.z);
}

Vec3 physics_velocity_at(const PhysicsWorld* world, int object, WorldPos point)
{
    const PhysicsBody* body = find_body(world, object);

    if (!body)
    {
        return vec3(0.0f, 0.0f, 0.0f);
    }

    if (body->is_2d)
    {
        b2Vec2 v = b2Body_GetWorldPointVelocity(body->body2, to_b2_pos(&point.x));
        return vec3(v.x, v.y, 0.0f);
    }

    b3Vec3 v = b3Body_GetWorldPointVelocity(body->body3, to_b3_pos(&point.x));
    return vec3(v.x, v.y, v.z);
}

Vec3 physics_angular_velocity(const PhysicsWorld* world, int object)
{
    const PhysicsBody* body = find_body(world, object);

    if (!body)
    {
        return vec3(0.0f, 0.0f, 0.0f);
    }

    if (body->is_2d)
    {
        return vec3(0.0f, 0.0f, b2Body_GetAngularVelocity(body->body2) * DEGREES);
    }

    b3Vec3 v = b3Body_GetAngularVelocity(body->body3);
    return vec3(v.x * DEGREES, v.y * DEGREES, v.z * DEGREES);
}

void physics_set_velocity(PhysicsWorld* world, int object, Vec3 velocity)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Body_SetLinearVelocity(body->body2, to_b2(velocity));
    }
    else if (body)
    {
        b3Body_SetLinearVelocity(body->body3, to_b3(velocity));
    }
}

void physics_set_angular_velocity(PhysicsWorld* world, int object, Vec3 velocity)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Body_SetAngularVelocity(body->body2, velocity.z / DEGREES);
    }
    else if (body)
    {
        b3Body_SetAngularVelocity(body->body3, to_b3(vec3_scale(velocity, 1.0f / DEGREES)));
    }
}

float physics_mass(const PhysicsWorld* world, int object)
{
    const PhysicsBody* body = find_body(world, object);

    if (!body || body->def.type != SCENE_BODY_DYNAMIC)
    {
        return 0.0f;
    }

    return body->is_2d ? b2Body_GetMass(body->body2) : b3Body_GetMass(body->body3);
}

void physics_add_impulse(PhysicsWorld* world, int object, Vec3 impulse, const WorldPos* point)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Pos at = point ? to_b2_pos(&point->x) : b2Body_GetWorldCenter(body->body2);
        b2Body_ApplyLinearImpulse(body->body2, to_b2(impulse), at, true);
    }
    else if (body)
    {
        b3Pos at = point ? to_b3_pos(&point->x) : b3Body_GetWorldCenterOfMass(body->body3);
        b3Body_ApplyLinearImpulse(body->body3, to_b3(impulse), at, true);
    }
}

void physics_add_force(PhysicsWorld* world, int object, Vec3 force, const WorldPos* point)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Pos at = point ? to_b2_pos(&point->x) : b2Body_GetWorldCenter(body->body2);
        b2Body_ApplyForce(body->body2, to_b2(force), at, true);
    }
    else if (body)
    {
        b3Pos at = point ? to_b3_pos(&point->x) : b3Body_GetWorldCenterOfMass(body->body3);
        b3Body_ApplyForce(body->body3, to_b3(force), at, true);
    }
}

void physics_add_torque(PhysicsWorld* world, int object, Vec3 torque)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Body_ApplyTorque(body->body2, torque.z, true);
    }
    else if (body)
    {
        b3Body_ApplyTorque(body->body3, to_b3(torque), true);
    }
}

void physics_add_angular_impulse(PhysicsWorld* world, int object, Vec3 impulse)
{
    const PhysicsBody* body = find_body(world, object);

    if (body && body->is_2d)
    {
        b2Body_ApplyAngularImpulse(body->body2, impulse.z, true);
    }
    else if (body)
    {
        b3Body_ApplyAngularImpulse(body->body3, to_b3(impulse), true);
    }
}

Vec3 physics_gravity(const PhysicsWorld* world, int is_2d)
{
    return world ? (is_2d ? world->gravity_2d : world->gravity_3d) : vec3(0.0f, 0.0f, 0.0f);
}

void physics_set_gravity(PhysicsWorld* world, int is_2d, Vec3 gravity)
{
    if (!world)
    {
        return;
    }

    if (is_2d)
    {
        world->gravity_2d = vec3(gravity.x, gravity.y, 0.0f);

        if (world->has_2d)
        {
            b2World_SetGravity(world->world2, to_b2(gravity));
        }
    }
    else
    {
        world->gravity_3d = gravity;

        if (world->has_3d)
        {
            b3World_SetGravity(world->world3, to_b3(gravity));
        }
    }
}

// --- The world ----------------------------------------------------------------------------------

static void find_planets(PhysicsWorld* world);

PhysicsWorld* physics_create(Scene* scene, const ProjectSettings* settings)
{
    PhysicsWorld* world = SDL_calloc(1, sizeof(PhysicsWorld));

    if (!world)
    {
        return NULL;
    }

    world->scene = scene;
    world->settings = settings;
    world->gravity_3d = vec3(settings->gravity_3d[0], settings->gravity_3d[1], settings->gravity_3d[2]);
    world->gravity_2d = vec3(settings->gravity_2d[0], settings->gravity_2d[1], 0.0f);
    world->bodies = SDL_calloc(SCENE_MAX_OBJECTS, sizeof(PhysicsBody));

    if (!world->bodies)
    {
        SDL_free(world);
        return NULL;
    }

    int count = 0;

    for (int i = 0; i < scene->count; i++)
    {
        const SceneObject* object = &scene->objects[i];

        if (object->body_type != SCENE_BODY_NONE && object->state == SCENE_OBJECT_ACTIVE)
        {
            PhysicsBodyDef def;
            physics_default_body(object, &def);
            count += physics_set_body(world, i, &def);
        }
    }

    find_planets(world);
    DEBUG_LOG("[physics] created : %d bodies\n", count);

    return world;
}

void physics_destroy(PhysicsWorld* world)
{
    if (!world)
    {
        return;
    }

    if (world->has_3d)
    {
        b3DestroyWorld(world->world3);
    }

    if (world->has_2d)
    {
        b2DestroyWorld(world->world2);
    }

    for (int i = 0; i < SCENE_MAX_OBJECTS; i++)
    {
        terrain_shapes_destroy(world->bodies[i].terrain);
    }

    for (int i = 0; i < world->collision_count; i++)
    {
        assets_release_collision(world->collisions[i].data, world->collisions[i].kind);
    }

    SDL_free(world->contacts);
    SDL_free(world->touching);
    SDL_free(world->collisions);
    SDL_free(world->bodies);
    SDL_free(world);
}

// --- Contacts -----------------------------------------------------------------------------------

static void add_contact(PhysicsWorld* world, const PhysicsContact* contact)
{
    if (grow((void**)&world->contacts, world->contact_count, &world->contact_capacity, sizeof(PhysicsContact)))
    {
        world->contacts[world->contact_count++] = *contact;
    }
}

static int find_touching(const PhysicsWorld* world, int a, int b, int is_trigger) // -1 : they aren't
{
    for (int i = 0; i < world->touching_count; i++)
    {
        const Touching* t = &world->touching[i];

        if (t->is_trigger == is_trigger && ((t->objects[0] == a && t->objects[1] == b) || (t->objects[0] == b && t->objects[1] == a)))
        {
            return i;
        }
    }

    return -1;
}

static void begin_touching(PhysicsWorld* world, const PhysicsContact* contact)
{
    int known = find_touching(world, contact->objects[0], contact->objects[1], contact->is_trigger);

    if (known >= 0)
    {
        world->touching[known].count++;
        return;
    }

    if (!grow((void**)&world->touching, world->touching_count, &world->touching_capacity, sizeof(Touching)))
    {
        return;
    }

    Touching* touching = &world->touching[world->touching_count++];
    touching->objects[0] = contact->objects[0];
    touching->objects[1] = contact->objects[1];
    touching->is_trigger = contact->is_trigger;
    touching->count = 1;
    add_contact(world, contact);
}

// Something came into a trigger. Not the ground it's standing in : neither would ever move.
static void enter_trigger(PhysicsWorld* world, int trigger, int visitor)
{
    if (world->bodies[trigger].def.type == SCENE_BODY_STATIC && world->bodies[visitor].def.type == SCENE_BODY_STATIC)
    {
        return;
    }

    PhysicsContact contact;
    SDL_zero(contact);
    contact.begin = 1;
    contact.is_trigger = 1;
    contact.objects[0] = trigger;
    contact.objects[1] = visitor;
    begin_touching(world, &contact);
}

static void end_touching(PhysicsWorld* world, int index)
{
    PhysicsContact contact;
    SDL_zero(contact);
    contact.objects[0] = world->touching[index].objects[0];
    contact.objects[1] = world->touching[index].objects[1];
    contact.is_trigger = world->touching[index].is_trigger;
    add_contact(world, &contact);

    world->touching[index] = world->touching[--world->touching_count];
}

// What a library says ended. Already known, if it ended because one of them was removed.
static void find_and_end_touching(PhysicsWorld* world, int a, int b, int is_trigger)
{
    int known = find_touching(world, a, b, is_trigger);

    if (known >= 0 && --world->touching[known].count <= 0)
    {
        end_touching(world, known);
    }
}

static void end_contacts(PhysicsWorld* world, int object)
{
    for (int i = world->touching_count - 1; i >= 0; i--)
    {
        if (world->touching[i].objects[0] == object || world->touching[i].objects[1] == object)
        {
            end_touching(world, i);
        }
    }
}

int physics_next_contact(PhysicsWorld* world, PhysicsContact* out_contact)
{
    if (!world || world->contact_first == world->contact_count)
    {
        if (world)
        {
            world->contact_first = world->contact_count = 0;
        }

        return 0;
    }

    *out_contact = world->contacts[world->contact_first++];
    return 1;
}

static int object_of_3d(b3ShapeId shape)
{
    return (int)(intptr_t)b3Body_GetUserData(b3Shape_GetBody(shape));
}

static int object_of_2d(b2ShapeId shape)
{
    return (int)(intptr_t)b2Body_GetUserData(b2Shape_GetBody(shape));
}

static void read_contacts_3d(PhysicsWorld* world)
{
    b3ContactEvents contacts = b3World_GetContactEvents(world->world3);
    b3SensorEvents sensors = b3World_GetSensorEvents(world->world3);

    for (int i = 0; i < contacts.endCount; i++)
    {
        const b3ContactEndTouchEvent* event = &contacts.endEvents[i];

        if (b3Shape_IsValid(event->shapeIdA) && b3Shape_IsValid(event->shapeIdB))
        {
            find_and_end_touching(world, object_of_3d(event->shapeIdA), object_of_3d(event->shapeIdB), 0);
        }
    }

    for (int i = 0; i < sensors.endCount; i++)
    {
        const b3SensorEndTouchEvent* event = &sensors.endEvents[i];

        if (b3Shape_IsValid(event->sensorShapeId) && b3Shape_IsValid(event->visitorShapeId))
        {
            find_and_end_touching(world, object_of_3d(event->sensorShapeId), object_of_3d(event->visitorShapeId), 1);
        }
    }

    for (int i = 0; i < contacts.beginCount; i++)
    {
        const b3ContactBeginTouchEvent* event = &contacts.beginEvents[i];

        if (!b3Shape_IsValid(event->shapeIdA) || !b3Shape_IsValid(event->shapeIdB))
        {
            continue;
        }

        PhysicsContact contact;
        SDL_zero(contact);
        contact.begin = 1;
        contact.objects[0] = object_of_3d(event->shapeIdA);
        contact.objects[1] = object_of_3d(event->shapeIdB);

        if (b3Contact_IsValid(event->contactId))
        {
            b3ContactData data = b3Contact_GetData(event->contactId);
            const b3Manifold* manifold = data.manifoldCount > 0 ? data.manifolds : NULL;

            if (manifold && manifold->pointCount > 0)
            {
                b3Pos center = b3Body_GetWorldCenterOfMass(b3Shape_GetBody(event->shapeIdA));
                contact.point = world_pos(center.x, center.y, center.z);
                contact.normal = vec3(manifold->normal.x, manifold->normal.y, manifold->normal.z);

                for (int p = 0; p < manifold->pointCount; p++)
                {
                    const b3ManifoldPoint* point = &manifold->points[p];
                    float weight = 1.0f / (float)manifold->pointCount;
                    contact.point = world_add(contact.point, vec3(point->anchorA.x * weight, point->anchorA.y * weight, point->anchorA.z * weight));
                    contact.speed = SDL_max(contact.speed, -point->normalVelocity);
                }
            }
        }

        begin_touching(world, &contact);
    }

    for (int i = 0; i < sensors.beginCount; i++)
    {
        const b3SensorBeginTouchEvent* event = &sensors.beginEvents[i];

        if (b3Shape_IsValid(event->sensorShapeId) && b3Shape_IsValid(event->visitorShapeId))
        {
            enter_trigger(world, object_of_3d(event->sensorShapeId), object_of_3d(event->visitorShapeId));
        }
    }
}

static void read_contacts_2d(PhysicsWorld* world)
{
    b2ContactEvents contacts = b2World_GetContactEvents(world->world2);
    b2SensorEvents sensors = b2World_GetSensorEvents(world->world2);

    for (int i = 0; i < contacts.endCount; i++)
    {
        const b2ContactEndTouchEvent* event = &contacts.endEvents[i];

        if (b2Shape_IsValid(event->shapeIdA) && b2Shape_IsValid(event->shapeIdB))
        {
            find_and_end_touching(world, object_of_2d(event->shapeIdA), object_of_2d(event->shapeIdB), 0);
        }
    }

    for (int i = 0; i < sensors.endCount; i++)
    {
        const b2SensorEndTouchEvent* event = &sensors.endEvents[i];

        if (b2Shape_IsValid(event->sensorShapeId) && b2Shape_IsValid(event->visitorShapeId))
        {
            find_and_end_touching(world, object_of_2d(event->sensorShapeId), object_of_2d(event->visitorShapeId), 1);
        }
    }

    for (int i = 0; i < contacts.beginCount; i++)
    {
        const b2ContactBeginTouchEvent* event = &contacts.beginEvents[i];

        if (!b2Shape_IsValid(event->shapeIdA) || !b2Shape_IsValid(event->shapeIdB))
        {
            continue;
        }

        PhysicsContact contact;
        SDL_zero(contact);
        contact.begin = 1;
        contact.objects[0] = object_of_2d(event->shapeIdA);
        contact.objects[1] = object_of_2d(event->shapeIdB);

        if (b2Contact_IsValid(event->contactId))
        {
            b2Manifold manifold = b2Contact_GetData(event->contactId).manifold;
            b2Pos center = b2Body_GetWorldCenter(b2Shape_GetBody(event->shapeIdA));
            contact.point = world_pos(center.x, center.y, 0.0);
            contact.normal = vec3(manifold.normal.x, manifold.normal.y, 0.0f);

            for (int p = 0; p < manifold.pointCount; p++)
            {
                const b2ManifoldPoint* point = &manifold.points[p];
                float weight = 1.0f / (float)manifold.pointCount;
                contact.point = world_add(contact.point, vec3(point->anchorA.x * weight, point->anchorA.y * weight, 0.0f));
                contact.speed = SDL_max(contact.speed, -point->normalVelocity);
            }
        }

        begin_touching(world, &contact);
    }

    for (int i = 0; i < sensors.beginCount; i++)
    {
        const b2SensorBeginTouchEvent* event = &sensors.beginEvents[i];

        if (b2Shape_IsValid(event->sensorShapeId) && b2Shape_IsValid(event->visitorShapeId))
        {
            enter_trigger(world, object_of_2d(event->sensorShapeId), object_of_2d(event->visitorShapeId));
        }
    }
}

// --- Terrains -----------------------------------------------------------------------------------

static void end_shape_contact(void* context, b3ShapeId a, b3ShapeId b)
{
    find_and_end_touching(context, object_of_3d(a), object_of_3d(b), 0);
}

static void find_planets(PhysicsWorld* world)
{
    world->planet_count = 0;

    for (int i = 0; i < world->scene->count && world->planet_count < PHYSICS_MAX_PLANETS; i++)
    {
        const SceneObject* object = &world->scene->objects[i];
        const Terrain* terrain = object->terrain[0] && object->state == SCENE_OBJECT_ACTIVE ? assets_terrain(object->terrain) : NULL;

        if (terrain && terrain->kind == TERRAIN_PLANET && terrain->gravity != 0.0f && terrain->gravity_radius > 0.0f)
        {
            float scale = SDL_max(SDL_fabsf(object->scale[0]), SDL_max(SDL_fabsf(object->scale[1]), SDL_fabsf(object->scale[2])));
            Planet* planet = &world->planets[world->planet_count++];
            planet->center = world_from_array(object->position);
            planet->radius = terrain->gravity_radius * scale;
            planet->gravity = terrain->gravity;
        }
    }
}

// The planet a point belongs to : the one it's the deepest in the gravity of. NULL : none.
static const Planet* find_planet(const PhysicsWorld* world, WorldPos point)
{
    const Planet* best = NULL;
    float best_ratio = 1.0f;

    for (int i = 0; i < world->planet_count; i++)
    {
        float ratio = (float)world_distance(point, world->planets[i].center) / world->planets[i].radius;

        if (ratio < best_ratio)
        {
            best_ratio = ratio;
            best = &world->planets[i];
        }
    }

    return best;
}

Vec3 physics_gravity_at(const PhysicsWorld* world, int is_2d, WorldPos point)
{
    const Planet* planet = world && !is_2d ? find_planet(world, point) : NULL;

    if (!planet)
    {
        return physics_gravity(world, is_2d);
    }

    Vec3 down = world_sub(planet->center, point);
    return vec3_dot(down, down) > 1e-8f ? vec3_scale(vec3_normalize(down), planet->gravity) : vec3(0.0f, 0.0f, 0.0f);
}

// Box3D has one gravity for the whole world : around a planet, it's replaced by a force.
static void pull_to_planets(PhysicsWorld* world)
{
    for (int i = 0; i < world->scene->count; i++)
    {
        PhysicsBody* body = &world->bodies[i];

        if (!body->exists || !body->enabled || body->is_2d || body->def.type != SCENE_BODY_DYNAMIC || (world->planet_count == 0 && !body->in_planet_gravity))
        {
            continue;
        }

        b3Pos center = b3Body_GetWorldCenterOfMass(body->body3);
        WorldPos point = world_pos(center.x, center.y, center.z);
        int inside = find_planet(world, point) != NULL;

        if (inside != body->in_planet_gravity)
        {
            body->in_planet_gravity = inside;
            b3Body_SetGravityScale(body->body3, inside ? 0.0f : body->def.gravity_scale);
        }

        // Asleep, it's lying on it.
        if (inside && b3Body_IsAwake(body->body3))
        {
            Vec3 force = vec3_scale(physics_gravity_at(world, 0, point), b3Body_GetMass(body->body3) * body->def.gravity_scale);
            b3Body_ApplyForceToCenter(body->body3, to_b3(force), false);
        }
    }
}

// --- Simulating ---------------------------------------------------------------------------------

void physics_step(PhysicsWorld* world, float time_step)
{
    int count = world->scene->count;

    for (int i = 0; i < count; i++)
    {
        PhysicsBody* body = &world->bodies[i];

        if (body->exists && body->def.type != SCENE_BODY_STATIC)
        {
            SDL_memcpy(body->previous_position, body->current_position, sizeof(body->previous_position));
            SDL_memcpy(body->previous_rotation, body->current_rotation, sizeof(body->previous_rotation));
        }
    }

    if (world->has_3d)
    {
        for (int i = 0; i < count; i++)
        {
            PhysicsBody* body = &world->bodies[i];
            const Terrain* terrain = body->exists && body->terrain ? assets_terrain(world->scene->objects[i].terrain) : NULL;

            if (terrain)
            {
                terrain_shapes_update(body->terrain, terrain, end_shape_contact, world);
            }
        }

        find_planets(world);
        pull_to_planets(world);
        b3World_Step(world->world3, time_step, world->settings->physics_substeps);
        read_contacts_3d(world);
    }

    if (world->has_2d)
    {
        b2World_Step(world->world2, time_step, world->settings->physics_substeps);
        read_contacts_2d(world);
    }

    for (int i = 0; i < count; i++)
    {
        if (world->bodies[i].exists && world->bodies[i].def.type != SCENE_BODY_STATIC)
        {
            read_body(&world->bodies[i]);
        }
    }
}

void physics_update_scene(PhysicsWorld* world, float alpha)
{
    for (int i = 0; i < world->scene->count; i++)
    {
        const PhysicsBody* body = &world->bodies[i];
        SceneObject* object = &world->scene->objects[i];

        if (!body->exists || !body->enabled || body->def.type == SCENE_BODY_STATIC)
        {
            continue; // an inactive object stays where it was last drawn
        }

        int axes = body->is_2d ? 2 : 3;

        for (int axis = 0; axis < axes; axis++)
        {
            object->position[axis] = body->previous_position[axis] + (body->current_position[axis] - body->previous_position[axis]) * alpha;
        }

        // Normalized linear interpolation, along the shorter arc.
        float dot = 0.0f;

        for (int c = 0; c < 4; c++)
        {
            dot += body->previous_rotation[c] * body->current_rotation[c];
        }

        float sign = dot < 0.0f ? -1.0f : 1.0f;
        float q[4];
        float length = 0.0f;

        for (int c = 0; c < 4; c++)
        {
            q[c] = body->previous_rotation[c] + (body->current_rotation[c] * sign - body->previous_rotation[c]) * alpha;
            length += q[c] * q[c];
        }

        length = SDL_sqrtf(length);

        if (length > 1e-6f)
        {
            for (int c = 0; c < 4; c++)
            {
                q[c] /= length;
            }
        }

        float rotation[9];
        matrix_from_quaternion(q, rotation);
        scene_euler_from_rotation(rotation, object->rotation);
    }
}

// --- Queries ------------------------------------------------------------------------------------

uint32_t physics_layers(const PhysicsWorld* world, int layer)
{
    return world ? world->settings->layer_masks[SDL_clamp(layer, 0, PROJECT_MAX_LAYERS - 1)] : 0;
}

typedef struct
{
    int ignore;
    int found;
    float fraction;
    PhysicsHit* hit;
} CastContext;

static float cast_callback_3d(b3ShapeId shape, b3Pos point, b3Vec3 normal, float fraction, uint64_t material, int triangle, int child, void* data)
{
    (void)material;
    (void)triangle;
    (void)child;

    CastContext* context = data;
    int object = object_of_3d(shape);

    if (object == context->ignore || b3Shape_IsSensor(shape))
    {
        return -1.0f;
    }

    if (!context->found || fraction < context->fraction)
    {
        context->found = 1;
        context->fraction = fraction;
        context->hit->object = object;
        context->hit->point = world_pos(point.x, point.y, point.z);
        context->hit->normal = vec3(normal.x, normal.y, normal.z);
    }

    return fraction;
}

static float cast_callback_2d(b2ShapeId shape, b2Pos point, b2Vec2 normal, float fraction, void* data)
{
    CastContext* context = data;
    int object = object_of_2d(shape);

    if (object == context->ignore || b2Shape_IsSensor(shape))
    {
        return -1.0f;
    }

    if (!context->found || fraction < context->fraction)
    {
        context->found = 1;
        context->fraction = fraction;
        context->hit->object = object;
        context->hit->point = world_pos(point.x, point.y, 0.0);
        context->hit->normal = vec3(normal.x, normal.y, 0.0f);
    }

    return fraction;
}

static uint64_t query_mask(const PhysicsQuery* query)
{
    return query->layers ? query->layers : ~0ull;
}

int physics_cast(const PhysicsWorld* world, const PhysicsQuery* query, WorldPos from, WorldPos to, float radius, PhysicsHit* out_hit)
{
    SDL_zerop(out_hit);
    out_hit->object = -1;

    CastContext context = { query->ignore, 0, 0.0f, out_hit };
    Vec3 translation = world_sub(to, from);

    if (world && query->is_2d && world->has_2d)
    {
        b2QueryFilter filter = b2DefaultQueryFilter();
        filter.categoryBits = QUERY_CATEGORY;
        filter.maskBits = query_mask(query);

        if (radius > 0.0f)
        {
            b2Vec2 center = { 0.0f, 0.0f };
            b2ShapeProxy proxy = b2MakeProxy(&center, 1, radius);
            b2World_CastShape(world->world2, to_b2_pos(&from.x), &proxy, to_b2(translation), filter, cast_callback_2d, &context);
        }
        else
        {
            b2World_CastRay(world->world2, to_b2_pos(&from.x), to_b2(translation), filter, cast_callback_2d, &context);
        }

        translation.z = 0.0f;
    }
    else if (world && !query->is_2d && world->has_3d)
    {
        b3QueryFilter filter = b3DefaultQueryFilter();
        filter.categoryBits = QUERY_CATEGORY;
        filter.maskBits = query_mask(query);

        if (radius > 0.0f)
        {
            b3Vec3 center = { 0.0f, 0.0f, 0.0f };
            b3ShapeProxy proxy = { &center, 1, radius };
            b3World_CastShape(world->world3, to_b3_pos(&from.x), &proxy, to_b3(translation), filter, cast_callback_3d, &context);
        }
        else
        {
            b3World_CastRay(world->world3, to_b3_pos(&from.x), to_b3(translation), filter, cast_callback_3d, &context);
        }
    }

    out_hit->distance = context.found ? vec3_length(translation) * context.fraction : 0.0f;
    return context.found;
}

typedef struct
{
    int ignore;
    int* objects;
    int count;
    int max;
} OverlapContext;

static bool add_overlap(OverlapContext* context, int object)
{
    if (object != context->ignore && context->count < context->max)
    {
        context->objects[context->count++] = object;
    }

    return context->count < context->max;
}

static bool overlap_callback_3d(b3ShapeId shape, void* data)
{
    return add_overlap(data, object_of_3d(shape));
}

static bool overlap_callback_2d(b2ShapeId shape, void* data)
{
    return add_overlap(data, object_of_2d(shape));
}

int physics_overlap(const PhysicsWorld* world, const PhysicsQuery* query, WorldPos center, Vec3 half, float radius, int* out_objects, int max)
{
    OverlapContext context = { query->ignore, out_objects, 0, max };
    int is_point = half.x <= 0.0f && half.y <= 0.0f && (query->is_2d || half.z <= 0.0f);

    if (max <= 0)
    {
        return 0;
    }

    if (world && query->is_2d && world->has_2d)
    {
        b2QueryFilter filter = b2DefaultQueryFilter();
        filter.categoryBits = QUERY_CATEGORY;
        filter.maskBits = query_mask(query);

        b2Vec2 corners[4] = { { -half.x, -half.y }, { half.x, -half.y }, { half.x, half.y }, { -half.x, half.y } };
        b2Vec2 middle = { 0.0f, 0.0f };
        b2ShapeProxy proxy = b2MakeProxy(is_point ? &middle : corners, is_point ? 1 : 4, radius);
        b2World_OverlapShape(world->world2, to_b2_pos(&center.x), &proxy, filter, overlap_callback_2d, &context);
    }
    else if (world && !query->is_2d && world->has_3d)
    {
        b3QueryFilter filter = b3DefaultQueryFilter();
        filter.categoryBits = QUERY_CATEGORY;
        filter.maskBits = query_mask(query);

        b3Vec3 corners[8];

        for (int i = 0; i < 8; i++)
        {
            corners[i].x = is_point ? 0.0f : (i & 1) ? half.x : -half.x;
            corners[i].y = is_point ? 0.0f : (i & 2) ? half.y : -half.y;
            corners[i].z = is_point ? 0.0f : (i & 4) ? half.z : -half.z;
        }

        b3ShapeProxy proxy = { corners, is_point ? 1 : 8, radius };
        b3World_OverlapShape(world->world3, to_b3_pos(&center.x), &proxy, filter, overlap_callback_3d, &context);
    }

    return context.count;
}
