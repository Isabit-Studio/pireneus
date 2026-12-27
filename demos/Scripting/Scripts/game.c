// The rules of the game : counts the coins, and goes to the next scene once they're all picked up. On any object of the
// scene, an empty one for instance.
//
// Keys : R starts the scene again, T slows time down, Escape frees the mouse.

#include "pireneus_script.h"

#include <string.h>

typedef struct
{
    char next_scene[SCENE_PATH_SIZE];
    float slow_motion;
    float fall_limit;
    ObjectId player;

    int score;
    int coin_count;
} Game;

static const ScriptProperty properties[] = {
    SCRIPT_ASSET(Game, next_scene, SCRIPT_ASSET_SCENE, "Once every coin is picked up"),
    SCRIPT_FLOAT(Game, slow_motion, 0.25f, 0.0f, 1.0f, "Time's pace while T is held"),
    SCRIPT_FLOAT(Game, fall_limit, -10.0f, 0.0f, 0.0f, "Below this height, the player starts again"),
    SCRIPT_OBJECT(Game, player, "Whose fall is looked after"),
    SCRIPT_END
};

static void start(ObjectId self, void* data)
{
    Game* game = (Game*)data;
    (void)self;

    for (ObjectId object = engine->object.next(0); object; object = engine->object.next(object))
    {
        game->coin_count += engine->script.data(object, "Coin") != NULL;
    }

    engine->game.log("%s : %d coins to find", engine->game.scene(), game->coin_count);
}

static void update(ObjectId self, void* data, float delta_time)
{
    Game* game = (Game*)data;
    (void)self;
    (void)delta_time;

    engine->game.set_time_scale(engine->input.key_down(SCANCODE_T) ? game->slow_motion : 1.0f);

    int fell = game->player && engine->object.position(game->player).y < game->fall_limit;

    if (engine->input.key_pressed(SCANCODE_R) || fell)
    {
        engine->game.load_scene(NULL);
    }
}

static void message(ObjectId self, void* data, const char* name, void* argument)
{
    Game* game = (Game*)data;
    (void)self;

    if (strcmp(name, "coin") != 0)
    {
        return;
    }

    game->score += *(int*)argument;
    game->coin_count--;
    engine->game.log("Score : %d, %d left", game->score, game->coin_count);

    if (game->coin_count == 0 && game->next_scene[0])
    {
        engine->game.load_scene(game->next_scene);
    }
}

PIRENEUS_SCRIPT(Game) = {
    .name = "Game",
    .help = "Counts the coins, and goes to the next scene",
    .data_size = sizeof(Game),
    .properties = properties,
    .start = start,
    .update = update,
    .message = message
};
