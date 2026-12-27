// Animated meshes : their vertices deformed by their joints, on the GPU (skinning.slang) or on every core of
// the CPU, into a buffer that every pass reads in place of the mesh's own. An object's instance only says
// where (R3Instance::geometry and textures2), so nothing else in the renderer knows the difference, GPU-driven
// culling included : indices are the mesh's.
//
// An object is skinned once per render, however many submeshes it's drawn in : they share its Render3DSkin.

#include "renderer/render3d/render3d_internal.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "jobs/jobs.h"

#define SKIN_GROUP_SIZE 64      // numthreads of r3SkinCs
#define MAX_GROUPS 65535        // per dispatch, on every API
#define VERTICES_PER_JOB 1024
#define MAX_VERTICES (512 * 1024 * 1024 / (int)sizeof(MeshVertex)) // Direct3D 12's largest raw view

SDL_COMPILE_TIME_ASSERT(mesh_vertex_size, sizeof(MeshVertex) == 64);
SDL_COMPILE_TIME_ASSERT(vertex_skin_size, sizeof(VertexSkin) == 16);

typedef struct
{
    const Render3DSkin* skin;
    Mesh* mesh;
    int first_vertex;        // in the output : the previous ones' vertices
    uint32_t joints_offset;  // GPU : in the frame's buffer
} SkinnedObject;

static GpuPipeline* skin_pipeline;
static int output_capacity;  // vertices : what's below is grown as needed
static GpuBuffer* output;    // on the GPU : MeshVertex
static GpuBuffer* cpu_outputs[GPU_MAX_FRAMES_IN_FLIGHT]; // on the CPU : the GPU may still be reading the last one
static MeshVertex* cpu_mapped[GPU_MAX_FRAMES_IN_FLIGHT];
static int cpu_slot;

static SkinnedObject objects[R3_MAX_DRAWS];
static int object_count;
static int on_gpu;           // this frame's, to be dispatched
static int warned;

int r3_skinning_create(void)
{
    if (!gpu_driven_supported())
    {
        return 1; // no compute shaders : the CPU does it
    }

    skin_pipeline = gpu_create_compute_pipeline("r3_skin_cs");
    return skin_pipeline != NULL;
}

static void release_outputs(void)
{
    gpu_destroy_buffer(output);
    output = NULL;

    for (int i = 0; i < GPU_MAX_FRAMES_IN_FLIGHT; i++)
    {
        gpu_destroy_buffer(cpu_outputs[i]);
        cpu_outputs[i] = NULL;
    }

    output_capacity = 0;
}

void r3_skinning_destroy(void)
{
    if (skin_pipeline)
    {
        gpu_destroy_pipeline(skin_pipeline);
        skin_pipeline = NULL;
    }

    release_outputs();
    warned = 0;
}

int r3_skinning_gpu_available(void)
{
    return skin_pipeline != NULL;
}

// --- On the CPU ---------------------------------------------------------------------------------------

static void normalize3(float v[3])
{
    float length = SDL_sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    float scale = 1.0f / SDL_max(length, 1e-20f);
    v[0] *= scale;
    v[1] *= scale;
    v[2] *= scale;
}

