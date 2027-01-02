// Throws copies of another object, where the camera looks (3D), or where the mouse points (2D) : on the player, for
// instance. What it throws can be inactive in the scene : then it's only there to be copied.

#include "pireneus_script.h"

#define MAX_THROWN 32

typedef struct
{
    ObjectId ammunition;
    float speed;
    float lifetime;

    ObjectId thrown[MAX_THROWN]; // the oldest ones are replaced
    float ages[MAX_THROWN];
    int next;
} Thrower;

static const ScriptProperty properties[] = {
    SCRIPT_OBJECT(Thrower, ammunition, "What it throws copies of"),
    SCRIPT_FLOAT(Thrower, speed, 14.0f, 0.0f, 100.0f, "m/s"),
    SCRIPT_FLOAT(Thrower, lifetime, 8.0f, 0.1f, 120.0f, "Seconds, until what's thrown disappears"),
    SCRIPT_END
};

static Vec3 aim(ObjectId self)
{
    WorldPos origin;
    Vec3 direction;
    float width;
    float height;

    if (engine->object.get(self)->is_2d)
    {
        float x;
        float y;
        engine->input.mouse_position(&x, &y);
        engine->camera.ray(x, y, &origin, &direction);
        Vec3 toward = world_sub(origin, engine->object.position(self));
        toward.z = 0.0f;
        return vec3_normalize(toward);
    }

    engine->camera.size(&width, &height);
    engine->camera.ray(width * 0.5f, height * 0.5f, &origin, &direction);
    return vec3_normalize(vec3_add(vec3_normalize(direction), vec3(0.0f, 0.15f, 0.0f)));
}

static void update(ObjectId self, void* data, float delta_time)
{
    Thrower* thrower = (Thrower*)data;

    for (int i = 0; i < MAX_THROWN; i++)
    {
        thrower->ages[i] += delta_time;

        if (thrower->thrown[i] && thrower->ages[i] > thrower->lifetime)
        {
            engine->object.destroy(thrower->thrown[i]);
            thrower->thrown[i] = 0;
        }
    }

    const SceneObject* ammunition = engine->object.get(thrower->ammunition);

    if (!ammunition || !engine->input.mouse_pressed(MOUSE_LEFT))
    {
        return;
    }

    Vec3 direction = aim(self);
    WorldPos position = world_add(engine->object.position(self), vec3_scale(direction, 1.2f));
    ObjectId thrown = engine->object.spawn(ammunition, NULL, position);
    engine->physics.set_velocity(thrown, vec3_scale(direction, thrower->speed));

    engine->object.destroy(thrower->thrown[thrower->next]); // nothing, if there's none
    thrower->thrown[thrower->next] = thrown;
    thrower->ages[thrower->next] = 0.0f;
    thrower->next = (thrower->next + 1) % MAX_THROWN;
}

PIRENEUS_SCRIPT(Thrower) = {
    .name = "Thrower",
    .help = "Throws copies of an object with the left mouse button",
    .data_size = sizeof(Thrower),
    .properties = properties,
    .update = update
};
