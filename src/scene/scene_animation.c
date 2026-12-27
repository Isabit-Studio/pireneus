#include "scene/scene_animation.h"

#include <SDL3/SDL.h>

#include "animation/animation.h"
#include "assets/assets.h"

#define FADE 0.25f // seconds, from a clip to the next, unless it's asked for by hand

typedef struct
{
    Animator* animator;     // NULL : not animated
    const AnimRig* rig;     // what it was created for
    int loop;
    Render3DSkin skin;
} AnimatedObject;

// What was asked for between two updates, by hand.
typedef struct
{
    int has_fade;
    int has_time;
    float fade;
    float time;
} AnimationRequest;

static AnimatedObject animated[SCENE_MAX_OBJECTS];
static int animated_count;  // slots used by the last update
static AnimationRequest requests[SCENE_MAX_OBJECTS];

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
    SDL_zeroa(requests);
}

void scene_animation_forget(int index)
{
    SDL_zero(requests[index]);
    forget(&animated[index]);
}

void scene_animation_play(SceneObject* object, int index, const char* clip, int loop, float fade)
{
    if (SDL_strcmp(object->animation, clip) == 0 && object->animation_loop == (loop != 0))
    {
        return;
    }

    SDL_snprintf(object->animation, sizeof(object->animation), "%s", clip);
    object->animation_loop = loop != 0;
    object->animation_start = 0.0f;
    requests[index].has_fade = 1;
    requests[index].fade = fade;
    requests[index].has_time = 0;
}

void scene_animation_set_time(int index, float seconds)
{
    requests[index].has_time = 1;
    requests[index].time = seconds;
}

float scene_animation_time(int index)
{
    return requests[index].has_time ? requests[index].time : requests[index].has_fade || !animated[index].animator ? 0.0f : animator_time(animated[index].animator);
}

int scene_animation_finished(int index)
{
    return !requests[index].has_time && !requests[index].has_fade && animated[index].animator && animator_finished(animated[index].animator);
}

int scene_animation_node(const SceneObject* object, int index, const char* name, Mat4* out)
{
    const ModelAsset* model = object->model[0] ? assets_model(object->model) : NULL;
    int node = model && model->rig ? anim_rig_find_node(model->rig, name) : -1;
    *out = mat4_identity();

    if (node < 0)
    {
        return 0;
    }

    if (animated[index].animator && animated[index].rig == model->rig)
    {
        SDL_memcpy(out->m, animator_node_matrix(animated[index].animator, node), sizeof(float) * 12);
        return 1;
    }

    // Not animated : as in its file.
    AnimTransform* pose = SDL_malloc(sizeof(AnimTransform) * (size_t)model->rig->node_count);
    float (*matrices)[12] = SDL_malloc(sizeof(float[12]) * (size_t)model->rig->node_count);

    if (pose && matrices)
    {
        for (int i = 0; i < model->rig->node_count; i++)
        {
            pose[i] = model->rig->nodes[i].rest;
        }

        anim_rig_matrices(model->rig, pose, matrices);
        SDL_memcpy(out->m, matrices[node], sizeof(matrices[node]));
    }

    SDL_free(pose);
    SDL_free(matrices);
    return 1;
}

// Its animator, playing what the object asks for ; NULL if it isn't animated.
static Animator* prepare(const SceneObject* object, AnimatedObject* slot, AnimationRequest* request, const ModelAsset** out_model)
{
    const ModelAsset* model = object->animation[0] && object->model[0] ? assets_model(object->model) : NULL;
    int clip = model && model->rig ? anim_rig_find_clip(model->rig, object->animation) : -1;

    if (clip < 0)
    {
        SDL_zerop(request);
        forget(slot);
        return NULL;
    }

    if (!slot->animator || slot->rig != model->rig)
    {
        forget(slot);
        slot->animator = animator_create(model->rig);
        slot->rig = model->rig;
        slot->loop = object->animation_loop;
        animator_play(slot->animator, clip, slot->loop, 0.0f);
        animator_set_time(slot->animator, object->animation_start);
    }
    else if (animator_clip(slot->animator) != clip || slot->loop != object->animation_loop)
    {
        slot->loop = object->animation_loop;
        animator_play(slot->animator, clip, slot->loop, request->has_fade ? request->fade : FADE);
    }

    if (request->has_time)
    {
        animator_set_time(slot->animator, request->time);
    }

    SDL_zerop(request);

    animator_set_speed(slot->animator, object->animation_speed);
    *out_model = model;
    return slot->animator;
}

void scene_animation_update(const Scene* scene, float delta_time)
{
    static Animator* playing[SCENE_MAX_OBJECTS];
    static const ModelAsset* models[SCENE_MAX_OBJECTS];
    int playing_count = 0;

    for (int i = 0; i < scene->count; i++)
    {
        models[i] = NULL;
        Animator* animator = prepare(&scene->objects[i], &animated[i], &requests[i], &models[i]);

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

        const ModelAsset* model = models[i];
        slot->skin.vertices = model->vertices;
        slot->skin.skins = model->skins;
        slot->skin.vertex_count = model->vertex_count;
        slot->skin.skins_buffer = model->skins_buffer;
        slot->skin.joints = animator_joint_matrices(slot->animator);
        slot->skin.joint_count = model->rig->joint_count;
        slot->skin.revision = animator_revision(slot->animator);
        SDL_memcpy(slot->skin.bounds, animator_bounds(slot->animator), sizeof(slot->skin.bounds));
    }
}

const Render3DSkin* scene_animation_skin(int object_index)
{
    return object_index >= 0 && object_index < animated_count && animated[object_index].animator ? &animated[object_index].skin : NULL;
}