// The same as r3SkinCs, step by step.
static void skin_vertices(const Render3DSkin* skin, int first, int last, MeshVertex* out)
{
    for (int i = first; i < last; i++)
    {
        const VertexSkin* influences = &skin->skins[i];
        const float* joint = &skin->joints[influences->joints[0] * 12];
        float weight = (float)influences->weights[0] * (1.0f / 65535.0f);
        float m[12];

        for (int e = 0; e < 12; e++)
        {
            m[e] = joint[e] * weight;
        }

        // Sorted, the strongest first (model_pack_skin()) : none after the first empty one.
        for (int k = 1; k < 4 && influences->weights[k] != 0; k++)
        {
            joint = &skin->joints[influences->joints[k] * 12];
            weight = (float)influences->weights[k] * (1.0f / 65535.0f);

            for (int e = 0; e < 12; e++)
            {
                m[e] += joint[e] * weight;
            }
        }

        MeshVertex v = skin->vertices[i];
        const float p[3] = { v.x, v.y, v.z };
        const float n[3] = { v.nx, v.ny, v.nz };
        const float t[3] = { v.tx, v.ty, v.tz };

        v.x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
        v.y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
        v.z = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];

        const float cofactors[9] = {
            m[5] * m[10] - m[6] * m[9], m[6] * m[8] - m[4] * m[10], m[4] * m[9] - m[5] * m[8],
            m[9] * m[2] - m[10] * m[1], m[10] * m[0] - m[8] * m[2], m[8] * m[1] - m[9] * m[0],
            m[1] * m[6] - m[2] * m[5], m[2] * m[4] - m[0] * m[6], m[0] * m[5] - m[1] * m[4]
        };

        float mirror = m[0] * cofactors[0] + m[1] * cofactors[1] + m[2] * cofactors[2] < 0.0f ? -1.0f : 1.0f;
        float normal[3];
        float tangent[3];

        for (int row = 0; row < 3; row++)
        {
            normal[row] = cofactors[row * 3] * n[0] + cofactors[row * 3 + 1] * n[1] + cofactors[row * 3 + 2] * n[2];
            tangent[row] = m[row * 4] * t[0] + m[row * 4 + 1] * t[1] + m[row * 4 + 2] * t[2];
        }

        normalize3(normal);
        normalize3(tangent);

        v.nx = normal[0] * mirror;
        v.ny = normal[1] * mirror;
        v.nz = normal[2] * mirror;
        v.tx = tangent[0];
        v.ty = tangent[1];
        v.tz = tangent[2];
        v.tw *= mirror;

        out[i - first] = v; // written whole, in order : write-combined memory
    }
}

// [begin, end[ : vertices of every object, one after the other. Big meshes are split between threads, small
// ones share one.
static void skin_job(void* context, int begin, int end)
{
    MeshVertex* out = context;
    int low = 0;
    int high = object_count - 1;

    while (low < high) // the last object starting at or before `begin`
    {
        int middle = (low + high + 1) / 2;

        if (objects[middle].first_vertex <= begin)
        {
            low = middle;
        }
        else
        {
            high = middle - 1;
        }
    }

    for (int o = low; begin < end; o++)
    {
        const SkinnedObject* object = &objects[o];
        int stop = SDL_min(end, object->first_vertex + object->skin->vertex_count);
        skin_vertices(object->skin, begin - object->first_vertex, stop - object->first_vertex, &out[begin]);
        begin = stop;
    }
}

// --- Per frame ----------------------------------------------------------------------------------------

// Room for this many vertices, where the GPU or the CPU writes them : only one of the two is kept.
static int ensure_output(int vertex_count, int gpu)
{
    if (vertex_count <= output_capacity && (gpu ? output != NULL : cpu_outputs[0] != NULL))
    {
        return 1;
    }

    wait_renderer_idle();
    release_outputs();

    // Some margin : objects come one by one.
    int capacity = SDL_min(vertex_count + vertex_count / 2, MAX_VERTICES);
    size_t size = (size_t)capacity * sizeof(MeshVertex);

    if (gpu)
    {
        output = gpu_create_storage_buffer(size);

        if (!output)
        {
            return 0;
        }
    }
    else
    {
        for (int i = 0; i < GPU_MAX_FRAMES_IN_FLIGHT; i++)
        {
            cpu_outputs[i] = gpu_create_dynamic_buffer(size, (void**)&cpu_mapped[i]);

            if (!cpu_outputs[i])
            {
                release_outputs();
                return 0;
            }
        }
    }

    output_capacity = capacity;
    return 1;
}

// The draws' skins, each once. Returns their vertices, and tells which object each draw is (-1 : static, or
// one too many).
static int collect(int* draw_objects)
{
    int vertex_count = 0;
    object_count = 0;

    for (int i = 0; i < r3.draw_count; i++)
    {
        const Render3DSkin* skin = r3.draws[i].skin;
        draw_objects[i] = -1;

        if (!skin)
        {
            continue;
        }

        // An object's submeshes come one after the other.
        if (object_count > 0 && objects[object_count - 1].skin == skin && objects[object_count - 1].mesh == r3.draws[i].mesh)
        {
            draw_objects[i] = object_count - 1;
            continue;
        }

        if (skin->vertex_count > MAX_VERTICES - vertex_count)
        {
            if (!warned)
            {
                printf("Too many animated vertices for a frame : some objects stay in their bind pose.\n");
                warned = 1;
            }

            continue;
        }

        SkinnedObject* object = &objects[object_count];
        object->skin = skin;
        object->mesh = r3.draws[i].mesh;
        object->first_vertex = vertex_count;
        vertex_count += skin->vertex_count;
        draw_objects[i] = object_count++;
    }

    return vertex_count;
}

