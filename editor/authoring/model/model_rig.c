#include "model/model_rig.h"

#include <SDL3/SDL.h>
#include <float.h>
#include <stdio.h>

#include "debug.h"

#define DEFAULT_RATE 30.0f
#define MAX_RATE 60.0f
#define MAX_JOINTS 65536 // VertexSkin's are 16 bits

void model_pack_skin(const int* joints, const float* weights, int count, int fallback, VertexSkin* out)
{
    int best[4] = { -1, -1, -1, -1 };
    float total = 0.0f;

    for (int i = 0; i < count; i++)
    {
        if (!(weights[i] > 0.0f) || joints[i] < 0)
        {
            continue;
        }

        for (int k = 0; k < 4; k++)
        {
            if (best[k] < 0 || weights[i] > weights[best[k]])
            {
                for (int m = 3; m > k; m--)
                {
                    best[m] = best[m - 1];
                }

                best[k] = i;
                break;
            }
        }
    }

    for (int k = 0; k < 4 && best[k] >= 0; k++)
    {
        total += weights[best[k]];
    }

    SDL_zerop(out);

    if (total <= 0.0f)
    {
        out->joints[0] = (uint16_t)fallback;
        out->weights[0] = 65535;
        return;
    }

    // Rounded, and the strongest takes what's left : they always add up to exactly one.
    int left = 65535;

    for (int k = 3; k >= 0; k--)
    {
        if (best[k] >= 0)
        {
            int weight = k == 0 ? left : (int)(weights[best[k]] / total * 65535.0f + 0.5f);
            out->joints[k] = (uint16_t)joints[best[k]];
            out->weights[k] = (uint16_t)weight;
            left -= weight;
        }
    }
}

void model_rig_compute_bounds(AnimRig* rig, const MeshVertex* vertices, const VertexSkin* skins, int vertex_count)
{
    for (int j = 0; j < rig->joint_count; j++)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            rig->joints[j].bounds[axis] = FLT_MAX;
            rig->joints[j].bounds[axis + 3] = -FLT_MAX;
        }
    }

    for (int v = 0; v < vertex_count; v++)
    {
        const float position[3] = { vertices[v].x, vertices[v].y, vertices[v].z };

        for (int k = 0; k < 4; k++)
        {
            if (skins[v].weights[k] == 0)
            {
                continue;
            }

            float* bounds = rig->joints[skins[v].joints[k]].bounds;

            for (int axis = 0; axis < 3; axis++)
            {
                bounds[axis] = SDL_min(bounds[axis], position[axis]);
                bounds[axis + 3] = SDL_max(bounds[axis + 3], position[axis]);
            }
        }
    }
}

void model_rig_free_maps(ModelRig* rig)
{
    SDL_free(rig->node_map);
    SDL_free(rig->mesh_joints);
    SDL_free(rig->skin_joints);
    SDL_free(rig->mesh_to_model);
    rig->node_map = NULL;
    rig->mesh_joints = NULL;
    rig->skin_joints = NULL;
    rig->mesh_to_model = NULL;
}

// Files list nodes in any order ; a rig has parents first. `parents` : the file's, -1 for none.
static void order_nodes(ModelRig* out, const int* parents, int count)
{
    int* depths = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, count));
    int deepest = 0;

    for (int n = 0; n < count; n++)
    {
        depths[n] = 0;

        for (int p = parents[n]; p >= 0; p = parents[p])
        {
            depths[n]++;
        }

        deepest = SDL_max(deepest, depths[n]);
    }

    int next = 0;

    for (int depth = 0; depth <= deepest; depth++)
    {
        for (int n = 0; n < count; n++)
        {
            if (depths[n] == depth)
            {
                out->node_map[n] = next;
                out->rig->nodes[next].parent = parents[n] >= 0 ? out->node_map[parents[n]] : -1;
                next++;
            }
        }
    }

    SDL_free(depths);
}

