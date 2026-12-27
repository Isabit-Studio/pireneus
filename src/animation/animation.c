#include "animation/animation.h"

#include <SDL3/SDL.h>
#include <float.h>

#include "jobs/jobs.h"

#define ANIMATORS_PER_JOB 4

// What a channel may drift by (exporters' rounding) and still count as constant.
#define CONSTANT_TOLERANCE 1e-5f

static int channel_size(int channel)
{
    return channel == ANIM_ROTATION ? 4 : 3;
}

static float* channel_of(AnimTransform* transform, int channel)
{
    return channel == ANIM_TRANSLATION ? transform->translation : channel == ANIM_ROTATION ? transform->rotation : transform->scale;
}

// --- Matrices -----------------------------------------------------------------------------------------

void anim_matrix_multiply(const float a[12], const float b[12], float out[12])
{
    float r[12];

    for (int row = 0; row < 3; row++)
    {
        const float* m = &a[row * 4];

        for (int column = 0; column < 4; column++)
        {
            r[row * 4 + column] = m[0] * b[column] + m[1] * b[4 + column] + m[2] * b[8 + column];
        }

        r[row * 4 + 3] += m[3];
    }

    SDL_memcpy(out, r, sizeof(r));
}

int anim_matrix_inverse(const float m[12], float out[12])
{
    float c00 = m[5] * m[10] - m[6] * m[9];
    float c01 = m[6] * m[8] - m[4] * m[10];
    float c02 = m[4] * m[9] - m[5] * m[8];
    float determinant = m[0] * c00 + m[1] * c01 + m[2] * c02;

    if (SDL_fabsf(determinant) < 1e-30f)
    {
        static const float identity[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
        SDL_memcpy(out, identity, sizeof(identity));
        return 0;
    }

    float s = 1.0f / determinant;
    float r[12];
    r[0] = c00 * s;
    r[1] = (m[2] * m[9] - m[1] * m[10]) * s;
    r[2] = (m[1] * m[6] - m[2] * m[5]) * s;
    r[4] = c01 * s;
    r[5] = (m[0] * m[10] - m[2] * m[8]) * s;
    r[6] = (m[2] * m[4] - m[0] * m[6]) * s;
    r[8] = c02 * s;
    r[9] = (m[1] * m[8] - m[0] * m[9]) * s;
    r[10] = (m[0] * m[5] - m[1] * m[4]) * s;

    for (int row = 0; row < 3; row++)
    {
        r[row * 4 + 3] = -(r[row * 4] * m[3] + r[row * 4 + 1] * m[7] + r[row * 4 + 2] * m[11]);
    }

    SDL_memcpy(out, r, sizeof(r));
    return 1;
}

static void transform_matrix(const AnimTransform* t, float out[12])
{
    float x = t->rotation[0], y = t->rotation[1], z = t->rotation[2], w = t->rotation[3];
    const float* s = t->scale;

    out[0] = (1.0f - 2.0f * (y * y + z * z)) * s[0];
    out[1] = 2.0f * (x * y - z * w) * s[1];
    out[2] = 2.0f * (x * z + y * w) * s[2];
    out[3] = t->translation[0];
    out[4] = 2.0f * (x * y + z * w) * s[0];
    out[5] = (1.0f - 2.0f * (x * x + z * z)) * s[1];
    out[6] = 2.0f * (y * z - x * w) * s[2];
    out[7] = t->translation[1];
    out[8] = 2.0f * (x * z - y * w) * s[0];
    out[9] = 2.0f * (y * z + x * w) * s[1];
    out[10] = (1.0f - 2.0f * (x * x + y * y)) * s[2];
    out[11] = t->translation[2];
}

void anim_rig_matrices(const AnimRig* rig, const AnimTransform* pose, float (*out)[12])
{
    for (int n = 0; n < rig->node_count; n++)
    {
        int parent = rig->nodes[n].parent;
        transform_matrix(&pose[n], out[n]);

        if (parent >= 0)
        {
            anim_matrix_multiply(out[parent], out[n], out[n]);
        }
    }
}

// --- Rigs ---------------------------------------------------------------------------------------------

void anim_rig_free(AnimRig* rig)
{
    if (!rig)
    {
        return;
    }

    for (int c = 0; c < rig->clip_count; c++)
    {
        SDL_free(rig->clips[c].samples);
        SDL_free(rig->clips[c].constants);
        SDL_free(rig->clips[c].tracks);
        SDL_free(rig->clips[c].constant_tracks);
    }

    SDL_free(rig->clips);
    SDL_free(rig->joints);
    SDL_free(rig->nodes);
    SDL_free(rig);
}

int anim_rig_find_clip(const AnimRig* rig, const char* name)
{
    for (int c = 0; c < rig->clip_count; c++)
    {
        if (SDL_strcmp(rig->clips[c].name, name) == 0)
        {
            return c;
        }
    }

    return -1;
}

int anim_rig_find_node(const AnimRig* rig, const char* name)
{
    for (int n = 0; n < rig->node_count; n++)
    {
        if (SDL_strcmp(rig->nodes[n].name, name) == 0)
        {
            return n;
        }
    }

    return -1;
}

// --- Building clips -----------------------------------------------------------------------------------

struct AnimClipBuilder
{
    const AnimRig* rig;
    AnimClip clip;
    float** values;      // per moving track, until they're interleaved
    int track_capacity;
    int constant_capacity;
    int constant_size;   // floats
};

AnimClipBuilder* anim_clip_begin(const AnimRig* rig, const char* name, float duration, float rate)
{
    AnimClipBuilder* builder = SDL_calloc(1, sizeof(AnimClipBuilder));
    builder->rig = rig;

    AnimClip* clip = &builder->clip;
    SDL_strlcpy(clip->name, name, sizeof(clip->name));
    clip->duration = SDL_max(duration, 0.0f);

    // A whole number of intervals : the rate is adjusted for the last sample to land on the end.
    int intervals = (int)SDL_ceilf(clip->duration * rate - 1e-3f);
    clip->sample_count = SDL_max(intervals, 0) + 1;
    clip->rate = clip->sample_count > 1 ? (float)(clip->sample_count - 1) / clip->duration : 0.0f;

    return builder;
}

int anim_clip_sample_count(const AnimClipBuilder* builder)
{
    return builder->clip.sample_count;
}

float anim_clip_sample_time(const AnimClipBuilder* builder, int sample)
{
    return builder->clip.sample_count > 1 ? builder->clip.duration * (float)sample / (float)(builder->clip.sample_count - 1) : 0.0f;
}

void anim_clip_add_track(AnimClipBuilder* builder, int node, AnimChannel channel, const float* source)
{
    AnimClip* clip = &builder->clip;
    int size = channel_size(channel);
    size_t bytes = sizeof(float) * (size_t)size * (size_t)clip->sample_count;
    float* values = SDL_malloc(bytes);
    SDL_memcpy(values, source, bytes);

    const float* rest = channel_of(&builder->rig->nodes[node].rest, channel);
    int constant = 1;
    int at_rest = 1;

    for (int s = 0; s < clip->sample_count; s++)
    {
        float* value = &values[s * size];

        // q and -q are the same rotation : kept on the side of the previous one, so that interpolating between
        // the two takes the short way without having to check it at runtime.
        if (channel == ANIM_ROTATION)
        {
            const float* previous = s > 0 ? value - 4 : rest;
            float dot = value[0] * previous[0] + value[1] * previous[1] + value[2] * previous[2] + value[3] * previous[3];

            for (int c = 0; c < 4 && dot < 0.0f; c++)
            {
                value[c] = -value[c];
            }
        }

        for (int c = 0; c < size; c++)
        {
            float tolerance = CONSTANT_TOLERANCE * SDL_max(1.0f, SDL_fabsf(values[c]));
            constant &= SDL_fabsf(value[c] - values[c]) <= tolerance;
            at_rest &= SDL_fabsf(value[c] - rest[c]) <= tolerance;
        }
    }

    if (at_rest)
    {
        SDL_free(values);
        return;
    }

    if (constant)
    {
        if (clip->constant_track_count == builder->constant_capacity)
        {
            builder->constant_capacity = SDL_max(16, builder->constant_capacity * 2);
            clip->constant_tracks = SDL_realloc(clip->constant_tracks, sizeof(AnimTrack) * (size_t)builder->constant_capacity);
            clip->constants = SDL_realloc(clip->constants, sizeof(float) * 4 * (size_t)builder->constant_capacity);
        }

        AnimTrack track = { node, channel, builder->constant_size };
        clip->constant_tracks[clip->constant_track_count++] = track;
        SDL_memcpy(&clip->constants[builder->constant_size], values, sizeof(float) * (size_t)size);
        builder->constant_size += size;
        SDL_free(values);
        return;
    }

    if (clip->track_count == builder->track_capacity)
    {
        builder->track_capacity = SDL_max(64, builder->track_capacity * 2);
        clip->tracks = SDL_realloc(clip->tracks, sizeof(AnimTrack) * (size_t)builder->track_capacity);
        builder->values = SDL_realloc(builder->values, sizeof(float*) * (size_t)builder->track_capacity);
    }

    AnimTrack track = { node, channel, clip->row_size };
    builder->values[clip->track_count] = values;
    clip->tracks[clip->track_count++] = track;
    clip->row_size += size;
}

int anim_clip_finish(AnimClipBuilder* builder, AnimClip* out_clip)
{
    AnimClip* clip = &builder->clip;
    int moves = clip->track_count > 0 || clip->constant_track_count > 0;

    if (clip->track_count == 0)
    {
        clip->sample_count = 1; // a pose
    }
    else
    {
        clip->samples = SDL_malloc(sizeof(float) * (size_t)clip->row_size * (size_t)clip->sample_count);
    }

    for (int t = 0; t < clip->track_count; t++)
    {
        int size = channel_size(clip->tracks[t].channel);

        for (int s = 0; s < clip->sample_count; s++)
        {
            SDL_memcpy(&clip->samples[(size_t)s * (size_t)clip->row_size + (size_t)clip->tracks[t].offset], &builder->values[t][s * size],
                sizeof(float) * (size_t)size);
        }

        SDL_free(builder->values[t]);
    }

    if (moves)
    {
        *out_clip = *clip;
    }

    SDL_free(builder->values);
    SDL_free(builder);

    return moves;
}

// --- Playing ------------------------------------------------------------------------------------------

typedef struct
{
    int clip; // < 0 : the rest pose
    int loop;
    float time;
} Playback;

struct Animator
{
    const AnimRig* rig;
    Playback playing;
    Playback fading;         // what was playing before
    float fade_duration;     // <= 0 : no fade going on
    float fade_time;
    float speed;
    int changed;             // something was set since the last update

    AnimTransform* pose;
    AnimTransform* fading_pose; // allocated by the first fade
    float (*nodes)[12];
    float (*joints)[12];
    float bounds[6];
    uint32_t revision;
};

static uint32_t last_revision;

Animator* animator_create(const AnimRig* rig)
{
    Animator* animator = SDL_calloc(1, sizeof(Animator));
    animator->rig = rig;
    animator->playing.clip = -1;
    animator->fading.clip = -1;
    animator->speed = 1.0f;
    animator->changed = 1;
    animator->pose = SDL_malloc(sizeof(AnimTransform) * (size_t)SDL_max(1, rig->node_count));
    animator->nodes = SDL_malloc(sizeof(*animator->nodes) * (size_t)SDL_max(1, rig->node_count));
    animator->joints = SDL_malloc(sizeof(*animator->joints) * (size_t)SDL_max(1, rig->joint_count));

    animators_update(&animator, 1, 0.0f); // its results are valid from the start

    return animator;
}

void animator_destroy(Animator* animator)
{
    if (!animator)
    {
        return;
    }

    SDL_free(animator->pose);
    SDL_free(animator->fading_pose);
    SDL_free(animator->nodes);
    SDL_free(animator->joints);
    SDL_free(animator);
}

void animator_play(Animator* animator, int clip, int loop, float fade)
{
    // A fade interrupted by another starts from the clip that was coming in.
    animator->fading = animator->playing;
    animator->fade_duration = fade;
    animator->fade_time = 0.0f;

    animator->playing.clip = clip < animator->rig->clip_count ? clip : -1;
    animator->playing.loop = loop;
    animator->playing.time = 0.0f;
    animator->changed = 1;

    if (fade > 0.0f && !animator->fading_pose)
    {
        animator->fading_pose = SDL_malloc(sizeof(AnimTransform) * (size_t)SDL_max(1, animator->rig->node_count));
    }
}

void animator_set_speed(Animator* animator, float speed)
{
    animator->speed = speed;
}

static float clip_duration(const Animator* animator, const Playback* playback)
{
    return playback->clip >= 0 ? animator->rig->clips[playback->clip].duration : 0.0f;
}

static float wrap_time(const Animator* animator, const Playback* playback, float time)
{
    float duration = clip_duration(animator, playback);

    if (duration <= 0.0f)
    {
        return 0.0f;
    }

    if (!playback->loop)
    {
        return SDL_clamp(time, 0.0f, duration);
    }

    time = SDL_fmodf(time, duration);
    return time < 0.0f ? time + duration : time;
}

void animator_set_time(Animator* animator, float seconds)
{
    float time = wrap_time(animator, &animator->playing, seconds);
    animator->changed |= time != animator->playing.time;
    animator->playing.time = time;
}

float animator_time(const Animator* animator)
{
    return animator->playing.time;
}

int animator_clip(const Animator* animator)
{
    return animator->playing.clip;
}

int animator_finished(const Animator* animator)
{
    const Playback* playing = &animator->playing;
    return playing->clip >= 0 && !playing->loop && playing->time >= clip_duration(animator, playing);
}

static void normalize_rotation(float q[4])
{
    float length = SDL_sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    float scale = length > 0.0f ? 1.0f / length : 0.0f;

    for (int c = 0; c < 4; c++)
    {
        q[c] *= scale;
    }
}

static void sample_clip(const AnimRig* rig, const Playback* playback, AnimTransform* pose)
{
    for (int n = 0; n < rig->node_count; n++)
    {
        pose[n] = rig->nodes[n].rest;
    }

    if (playback->clip < 0)
    {
        return;
    }

    const AnimClip* clip = &rig->clips[playback->clip];

    for (int t = 0; t < clip->constant_track_count; t++)
    {
        const AnimTrack* track = &clip->constant_tracks[t];
        SDL_memcpy(channel_of(&pose[track->node], track->channel), &clip->constants[track->offset], sizeof(float) * (size_t)channel_size(track->channel));
    }

    if (clip->track_count == 0)
    {
        return;
    }

    float position = playback->time * clip->rate;
    int first = SDL_clamp((int)position, 0, SDL_max(0, clip->sample_count - 2));
    float blend = SDL_clamp(position - (float)first, 0.0f, 1.0f);
    const float* a = &clip->samples[(size_t)first * (size_t)clip->row_size];
    const float* b = clip->sample_count > 1 ? a + clip->row_size : a;

    for (int t = 0; t < clip->track_count; t++)
    {
        const AnimTrack* track = &clip->tracks[t];
        const float* from = &a[track->offset];
        const float* to = &b[track->offset];
        float* out = channel_of(&pose[track->node], track->channel);

        out[0] = from[0] + (to[0] - from[0]) * blend;
        out[1] = from[1] + (to[1] - from[1]) * blend;
        out[2] = from[2] + (to[2] - from[2]) * blend;

        // Samples are close to each other : a normalized lerp is as good as a slerp.
        if (track->channel == ANIM_ROTATION)
        {
            out[3] = from[3] + (to[3] - from[3]) * blend;
            normalize_rotation(out);
        }
    }
}

static void blend_poses(AnimTransform* pose, const AnimTransform* from, int count, float weight)
{
    for (int n = 0; n < count; n++)
    {
        float* q = pose[n].rotation;
        const float* p = from[n].rotation;
        float sign = q[0] * p[0] + q[1] * p[1] + q[2] * p[2] + q[3] * p[3] < 0.0f ? -1.0f : 1.0f;

        for (int c = 0; c < 4; c++)
        {
            q[c] = p[c] * sign + (q[c] - p[c] * sign) * weight;
        }

        normalize_rotation(q);

        for (int c = 0; c < 3; c++)
        {
            pose[n].translation[c] = from[n].translation[c] + (pose[n].translation[c] - from[n].translation[c]) * weight;
            pose[n].scale[c] = from[n].scale[c] + (pose[n].scale[c] - from[n].scale[c]) * weight;
        }
    }
}

// A skinned vertex is an average of where each of its joints would take it, so it's inside the box around
// each joint's own vertices, moved by that joint, all joined together.
static void compute_bounds(Animator* animator)
{
    float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
    float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

    for (int j = 0; j < animator->rig->joint_count; j++)
    {
        const float* box = animator->rig->joints[j].bounds;
        const float* m = animator->joints[j];

        if (box[0] > box[3])
        {
            continue;
        }

        for (int row = 0; row < 3; row++)
        {
            float center = m[row * 4 + 3];
            float extent = 0.0f;

            for (int c = 0; c < 3; c++)
            {
                center += m[row * 4 + c] * (box[c] + box[c + 3]) * 0.5f;
                extent += SDL_fabsf(m[row * 4 + c]) * (box[c + 3] - box[c]) * 0.5f;
            }

            lo[row] = SDL_min(lo[row], center - extent);
            hi[row] = SDL_max(hi[row], center + extent);
        }
    }

    for (int axis = 0; axis < 3; axis++)
    {
        int empty = lo[axis] > hi[axis];
        animator->bounds[axis] = empty ? 0.0f : lo[axis];
        animator->bounds[axis + 3] = empty ? 0.0f : hi[axis];
    }
}

typedef struct
{
    Animator* const* animators;
    float delta_time;
    uint32_t first_revision;
} UpdateContext;

static void update_animators(void* data, int begin, int end)
{
    const UpdateContext* context = data;

    for (int i = begin; i < end; i++)
    {
        Animator* animator = context->animators[i];
        const AnimRig* rig = animator->rig;
        float step = context->delta_time * animator->speed;
        int fading = animator->fade_duration > 0.0f;

        float time = wrap_time(animator, &animator->playing, animator->playing.time + step);
        int moved = animator->changed || time != animator->playing.time || (fading && context->delta_time > 0.0f);

        if (!moved)
        {
            continue;
        }

        animator->playing.time = time;
        sample_clip(rig, &animator->playing, animator->pose);

        if (fading)
        {
            animator->fading.time = wrap_time(animator, &animator->fading, animator->fading.time + step);
            animator->fade_time += context->delta_time;

            float t = SDL_clamp(animator->fade_time / animator->fade_duration, 0.0f, 1.0f);

            if (t < 1.0f)
            {
                sample_clip(rig, &animator->fading, animator->fading_pose);
                blend_poses(animator->pose, animator->fading_pose, rig->node_count, t * t * (3.0f - 2.0f * t));
            }
            else
            {
                animator->fade_duration = 0.0f;
            }
        }

        anim_rig_matrices(rig, animator->pose, animator->nodes);

        for (int j = 0; j < rig->joint_count; j++)
        {
            anim_matrix_multiply(animator->nodes[rig->joints[j].node], rig->joints[j].inverse_bind, animator->joints[j]);
        }

        compute_bounds(animator);
        animator->changed = 0;
        animator->revision = context->first_revision + (uint32_t)i;
    }
}

void animators_update(Animator* const* animators, int count, float delta_time)
{
    // Revisions are handed out in blocks : no thread has to ask for one.
    UpdateContext context = { animators, delta_time, last_revision + 1 };
    last_revision += (uint32_t)SDL_max(count, 0);

    jobs_parallel_for(count, ANIMATORS_PER_JOB, update_animators, &context);
}

const float* animator_joint_matrices(const Animator* animator)
{
    return animator->joints[0];
}

const float* animator_node_matrix(const Animator* animator, int node)
{
    return animator->nodes[node];
}

const float* animator_bounds(const Animator* animator)
{
    return animator->bounds;
}

uint32_t animator_revision(const Animator* animator)
{
    return animator->revision;
}