static int prepare_gpu(void)
{
    for (int o = 0; o < object_count; o++)
    {
        size_t size = sizeof(float) * 12 * (size_t)objects[o].skin->joint_count;
        GpuFrameAllocation memory = gpu_frame_alloc(size);

        if (!memory.mapped)
        {
            return 0;
        }

        SDL_memcpy(memory.mapped, objects[o].skin->joints, size);
        objects[o].joints_offset = memory.offset;
    }

    return 1;
}

void r3_skinning_prepare(Render3DStats* stats)
{
    static int draw_objects[R3_MAX_DRAWS];
    int gpu = skin_pipeline && r3.quality.skinning != RENDER3D_SKINNING_CPU;

    for (int i = 0; i < r3.draw_count && gpu; i++)
    {
        gpu = !r3.draws[i].skin || r3.draws[i].skin->skins_buffer;
    }

    on_gpu = 0;
    int vertex_count = collect(draw_objects);

    if (vertex_count == 0)
    {
        return;
    }

    uint32_t buffer = 0;
    Uint64 start = SDL_GetPerformanceCounter();

    if (!ensure_output(vertex_count, gpu) || (gpu && !prepare_gpu()))
    {
        if (!warned)
        {
            printf("Out of memory for the animated meshes : they stay in their bind pose.\n");
            warned = 1;
        }

        return;
    }

    if (gpu)
    {
        buffer = gpu_buffer_index(output);
        on_gpu = 1;
    }
    else
    {
        cpu_slot = (cpu_slot + 1) % GPU_MAX_FRAMES_IN_FLIGHT;
        jobs_parallel_for(vertex_count, VERTICES_PER_JOB, skin_job, cpu_mapped[cpu_slot]);
        buffer = gpu_buffer_index(cpu_outputs[cpu_slot]);
    }

    for (int i = 0; i < r3.draw_count; i++)
    {
        if (draw_objects[i] >= 0)
        {
            r3.instances[i].geometry[0] = buffer;
            r3.instances[i].textures2[1] = (uint32_t)objects[draw_objects[i]].first_vertex * (uint32_t)sizeof(MeshVertex);
        }
    }

    stats->skinned_objects = object_count;
    stats->skinned_vertices = vertex_count;
    stats->skinned_on_gpu = gpu;
    stats->skinning_cpu_ms = (float)((double)(SDL_GetPerformanceCounter() - start) * 1000.0 / (double)SDL_GetPerformanceFrequency());
}

static float as_float(uint32_t value)
{
    float result;
    SDL_memcpy(&result, &value, sizeof(result)); // read back with asuint()
    return result;
}

void r3_skinning_dispatch(const R3PassConstants* frame_constants)
{
    if (!on_gpu)
    {
        return;
    }

    R3PassConstants constants;
    SDL_zero(constants);
    SDL_memcpy(constants.ids, frame_constants->ids, sizeof(constants.ids));
    constants.params[1] = as_float(gpu_storage_index(output));

    // Every object writes its own vertices : nothing to wait for in between.
    gpu_buffer_barrier(output, GPU_BUFFER_COMPUTE_WRITE);

    for (int o = 0; o < object_count; o++)
    {
        const SkinnedObject* object = &objects[o];
        constants.inputs[0] = gpu_mesh_vertices_index(object->mesh);
        constants.inputs[1] = gpu_buffer_index(object->skin->skins_buffer);
        constants.inputs[2] = object->joints_offset;
        constants.params[0] = as_float((uint32_t)object->skin->vertex_count);
        constants.params[2] = as_float((uint32_t)object->first_vertex * (uint32_t)sizeof(MeshVertex));

        for (int first = 0; first < object->skin->vertex_count; first += MAX_GROUPS * SKIN_GROUP_SIZE)
        {
            int groups = (object->skin->vertex_count - first + SKIN_GROUP_SIZE - 1) / SKIN_GROUP_SIZE;
            constants.inputs[3] = (uint32_t)first;
            gpu_dispatch(skin_pipeline, &constants, sizeof(constants), SDL_min(groups, MAX_GROUPS), 1);
        }
    }

    gpu_buffer_barrier(output, GPU_BUFFER_SHADER_READ);
}