static void create_rig(ModelRig* out, int node_count, int joint_count, int clip_count)
{
    SDL_zerop(out);
    out->rig = SDL_calloc(1, sizeof(AnimRig));
    out->rig->node_count = node_count;
    out->rig->nodes = SDL_calloc((size_t)SDL_max(1, node_count), sizeof(AnimNode));
    out->rig->joints = SDL_calloc((size_t)SDL_max(1, joint_count), sizeof(AnimJoint));
    out->rig->clips = SDL_calloc((size_t)SDL_max(1, clip_count), sizeof(AnimClip));
    out->node_map = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, node_count));
    out->mesh_joints = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, node_count));
    out->skin_joints = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, node_count));
    out->mesh_to_model = SDL_calloc((size_t)SDL_max(1, node_count), sizeof(*out->mesh_to_model));

    for (int n = 0; n < node_count; n++)
    {
        out->mesh_joints[n] = -1;
        out->skin_joints[n] = -1;
    }
}

// Whether there's anything to animate, once it's all read ; frees it if not.
static int keep_rig(ModelRig* out, int skinned)
{
    if ((skinned || out->rig->clip_count > 0) && out->rig->joint_count > 0)
    {
        DEBUG_LOG("[model] rig : %d nodes, %d joints, %d clips\n", out->rig->node_count, out->rig->joint_count, out->rig->clip_count);
        return 1;
    }

    model_rig_free_maps(out);
    anim_rig_free(out->rig);
    out->rig = NULL;
    return 0;
}

static float (*rest_matrices(const AnimRig* rig))[12]
{
    float (*matrices)[12] = SDL_malloc(sizeof(*matrices) * (size_t)SDL_max(1, rig->node_count));
    AnimTransform* rest = SDL_malloc(sizeof(AnimTransform) * (size_t)SDL_max(1, rig->node_count));

    for (int n = 0; n < rig->node_count; n++)
    {
        rest[n] = rig->nodes[n].rest;
    }

    anim_rig_matrices(rig, rest, matrices);
    SDL_free(rest);
    return matrices;
}

static int add_joint(AnimRig* rig, int node, const float inverse_bind[12])
{
    AnimJoint* joint = &rig->joints[rig->joint_count];
    joint->node = node;
    SDL_memcpy(joint->inverse_bind, inverse_bind, sizeof(joint->inverse_bind));
    return rig->joint_count++;
}

// --- FBX ----------------------------------------------------------------------------------------------

static void from_ufbx_matrix(const ufbx_matrix* m, float out[12])
{
    // Column vectors, the last one the translation.
    for (int column = 0; column < 4; column++)
    {
        out[column] = (float)m->cols[column].x;
        out[4 + column] = (float)m->cols[column].y;
        out[8 + column] = (float)m->cols[column].z;
    }
}

static void fbx_read_clip(const ufbx_scene* scene, const ufbx_anim_stack* stack, ModelRig* out)
{
    // The file's own rate, so that samples land on its frames.
    float rate = SDL_clamp((float)scene->settings.frames_per_second, 24.0f, MAX_RATE);

    ufbx_bake_opts options = { 0 };
    options.trim_start_time = true;
    options.resample_rate = rate;

    ufbx_error error;
    ufbx_baked_anim* baked = ufbx_bake_anim(scene, stack->anim, &options, &error);

    if (!baked)
    {
        printf("Could not read the animation '%s': %s\n", stack->name.data, error.description.data);
        return;
    }

    // Exporters prefix the clip's name with its object's : "Armature|Walk".
    const char* separator = SDL_strrchr(stack->name.data, '|');
    AnimClipBuilder* builder = anim_clip_begin(out->rig, separator ? separator + 1 : stack->name.data, (float)baked->playback_duration, rate);
    int sample_count = anim_clip_sample_count(builder);
    float* values = SDL_malloc(sizeof(float) * 4 * (size_t)sample_count);

    for (size_t i = 0; i < baked->nodes.count; i++)
    {
        const ufbx_baked_node* source = &baked->nodes.data[i];
        int node = out->node_map[source->typed_id];

        for (int channel = ANIM_TRANSLATION; channel <= ANIM_SCALE; channel++)
        {
            for (int s = 0; s < sample_count; s++)
            {
                double time = baked->playback_time_begin + (double)anim_clip_sample_time(builder, s);

                if (channel == ANIM_ROTATION)
                {
                    ufbx_quat q = ufbx_evaluate_baked_quat(source->rotation_keys, time);
                    values[s * 4 + 0] = (float)q.x;
                    values[s * 4 + 1] = (float)q.y;
                    values[s * 4 + 2] = (float)q.z;
                    values[s * 4 + 3] = (float)q.w;
                }
                else
                {
                    ufbx_vec3 v = ufbx_evaluate_baked_vec3(channel == ANIM_TRANSLATION ? source->translation_keys : source->scale_keys, time);
                    values[s * 3 + 0] = (float)v.x;
                    values[s * 3 + 1] = (float)v.y;
                    values[s * 3 + 2] = (float)v.z;
                }
            }

            anim_clip_add_track(builder, node, (AnimChannel)channel, values);
        }
    }

    SDL_free(values);
    ufbx_free_baked_anim(baked);

    out->rig->clip_count += anim_clip_finish(builder, &out->rig->clips[out->rig->clip_count]);
}

