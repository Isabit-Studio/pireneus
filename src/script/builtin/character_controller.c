// A character driven by the player : walking, running, jumping, with a third person camera (3D) or a side view (2D).
//
// It's built into the engine, but it's a script like any other, that only knows of the scripting API : an example of
// it, and a place to start from. Copied into a project's Scripts folder (the editor's Scripts > New Script does that),
// it takes the place of this one : change what you like.
//
// The character is a real dynamic body (a capsule whose rotation is locked), not a kinematic shape moved by hand : it
// falls, is pushed by what hits it, pushes what it walks into according to their masses, and rides moving platforms.
// Walking only applies impulses on top of that.

#include "pireneus_script.h"

#include <string.h>

#define JUMP_COOLDOWN 0.2f // seconds during which a jumping character doesn't count as grounded
#define MAX_PITCH 69.0f    // degrees

typedef enum
{
    FRONT_PLUS_Z,
    FRONT_MINUS_Z
} Front;

typedef struct
{
    // Properties
    float speed;
    float sprint;
    float jump_speed;
    float acceleration;
    float air_control;
    float max_slope;
    float mass;

    int camera;
    float camera_distance;
    float camera_height;
    float camera_view_2d;
    float look_sensitivity;

    float turn_speed;
    int front;
    char idle[64];
    char walk[64];
    char run[64];
    char air[64];

    // State
    int is_2d;
    int controlled;       // by the player
    float yaw;            // of the camera, degrees
    float pitch;
    Vec3 move;            // where the player wants to go, length <= 1
    int sprinting;
    int jumping;          // held
    int asked_to_jump;    // by another script
    int grounded;
    float jump_cooldown;
    float radius;         // of the capsule
    float half_segment;
    Vec3 center;          // of the capsule, relative to the object
} Character;

static const ScriptProperty properties[] = {
    SCRIPT_SETTING(Character, speed, "character.speed", 0.0f, 50.0f, "m/s. Without a value here, the project's (Project Settings > Physics)"),
    SCRIPT_SETTING(Character, sprint, "character.sprint", 1.0f, 10.0f, "How many times faster it goes while sprinting"),
    SCRIPT_SETTING(Character, jump_speed, "character.jump_speed", 0.0f, 50.0f, "m/s, upward"),
    SCRIPT_SETTING(Character, acceleration, "character.acceleration", 0.0f, 500.0f, "m/s2 : how fast it reaches its speed, and stops"),
    SCRIPT_SETTING(Character, air_control, "character.air_control", 0.0f, 1.0f, "How much of its acceleration it keeps in the air"),
    SCRIPT_SETTING(Character, max_slope, "character.max_slope", 0.0f, 89.0f, "Degrees : steeper than this, it slides"),
    SCRIPT_SETTING(Character, mass, "character.mass", 1.0f, 1000.0f, "kg : how much it pushes, and is pushed. 3D only"),

    SCRIPT_BOOL(Character, camera, 1, "The camera follows it, turned by the mouse"),
    SCRIPT_FLOAT(Character, camera_distance, 5.0f, 0.1f, 50.0f, "3D : meters"),
    SCRIPT_FLOAT(Character, camera_height, 0.6f, -10.0f, 10.0f, "3D : meters above the object, where the camera looks"),
    SCRIPT_FLOAT(Character, camera_view_2d, 6.0f, 0.5f, 100.0f, "2D : meters, from the middle of the view to its top"),
    SCRIPT_FLOAT(Character, look_sensitivity, 0.17f, 0.01f, 2.0f, "Degrees per pixel"),

    SCRIPT_FLOAT(Character, turn_speed, 0.0f, 0.0f, 3600.0f, "Degrees per second, to face where it goes ; 0 : it doesn't turn"),
    SCRIPT_ENUM(Character, front, FRONT_PLUS_Z, "+Z|-Z", "Where the model looks"),
    SCRIPT_CLIP(Character, idle, "Played when it stands still"),
    SCRIPT_CLIP(Character, walk, "Played when it walks"),
    SCRIPT_CLIP(Character, run, "Played when it sprints"),
    SCRIPT_CLIP(Character, air, "Played when it's in the air"),
    SCRIPT_END
};

static float clamp(float value, float minimum, float maximum)
{
    return value < minimum ? minimum : value > maximum ? maximum : value;
}

static float radians(float degrees)
{
    return degrees * 3.14159265f / 180.0f;
}

static Vec3 clamp_length(Vec3 v, float maximum)
{
    float length = vec3_length(v);
    return length > maximum ? vec3_scale(v, maximum / length) : v;
}

// What's left of a vector along a plane.
static Vec3 along_plane(Vec3 v, Vec3 normal)
{
    return vec3_sub(v, vec3_scale(normal, vec3_dot(v, normal)));
}

