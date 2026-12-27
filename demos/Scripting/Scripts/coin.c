// A coin : it turns, until the player goes through it. The object needs a body that's a trigger ; in 2D as in 3D.

#include "pireneus_script.h"

typedef struct
{
    int value;
    float turn_speed;
    char sound[SCENE_PATH_SIZE];
} Coin;

static const ScriptProperty properties[] = {
    SCRIPT_INT(Coin, value, 1, 0, 100, "What it adds to the score"),
    SCRIPT_FLOAT(Coin, turn_speed, 120.0f, 0.0f, 720.0f, "Degrees per second"),
    SCRIPT_ASSET(Coin, sound, SCRIPT_ASSET_AUDIO, "Played when it's picked up"),
    SCRIPT_END
};

static void update(ObjectId self, void* data, float delta_time)
{
    Coin* coin = (Coin*)data;
    Vec3 rotation = engine->object.rotation(self);

    if (engine->object.get(self)->is_2d)
    {
        rotation.z += coin->turn_speed * delta_time;
    }
    else
    {
        rotation.y += coin->turn_speed * delta_time;
    }

    engine->object.set_rotation(self, rotation);
}

static void contact(ObjectId self, void* data, const ScriptContact* contact)
{
    Coin* coin = (Coin*)data;

    if (!contact->begin || !engine->script.data(contact->other, "Character Controller"))
    {
        return;
    }

    if (coin->sound[0])
    {
        engine->audio.play(0, coin->sound, 0.6f, 0);
    }

    // To whatever keeps the score : a coin doesn't have to know which script that is.
    engine->script.send(0, "coin", &coin->value);
    engine->object.destroy(self);
}

PIRENEUS_SCRIPT(Coin) = {
    .name = "Coin",
    .help = "Turns, and is picked up by the player",
    .data_size = sizeof(Coin),
    .properties = properties,
    .update = update,
    .contact = contact
};