int model_rig_from_fbx(const ufbx_scene* scene, ModelRig* out)
{
    int node_count = (int)scene->nodes.count;
    int joint_count = 0;
    int skinned = 0;

    for (int n = 0; n < node_count; n++)
    {
        const ufbx_mesh* mesh = scene->nodes.data[n]->mesh;

        if (mesh)
        {
            joint_count++;

            if (mesh->skin_deformers.count > 0)
            {
                joint_count += (int)mesh->skin_deformers.data[0]->clusters.count;
                skinned = 1;
            }
        }
    }

    if (!skinned && scene->anim_curves.count == 0)
    {
        return 0;
    }

    if (joint_count > MAX_JOINTS)
    {
        printf("Too many joints (%d) : the model won't be animated.\n", joint_count);
        return 0;
    }

    create_rig(out, node_count, joint_count, (int)scene->anim_stacks.count);
    AnimRig* rig = out->rig;

    int* parents = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, node_count));

    for (int n = 0; n < node_count; n++)
    {
        parents[n] = scene->nodes.data[n]->parent ? (int)scene->nodes.data[n]->parent->typed_id : -1;
    }

    order_nodes(out, parents, node_count);
    SDL_free(parents);

    for (int n = 0; n < node_count; n++)
    {
        const ufbx_node* source = scene->nodes.data[n];
        const ufbx_transform* local = &source->local_transform;
        AnimNode* node = &rig->nodes[out->node_map[n]];
        SDL_strlcpy(node->name, source->name.data, sizeof(node->name));

        for (int c = 0; c < 3; c++)
        {
            node->rest.translation[c] = (float)local->translation.v[c];
            node->rest.scale[c] = (float)local->scale.v[c];
        }

        for (int c = 0; c < 4; c++)
        {
            node->rest.rotation[c] = (float)local->rotation.v[c];
        }
    }

    // Vertices are in the model's space, where their node puts them (geometry_to_world) : back from there.
    for (int n = 0; n < node_count; n++)
    {
        const ufbx_node* source = scene->nodes.data[n];

        if (!source->mesh)
        {
            continue;
        }

        float matrix[12];
        float inverse[12];
        from_ufbx_matrix(&source->node_to_world, matrix);
        anim_matrix_inverse(matrix, inverse);
        out->mesh_joints[n] = add_joint(rig, out->node_map[n], inverse);

        if (source->mesh->skin_deformers.count == 0)
        {
            continue;
        }

        const ufbx_skin_deformer* skin = source->mesh->skin_deformers.data[0];
        from_ufbx_matrix(&source->geometry_to_world, matrix);
        anim_matrix_inverse(matrix, inverse);
        out->skin_joints[n] = rig->joint_count;

        for (size_t c = 0; c < skin->clusters.count; c++)
        {
            const ufbx_skin_cluster* cluster = skin->clusters.data[c];
            float bind[12];
            from_ufbx_matrix(&cluster->geometry_to_bone, bind);
            anim_matrix_multiply(bind, inverse, bind);
            add_joint(rig, out->node_map[cluster->bone_node ? cluster->bone_node->typed_id : source->typed_id], bind);
        }
    }

    for (size_t s = 0; s < scene->anim_stacks.count; s++)
    {
        fbx_read_clip(scene, scene->anim_stacks.data[s], out);
    }

    return keep_rig(out, skinned);
}

