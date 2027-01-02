// A platform that goes back and forth. The object needs a kinematic body : it pushes what's in its way, and carries what
// stands on it.

#include "pireneus_script.h"

typedef struct
{
    Vec3 travel;
    float period;

    WorldPos start;
    float time;
} MovingPlatform;

static const ScriptProperty properties[] = {
    SCRIPT_VEC3(MovingPlatform, travel, 0.0f, 3.0f, 0.0f, "How far it goes, from where it is"),
    SCRIPT_FLOAT(MovingPlatform, period, 6.0f, 0.5f, 60.0f, "Seconds to go there, and back"),
    SCRIPT_END
};

static void start(ObjectId self, void* data)
{
    MovingPlatform* platform = (MovingPlatform*)data;
    platform->start = engine->object.position(self);
}

static void fixed_update(ObjectId self, void* data, float delta_time)
{
    MovingPlatform* platform = (MovingPlatform*)data;
    platform->time += delta_time;

    // From 0 to 1 and back, slower at both ends.
    float there = 0.5f - 0.5f * cosf(platform->time / platform->period * 6.2831853f);
    WorldPos position = world_add(platform->start, vec3_scale(platform->travel, there));
    engine->physics.move_to(self, position, engine->object.rotation(self));
}

PIRENEUS_SCRIPT(MovingPlatform) = {
    .name = "Moving Platform",
    .help = "Goes back and forth, carrying what's on it",
    .data_size = sizeof(MovingPlatform),
    .properties = properties,
    .start = start,
    .fixed_update = fixed_update
};
