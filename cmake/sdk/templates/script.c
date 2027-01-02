// SCRIPT_TITLE : what it does, in a line.
//
// The scripting API is documented in pireneus_script.h, and in the engine's docs/Scripting.md.

#include "pireneus_script.h"

typedef struct
{
    // Properties : set in the inspector, for each object.
    float speed;

    // Anything else it needs to remember. Zeros at first.
    double height; // positions are in 64 bits : WorldPos
} SCRIPT_IDENTIFIER;

static const ScriptProperty properties[] = {
    SCRIPT_FLOAT(SCRIPT_IDENTIFIER, speed, 1.0f, 0.0f, 10.0f, "Times per second"),
    SCRIPT_END
};

// Once, before anything else.
static void start(ObjectId self, void* data)
{
    SCRIPT_IDENTIFIER* script = (SCRIPT_IDENTIFIER*)data;
    script->height = engine->object.position(self).y;
}

// Every frame.
static void update(ObjectId self, void* data, float delta_time)
{
    SCRIPT_IDENTIFIER* script = (SCRIPT_IDENTIFIER*)data;
    WorldPos position = engine->object.position(self);
    position.y = script->height + 0.25f * sinf(engine->game.time() * script->speed * 6.2832f);
    engine->object.set_position(self, position);
    (void)delta_time;
}

// It touches something, or stopped to : both have to have a body.
static void contact(ObjectId self, void* data, const ScriptContact* contact)
{
    if (contact->begin)
    {
        engine->game.log("%s : touched by %s", engine->object.get(self)->name, engine->object.get(contact->other)->name);
    }

    (void)data;
}

// There's more : fixed_update, late_update, message, stop.
PIRENEUS_SCRIPT(SCRIPT_IDENTIFIER) = {
    .name = "SCRIPT_TITLE",
    .help = "What the editor says of it",
    .data_size = sizeof(SCRIPT_IDENTIFIER),
    .properties = properties,
    .start = start,
    .update = update,
    .contact = contact
};
