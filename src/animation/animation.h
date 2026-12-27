#ifndef _ANIMATION_H_
#define _ANIMATION_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Skeletal animation : rigs (a model file's node hierarchy, the joints its vertices follow, its clips), and
// animators, each playing a rig's clips for one object. Data and CPU work only : it produces joint matrices,
// that renderer/render3d deforms the meshes with, on the CPU or the GPU (Render3DSkin).
//
//     Animator* animator = animator_create(model.rig);
//     animator_play(animator, anim_rig_find_clip(model.rig, "Walk"), 1, 0.2f);
//     animators_update(animators, count, delta_time); // every frame, all at once : spread over the CPU's cores
//
// Matrices are 3 rows of 4, row-major, transforming column vectors (math/math3d.h without its last row).

#define ANIM_NAME_SIZE 64

typedef struct
{
    float translation[3];
    float rotation[4];       // quaternion, xyzw
    float scale[3];
} AnimTransform;

typedef struct
{
    char name[ANIM_NAME_SIZE];
    int parent;              // always before its children ; -1 : none
    AnimTransform rest;      // relative to its parent, where no clip moves it
} AnimNode;

// What vertices are attached to (VertexSkin::joints) : a node, and the way from the model's space, where its
// vertices are, to that node's. A node has several when meshes were bound to it in different poses.
typedef struct
{
    int node;
    float inverse_bind[12];
    float bounds[6];         // the vertices it moves, in the model's space ; min > max : none
} AnimJoint;

typedef enum
{
    ANIM_TRANSLATION,
    ANIM_ROTATION,
    ANIM_SCALE
} AnimChannel;

typedef struct
{
    int node;
    int channel;             // AnimChannel
    int offset;              // of its first float in a row of samples (AnimClip::samples), or in `constants`
} AnimTrack;

// Sampled at a fixed rate when it's loaded, whatever the file's curves : finding a pose takes no key search,
// only two rows of memory, one after the other. Only what differs from the rest pose is kept.
typedef struct
{
    char name[ANIM_NAME_SIZE];
    float duration;          // seconds
    float rate;              // samples per second
    int sample_count;        // >= 1 ; the last one is at `duration`
    int row_size;            // floats per sample
    float* samples;          // sample_count rows
    float* constants;        // the values that don't change
    AnimTrack* tracks;       // into `samples`
    int track_count;
    AnimTrack* constant_tracks;
    int constant_track_count;
} AnimClip;

typedef struct
{
    AnimNode* nodes;
    int node_count;
    AnimJoint* joints;
    int joint_count;
    AnimClip* clips;
    int clip_count;
} AnimRig;

void anim_rig_free(AnimRig* rig); // NULL : nothing
int anim_rig_find_clip(const AnimRig* rig, const char* name); // -1 : none
int anim_rig_find_node(const AnimRig* rig, const char* name);

// --- Building clips (model importers) -----------------------------------------------------------------

typedef struct AnimClipBuilder AnimClipBuilder;

AnimClipBuilder* anim_clip_begin(const AnimRig* rig, const char* name, float duration, float rate);
int anim_clip_sample_count(const AnimClipBuilder* builder);
float anim_clip_sample_time(const AnimClipBuilder* builder, int sample);
// `values` : one per sample, of 3 floats, or 4 for a rotation.
void anim_clip_add_track(AnimClipBuilder* builder, int node, AnimChannel channel, const float* values);
int anim_clip_finish(AnimClipBuilder* builder, AnimClip* out_clip); // 0 : it moves nothing, and there's no clip

// The nodes' matrices, in the model's space, for a pose of the whole rig (a transform per node).
void anim_rig_matrices(const AnimRig* rig, const AnimTransform* pose, float (*out_matrices)[12]);

void anim_matrix_multiply(const float a[12], const float b[12], float out[12]); // a * b : b first
int anim_matrix_inverse(const float m[12], float out[12]); // 0 if it has none (out : the identity)

// --- Playing ------------------------------------------------------------------------------------------

typedef struct Animator Animator;

// In the rest pose until animator_play(). The rig must outlive it.
Animator* animator_create(const AnimRig* rig);
void animator_destroy(Animator* animator); // NULL : nothing

// Starts a clip from its beginning, over `fade` seconds from what was playing, which goes on meanwhile.
// clip < 0 : back to the rest pose. Not looping, a clip stays on its last pose.
void animator_play(Animator* animator, int clip, int loop, float fade);
void animator_set_speed(Animator* animator, float speed); // 1 : normal ; negative : backward ; 0 : paused
void animator_set_time(Animator* animator, float seconds); // in the current clip
float animator_time(const Animator* animator);
int animator_clip(const Animator* animator);     // < 0 : none
int animator_finished(const Animator* animator); // a clip that doesn't loop reached its end

// Advances them all and computes their matrices, on every core (jobs/jobs.h). An animator may only be there
// once. Those whose pose didn't change cost nothing.
void animators_update(Animator* const* animators, int count, float delta_time);

// The last update's results.
const float* animator_joint_matrices(const Animator* animator); // 12 floats per joint of the rig
const float* animator_node_matrix(const Animator* animator, int node); // in the model's space : to attach things
const float* animator_bounds(const Animator* animator); // min xyz, max xyz : around every vertex, in this pose
uint32_t animator_revision(const Animator* animator); // changes with the pose ; no two animators share one

#ifdef __cplusplus
}
#endif

#endif // _ANIMATION_H_
