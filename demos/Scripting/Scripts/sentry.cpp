// A sentry, in C++ : it turns to the player when nothing stands between them, and shows it by its color.

#include "pireneus_script.h"

#include <cmath>

namespace
{

struct Sentry
{
    ObjectId target;
    float range;
    float turn_speed;
    float alert[4];

    float calm[4];
    int sees;

    void start(ObjectId self)
    {
        const SceneObject* object = engine->object.get(self);

        for (int i = 0; i < 4; i++)
        {
            calm[i] = object->base_color[i];
        }
    }

    bool look(ObjectId self) const
    {
        WorldPos eye = engine->object.position(self);
        WorldPos goal = engine->object.position(target);
        ScriptQuery query = { 0, 0, self };
        ScriptHit hit;

        return target && world_distance(goal, eye) < range && engine->physics.cast(&query, eye, goal, 0.0f, &hit) && hit.object == target;
    }

    void update(ObjectId self, float delta_time)
    {
        int saw = sees;
        sees = look(self);

        if (sees)
        {
            Vec3 toward = world_sub(engine->object.position(target), engine->object.position(self));
            Vec3 rotation = engine->object.rotation(self);
            float wanted = std::atan2(toward.x, toward.z) * 180.0f / 3.14159265f;
            float difference = std::remainder(wanted - rotation.y, 360.0f);
            float step = turn_speed * delta_time;
            rotation.y += std::fmin(std::fmax(difference, -step), step);
            engine->object.set_rotation(self, rotation);
        }

        if (sees != saw)
        {
            SceneObject* object = engine->object.edit(self);

            for (int i = 0; i < 4; i++)
            {
                object->base_color[i] = sees ? alert[i] : calm[i];
            }
        }
    }
};

const ScriptProperty properties[] = {
    SCRIPT_OBJECT(Sentry, target, "What it looks for"),
    SCRIPT_FLOAT(Sentry, range, 12.0f, 0.5f, 100.0f, "How far it sees, in meters"),
    SCRIPT_FLOAT(Sentry, turn_speed, 180.0f, 0.0f, 1000.0f, "Degrees per second"),
    SCRIPT_COLOR(Sentry, alert, 1.0f, 0.08f, 0.05f, 1.0f, "Its color while it sees it"),
    SCRIPT_END
};

}

PIRENEUS_SCRIPT(Sentry) = {
    .name = "Sentry",
    .help = "Turns to its target when it sees it",
    .data_size = sizeof(Sentry),
    .properties = properties,
    .start = [](ObjectId self, void* data) { static_cast<Sentry*>(data)->start(self); },
    .update = [](ObjectId self, void* data, float delta_time) { static_cast<Sentry*>(data)->update(self, delta_time); }
};