static void set_camera(ObjectId self, const Character* character)
{
    if (!character->camera)
    {
        return;
    }

    WorldPos position = engine->object.position(self);
    SceneCamera camera = { 0 };

    if (character->is_2d)
    {
        camera.orthographic = 1;
        camera.half_height = character->camera_view_2d;
        camera.eye = world_pos(position.x, position.y, 50.0);
        camera.target = world_pos(position.x, position.y, 0.0);
    }
    else
    {
        camera.target = world_add(position, vec3(0.0f, character->camera_height, 0.0f));
        camera.eye = engine->camera.orbit(camera.target, character->yaw, character->pitch, character->camera_distance);
    }

    engine->camera.set(&camera);
}

static void start(ObjectId self, void* data)
{
    Character* character = (Character*)data;
    Vec3 half;
    engine->object.extent(self, &half, &character->center);

    // A capsule as wide and as high as the object.
    character->is_2d = engine->object.get(self)->is_2d;
    character->radius = character->is_2d || half.x > half.z ? half.x : half.z;
    character->radius = character->radius > 0.05f ? character->radius : 0.05f;
    character->half_segment = half.y > character->radius ? half.y - character->radius : 0.0f;
    character->controlled = 1;
    character->pitch = 14.3f;

    PhysicsBodyDef body;
    engine->physics.default_body(self, &body); // for the object's collision layer
    body.type = SCENE_BODY_DYNAMIC;
    body.collider = SCENE_COLLIDER_CAPSULE;
    body.is_trigger = 0;
    body.density = 1.0f;
    body.mass = character->is_2d ? 0.0f : character->mass;
    body.friction = 0.0f; // its impulses do all the work
    body.restitution = 0.0f;
    body.locks = PHYSICS_LOCK_ROTATION;
    body.never_sleeps = 1;
    engine->physics.set_body(self, &body);

    if (character->camera && !character->is_2d)
    {
        engine->input.capture_mouse(1);
    }

    // The player's : a partitioned world is loaded around it.
    if (character->camera)
    {
        engine->world.set_source(self, 0.0f);
    }

    set_camera(self, character);
}

static void stop(ObjectId self, void* data)
{
    Character* character = (Character*)data;
    engine->physics.remove_body(self); // start() made it

    if (character->camera)
    {
        engine->input.capture_mouse(0);
    }
}

// --- Every frame : what the player asks for -----------------------------------------------------------

// The keys are known by their place on the keyboard : WASD, whatever its layout calls them.
static void read_player(Character* character)
{
    float forward = (float)(engine->input.key_down(SCANCODE_W) - engine->input.key_down(SCANCODE_S));
    float right = (float)(engine->input.key_down(SCANCODE_D) - engine->input.key_down(SCANCODE_A));
    float motion_x = 0.0f;
    float motion_y = 0.0f;

    character->sprinting = engine->input.key_down(SCANCODE_LSHIFT);
    character->jumping = engine->input.key_down(SCANCODE_SPACE);

    if (character->is_2d)
    {
        character->move = vec3(right, 0.0f, 0.0f);
        return;
    }

    engine->input.mouse_motion(&motion_x, &motion_y);
    character->yaw -= motion_x * character->look_sensitivity;
    character->pitch = clamp(character->pitch + motion_y * character->look_sensitivity, -MAX_PITCH, MAX_PITCH);

    // Relative to where the camera looks.
    float s = sinf(radians(character->yaw));
    float c = cosf(radians(character->yaw));
    character->move = clamp_length(vec3(right * c - forward * s, 0.0f, -right * s - forward * c), 1.0f);
}

// Faces where it goes : turning around +Y, or mirrored in 2D.
static void turn(ObjectId self, const Character* character, float delta_time)
{
    if (character->turn_speed <= 0.0f || vec3_length(character->move) < 0.1f)
    {
        return;
    }

    if (character->is_2d)
    {
        float scale = engine->object.scale(self).x;

        if ((scale < 0.0f) != (character->move.x < 0.0f))
        {
            engine->object.edit(self)->scale[0] = -scale;
        }

        return;
    }

    Vec3 rotation = engine->object.rotation(self);
    float side = character->front == FRONT_PLUS_Z ? 1.0f : -1.0f;
    float wanted = atan2f(character->move.x * side, character->move.z * side) * 180.0f / 3.14159265f;
    float difference = remainderf(wanted - rotation.y, 360.0f); // the shorter way around
    float step = character->turn_speed * delta_time;
    engine->object.set_rotation(self, vec3(0.0f, rotation.y + clamp(difference, -step, step), 0.0f));
}

static void animate(ObjectId self, const Character* character)
{
    int moving = vec3_length(character->move) > 0.1f;
    const char* clip = !character->grounded && character->air[0] ? character->air :
        !moving ? character->idle : character->sprinting && character->run[0] ? character->run : character->walk;

    if (clip[0])
    {
        engine->animation.play(self, clip, 1, 0.2f);
    }
}