// --- glTF ---------------------------------------------------------------------------------------------

static void from_gltf_matrix(const float m[16], float out[12])
{
    for (int row = 0; row < 3; row++)
    {
        for (int column = 0; column < 4; column++)
        {
            out[row * 4 + column] = m[column * 4 + row];
        }
    }
}

// Nodes given as a matrix, which clips can't move : without shear, it's a translation, a rotation and a scale.
static void decompose(const float m[12], AnimTransform* out)
{
    float r[9];

    for (int c = 0; c < 3; c++)
    {
        out->translation[c] = m[c * 4 + 3];
        out->scale[c] = SDL_sqrtf(m[c] * m[c] + m[4 + c] * m[4 + c] + m[8 + c] * m[8 + c]);
    }

    float determinant = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);

    if (determinant < 0.0f)
    {
        out->scale[0] = -out->scale[0];
    }

    for (int row = 0; row < 3; row++)
    {
        for (int c = 0; c < 3; c++)
        {
            r[row * 3 + c] = out->scale[c] != 0.0f ? m[row * 4 + c] / out->scale[c] : (row == c ? 1.0f : 0.0f);
        }
    }

    // The quaternion's largest component first, for precision (Shepperd).
    float* q = out->rotation;
    float trace = r[0] + r[4] + r[8];

    if (trace > 0.0f)
    {
        float s = SDL_sqrtf(trace + 1.0f) * 2.0f;
        q[0] = (r[7] - r[5]) / s;
        q[1] = (r[2] - r[6]) / s;
        q[2] = (r[3] - r[1]) / s;
        q[3] = 0.25f * s;
        return;
    }

    int i = r[4] > r[0] ? 1 : 0;
    i = r[8] > r[i * 4] ? 2 : i;
    int j = (i + 1) % 3;
    int k = (i + 2) % 3;
    float s = SDL_sqrtf(SDL_max(r[i * 4] - r[j * 4] - r[k * 4] + 1.0f, 1e-12f)) * 2.0f;
    q[i] = 0.25f * s;
    q[j] = (r[j * 3 + i] + r[i * 3 + j]) / s;
    q[k] = (r[k * 3 + i] + r[i * 3 + k]) / s;
    q[3] = (r[k * 3 + j] - r[j * 3 + k]) / s;
}

static void interpolate(const cgltf_animation_sampler* sampler, const float* times, const float* keys, int key, int size, float time, float* out)
{
    int cubic = sampler->interpolation == cgltf_interpolation_type_cubic_spline;
    int stride = cubic ? size * 3 : size; // in-tangent, value, out-tangent
    const float* a = &keys[key * stride + (cubic ? size : 0)];
    int last = key + 1 >= (int)sampler->input->count;

    if (last || time <= times[key] || sampler->interpolation == cgltf_interpolation_type_step)
    {
        SDL_memcpy(out, a, sizeof(float) * (size_t)size);
        return;
    }

    const float* b = a + stride;
    float interval = times[key + 1] - times[key];
    float t = interval > 0.0f ? SDL_clamp((time - times[key]) / interval, 0.0f, 1.0f) : 0.0f;

    if (cubic)
    {
        float t2 = t * t;
        float t3 = t2 * t;

        for (int c = 0; c < size; c++)
        {
            out[c] = (2.0f * t3 - 3.0f * t2 + 1.0f) * a[c] + (t3 - 2.0f * t2 + t) * interval * a[size + c] +
                (3.0f * t2 - 2.0f * t3) * b[c] + (t3 - t2) * interval * b[c - size];
        }
    }
    else
    {
        float from = 1.0f - t;
        float to = t;

        if (size == 4)
        {
            float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
            float sign = dot < 0.0f ? -1.0f : 1.0f;
            dot *= sign;

            // Keys may be far apart, here : a real slerp.
            if (dot < 0.9995f)
            {
                float angle = SDL_acosf(dot);
                float sine = SDL_sinf(angle);
                from = SDL_sinf((1.0f - t) * angle) / sine;
                to = SDL_sinf(t * angle) / sine;
            }

            to *= sign;
        }

        for (int c = 0; c < size; c++)
        {
            out[c] = a[c] * from + b[c] * to;
        }
    }

    if (size == 4)
    {
        float length = SDL_sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);

        for (int c = 0; c < 4 && length > 0.0f; c++)
        {
            out[c] /= length;
        }
    }
}

