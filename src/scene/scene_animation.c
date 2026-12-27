#include "scene/scene_animation.h"

#include <SDL3/SDL.h>

#include "animation/animation.h"
#include "assets/asset_database.h"

#define FADE 0.25f // seconds, from a clip to the next

typedef struct
{
    Animator* animator;     // NULL : not animated
    const AnimRig* rig;     // what it was created for
    int loop;
    Render3DSkin skin;
} AnimatedObject;

static AnimatedObject animated[SCENE_MAX_OBJECTS];
static int animated_count;  // slots used by the last update

static void forget(AnimatedObject* slot)
{
    animator_destroy(slot->animator);
    SDL_zerop(slot);
}

void scene_animation_clear(void)
{
    for (int i = 0; i < animated_count; i++)
    {
        forget(&animated[i]);
    }

    animated_count = 0;
}

// Its animator, playing what the object asks for ; NULL if it isn't animated.
static Animator* prepare(const SceneObject* object, AnimatedObject* slot, const LoadedModel** out_model)
{
    const LoadedModel* model = object->animation[0] && object->model[0] ? asset_get_model(object->model) : NULL;
    int clip = model && model->data.rig ? anim_rig_find_clip(model->data.rig, object->animation) : -1;

    if (clip < 0)
    {
        forget(slot);
        return NULL;
    }

    if (!slot->animator || slot->rig != model->data.rig)
    {
        forget(slot);
        slot->animator = animator_create(model->data.rig);
        slot->rig = model->data.rig;
        slot->loop = object->animation_loop;
        animator_play(slot->animator, clip, slot->loop, 0.0f);
        animator_set_time(slot->animator, object->animation_start);
    }
    else if (animator_clip(slot->animator) != clip || slot->loop != object->animation_loop)
    {
        slot->loop = object->animation_loop;
        animator_play(slot->animator, clip, slot->loop, FADE);
    }

    animator_set_speed(slot->animator, object->animation_speed);
    *out_model = model;
    return slot->animator;
}

void scene_animation_update(const Scene* scene, float delta_time)
{
    static Animator* playing[SCENE_MAX_OBJECTS];
    static const LoadedModel* models[SCENE_MAX_OBJECTS];
    int playing_count = 0;

    for (int i = 0; i < scene->count; i++)
    {
        models[i] = NULL;
        Animator* animator = prepare(&scene->objects[i], &animated[i], &models[i]);

        if (animator)
        {
            playing[playing_count++] = animator;
        }
    }

    for (int i = scene->count; i < animated_count; i++)
    {
        forget(&animated[i]);
    }

    animated_count = scene->count;
    animators_update(playing, playing_count, delta_time);

    for (int i = 0; i < scene->count; i++)
    {
        AnimatedObject* slot = &animated[i];

        if (!slot->animator)
        {
            continue;
        }

        const ModelData* data = &models[i]->data;
        slot->skin.vertices = data->vertices;
        slot->skin.skins = data->skins;
        slot->skin.vertex_count = data->vertex_count;
        slot->skin.skins_buffer = models[i]->skins_buffer;
        slot->skin.joints = animator_joint_matrices(slot->animator);
        slot->skin.joint_count = data->rig->joint_count;
        slot->skin.revision = animator_revision(slot->animator);
        SDL_memcpy(slot->skin.bounds, animator_bounds(slot->animator), sizeof(slot->skin.bounds));
    }
}

const Render3DSkin* scene_animation_skin(int object_index)
{
    return object_index >= 0 && object_index < animated_count && animated[object_index].animator ? &animated[object_index].skin : NULL;
}