static void update(ObjectId self, void* data, float delta_time)
{
    Character* character = (Character*)data;

    if (character->controlled)
    {
        read_player(character);
    }
    else
    {
        character->move = vec3(0.0f, 0.0f, 0.0f);
        character->sprinting = character->jumping = 0;
    }

    turn(self, character, delta_time);
    animate(self, character);
}

// --- Every physics step : walking and jumping ---------------------------------------------------------

static void fixed_update(ObjectId self, void* data, float delta_time)
{
    Character* character = (Character*)data;
    Vec3 gravity = engine->physics.gravity(character->is_2d);
    Vec3 up = vec3_length(gravity) > 1e-4f ? vec3_scale(vec3_normalize(gravity), -1.0f) : vec3(0.0f, 1.0f, 0.0f);
    Vec3 velocity = engine->physics.velocity(self);
    float mass = engine->physics.mass(self);

    // Is there walkable ground right under the capsule's lower sphere ?
    WorldPos foot = world_add(engine->object.position(self), vec3_sub(character->center, vec3_scale(up, character->half_segment)));
    float reach = character->radius * 0.1f + (character->is_2d ? 0.08f : 0.12f);
    ScriptQuery query = { character->is_2d, engine->physics.layers(self), self };
    ScriptHit ground;
    int found = engine->physics.cast(&query, foot, world_add(foot, vec3_scale(up, -reach)), character->radius * 0.9f, &ground);

    character->jump_cooldown -= delta_time;
    character->grounded = found && vec3_dot(ground.normal, up) >= cosf(radians(character->max_slope)) && character->jump_cooldown <= 0.0f;

    float speed = character->speed * (character->sprinting ? character->sprint : 1.0f);
    Vec3 desired = vec3_scale(character->move, speed);
    Vec3 change; // of its velocity

    if (character->grounded)
    {
        // The desired velocity along the ground's slope, relative to the ground (moving platforms).
        Vec3 tangent = vec3_scale(vec3_normalize(along_plane(desired, ground.normal)), vec3_length(desired));
        Vec3 relative = vec3_sub(velocity, engine->physics.velocity_at(ground.object, ground.point));
        change = clamp_length(along_plane(vec3_sub(tangent, relative), ground.normal), character->acceleration * delta_time);

        // Gravity's pull along the slope, cancelled : standing still on a slope doesn't slide.
        change = vec3_sub(change, vec3_scale(along_plane(gravity, ground.normal), delta_time));

        // Newton's third law : what the character pushes off from gets pushed back.
        if (engine->physics.mass(ground.object) > 0.0f)
        {
            engine->physics.add_impulse(ground.object, vec3_scale(change, -mass), &ground.point);
        }

        float boost = character->jump_speed - vec3_dot(velocity, up);

        if ((character->jumping || character->asked_to_jump) && boost > 0.0f)
        {
            change = vec3_add(change, vec3_scale(up, boost));
            character->jump_cooldown = JUMP_COOLDOWN;
            character->grounded = 0;
        }
    }
    else
    {
        // In the air : gravity does its work, and the player only steers a little.
        change = clamp_length(vec3_sub(desired, along_plane(velocity, up)), character->acceleration * character->air_control * delta_time);
    }

    character->asked_to_jump = 0;
    engine->physics.add_impulse(self, vec3_scale(change, mass), NULL);
}

// Once everything moved : the camera goes where the character is drawn.
static void late_update(ObjectId self, void* data, float delta_time)
{
    (void)delta_time;
    set_camera(self, (Character*)data);
}

// What other scripts can ask of it :
//     engine->script.send(player, "jump", NULL);
//     engine->script.send(player, "control", &on);       int : 0, and it no longer listens to the player
//     engine->script.send(player, "grounded", &answer);  int
static void message(ObjectId self, void* data, const char* name, void* argument)
{
    Character* character = (Character*)data;
    (void)self;

    if (strcmp(name, "jump") == 0)
    {
        character->asked_to_jump = 1;
    }
    else if (strcmp(name, "control") == 0 && argument)
    {
        character->controlled = *(int*)argument;
    }
    else if (strcmp(name, "grounded") == 0 && argument)
    {
        *(int*)argument = character->grounded;
    }
}

PIRENEUS_SCRIPT(CharacterController) = {
    .name = "Character Controller",
    .help = "Walks, runs and jumps as the player asks, and has the camera follow",
    .data_size = sizeof(Character),
    .properties = properties,
    .flags = SCRIPT_MAKES_BODY,
    .always_loaded = "camera",
    .start = start,
    .update = update,
    .fixed_update = fixed_update,
    .late_update = late_update,
    .message = message,
    .stop = stop
};