static void gltf_read_clip(const cgltf_data* data, const cgltf_animation* source, int index, ModelRig* out)
{
    float start = FLT_MAX;
    float end = -FLT_MAX;
    float rate = DEFAULT_RATE;

    // The span of its keys, and their rate where they're dense : those of a clip its exporter sampled.
    for (cgltf_size c = 0; c < source->channels_count; c++)
    {
        const cgltf_accessor* times = source->channels[c].sampler->input;

        if (times->count == 0)
        {
            continue;
        }

        float first = 0.0f;
        float last = 0.0f;
        cgltf_accessor_read_float(times, 0, &first, 1);
        cgltf_accessor_read_float(times, times->count - 1, &last, 1);
        start = SDL_min(start, first);
        end = SDL_max(end, last);

        if (last > first && times->count > 2)
        {
            rate = SDL_max(rate, SDL_min((float)(times->count - 1) / (last - first), MAX_RATE));
        }
    }

    if (start > end)
    {
        return;
    }

    char name[ANIM_NAME_SIZE];
    SDL_snprintf(name, sizeof(name), "Animation %d", index);
    AnimClipBuilder* builder = anim_clip_begin(out->rig, source->name && source->name[0] ? source->name : name, end - start, rate);
    int sample_count = anim_clip_sample_count(builder);
    float* values = SDL_malloc(sizeof(float) * 4 * (size_t)sample_count);

    for (cgltf_size c = 0; c < source->channels_count; c++)
    {
        const cgltf_animation_channel* channel = &source->channels[c];
        const cgltf_animation_sampler* sampler = channel->sampler;
        AnimChannel target = channel->target_path == cgltf_animation_path_type_translation ? ANIM_TRANSLATION :
            channel->target_path == cgltf_animation_path_type_rotation ? ANIM_ROTATION : ANIM_SCALE;
        int size = target == ANIM_ROTATION ? 4 : 3;
        size_t values_per_key = sampler->interpolation == cgltf_interpolation_type_cubic_spline ? 3 : 1;

        // Morph targets' weights aren't supported.
        if (!channel->target_node || (channel->target_path != cgltf_animation_path_type_translation &&
            channel->target_path != cgltf_animation_path_type_rotation && channel->target_path != cgltf_animation_path_type_scale) ||
            sampler->input->count == 0 || sampler->output->count < sampler->input->count * values_per_key ||
            cgltf_num_components(sampler->output->type) != (cgltf_size)size)
        {
            continue;
        }

        size_t key_floats = sampler->output->count * (size_t)size;
        float* times = SDL_malloc(sizeof(float) * sampler->input->count);
        float* keys = SDL_malloc(sizeof(float) * key_floats);
        cgltf_accessor_unpack_floats(sampler->input, times, sampler->input->count);
        cgltf_accessor_unpack_floats(sampler->output, keys, key_floats);

        int key = 0;

        for (int s = 0; s < sample_count; s++)
        {
            float time = start + anim_clip_sample_time(builder, s);

            while (key + 1 < (int)sampler->input->count && times[key + 1] <= time)
            {
                key++;
            }

            interpolate(sampler, times, keys, key, size, time, &values[s * size]);
        }

        anim_clip_add_track(builder, out->node_map[channel->target_node - data->nodes], target, values);
        SDL_free(times);
        SDL_free(keys);
    }

    SDL_free(values);
    out->rig->clip_count += anim_clip_finish(builder, &out->rig->clips[out->rig->clip_count]);
}

int model_rig_from_gltf(const cgltf_data* data, ModelRig* out)
{
    int node_count = (int)data->nodes_count;
    int joint_count = 0;
    int skinned = 0;

    for (int n = 0; n < node_count; n++)
    {
        const cgltf_node* node = &data->nodes[n];

        if (node->mesh)
        {
            joint_count += 1 + (node->skin ? (int)node->skin->joints_count : 0);
            skinned |= node->skin && node->skin->joints_count > 0;
        }
    }

    if (!skinned && data->animations_count == 0)
    {
        return 0;
    }

    if (joint_count > MAX_JOINTS)
    {
        printf("Too many joints (%d) : the model won't be animated.\n", joint_count);
        return 0;
    }

    create_rig(out, node_count, joint_count, (int)data->animations_count);
    AnimRig* rig = out->rig;

    int* parents = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, node_count));

    for (int n = 0; n < node_count; n++)
    {
        parents[n] = data->nodes[n].parent ? (int)(data->nodes[n].parent - data->nodes) : -1;
    }

    order_nodes(out, parents, node_count);
    SDL_free(parents);

    for (int n = 0; n < node_count; n++)
    {
        AnimNode* node = &rig->nodes[out->node_map[n]];
        float local[16];
        float matrix[12];

        SDL_strlcpy(node->name, data->nodes[n].name ? data->nodes[n].name : "", sizeof(node->name));

        if (data->nodes[n].has_matrix)
        {
            cgltf_node_transform_local(&data->nodes[n], local);
            from_gltf_matrix(local, matrix);
            decompose(matrix, &node->rest);
            continue;
        }

        SDL_memcpy(node->rest.translation, data->nodes[n].translation, sizeof(node->rest.translation));
        SDL_memcpy(node->rest.rotation, data->nodes[n].rotation, sizeof(node->rest.rotation));
        SDL_memcpy(node->rest.scale, data->nodes[n].scale, sizeof(node->rest.scale));
    }

    float (*rest)[12] = rest_matrices(rig);

    for (int n = 0; n < node_count; n++)
    {
        const cgltf_node* source = &data->nodes[n];

        if (!source->mesh)
        {
            continue;
        }

        const cgltf_skin* skin = source->skin && source->skin->joints_count > 0 ? source->skin : NULL;
        int node = out->node_map[n];
        float inverse[12];
        anim_matrix_inverse(rest[node], inverse);

        if (!skin)
        {
            out->mesh_joints[n] = add_joint(rig, node, inverse);
            continue;
        }

        // A skinned mesh isn't where its node is, but where its joints take it. Its vertices are kept as they
        // were bound, in the model's space : where the first joint's bind pose puts them.
        for (cgltf_size j = 0; j < skin->joints_count; j++)
        {
            int joint_node = out->node_map[skin->joints[j] - data->nodes];
            float bind[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };

            if (skin->inverse_bind_matrices)
            {
                float columns[16];
                cgltf_accessor_read_float(skin->inverse_bind_matrices, j, columns, 16);
                from_gltf_matrix(columns, bind);
            }

            if (j == 0)
            {
                float* to_model = out->mesh_to_model[n];
                anim_matrix_multiply(rest[joint_node], bind, to_model);

                if (!anim_matrix_inverse(to_model, inverse))
                {
                    SDL_memcpy(to_model, inverse, sizeof(inverse)); // the identity
                }

                // What no joint holds stays with the first one.
                anim_matrix_multiply(bind, inverse, bind);
                out->mesh_joints[n] = add_joint(rig, joint_node, bind);
                out->skin_joints[n] = rig->joint_count;
                add_joint(rig, joint_node, bind);
                continue;
            }

            anim_matrix_multiply(bind, inverse, bind);
            add_joint(rig, joint_node, bind);
        }
    }

    SDL_free(rest);

    for (cgltf_size a = 0; a < data->animations_count; a++)
    {
        gltf_read_clip(data, &data->animations[a], (int)a, out);
    }

    return keep_rig(out, skinned);
}
