// What every shader of the 3D renderers (renderer/render3d) shares, Forward+ and Deferred+ alike : the
// bindless tables (see renderer/gpu.h), the per-frame and per-object data, vertex fetching, and the
// whole lighting model, so both pipelines shade a surface identically.
//
// Lighting is physically based (GGX, split-sum image-based lighting, as in The Forge's PBR samples) ;
// the outdoors treatment comes from Inigo Quilez's articles : sun / sky / bounce light rig, analytic
// height fog with sun in-scattering.
//
// Matrices are float4 ROWS applied with explicit dot products.

#ifndef RENDER3D_COMMON_SLANG
#define RENDER3D_COMMON_SLANG

#ifdef PIRENEUS_METAL
// Metal (metal_renderer.m) : each table is an argument buffer of its own, filled by the CPU with the
// resources' gpuResourceID / gpuAddress (Metal 3 bindless). Slang only lays an unbounded array out in an
// argument buffer inside a ParameterBlock, hence one block per table ; and the Metal compiler refuses
// unsized arrays there, hence a fixed capacity (METAL_BINDLESS_CAPACITY in metal_renderer.m). Bound at
// buffer indices 0, 1 and 2, the push constants at 3 (Slang assigns them in declaration order).
#define METAL_BINDLESS_CAPACITY 65536
struct MetalTextureTable { Texture2D<float4> table[METAL_BINDLESS_CAPACITY]; };
struct MetalBufferTable { ByteAddressBuffer table[METAL_BINDLESS_CAPACITY]; };
struct MetalTextureMsTable { Texture2DMS<float4> table[METAL_BINDLESS_CAPACITY]; };
ParameterBlock<MetalTextureTable> g_metal_textures;
ParameterBlock<MetalBufferTable> g_metal_buffers;
ParameterBlock<MetalTextureMsTable> g_metal_textures_ms;
#define g_textures g_metal_textures.table
#define g_buffers g_metal_buffers.table
#define g_textures_ms g_metal_textures_ms.table
// Any index into an argument buffer may diverge in Metal : there's nothing to mark.
#define NonUniformResourceIndex(index) (index)
#else
[[vk::binding(0, 0)]] Texture2D<float4> g_textures[] : register(t0, space1);
[[vk::binding(1, 0)]] ByteAddressBuffer g_buffers[] : register(t0, space2);
[[vk::binding(7, 0)]] Texture2DMS<float4> g_textures_ms[] : register(t0, space4); // multisampled targets
#endif
// Separate variables, not an array : D3D12's static samplers can't back a shader array.
[[vk::binding(2, 0)]] SamplerState g_sampler_point : register(s0, space1);
[[vk::binding(3, 0)]] SamplerState g_sampler_linear : register(s1, space1);
[[vk::binding(4, 0)]] SamplerState g_sampler_anisotropic : register(s2, space1);
[[vk::binding(5, 0)]] SamplerState g_sampler_panorama : register(s3, space1);

// A sample of a multisampled texture of the table. Metal's texture2d_ms::read() only takes unsigned
// coordinates, and Slang's Metal output passes Load()'s signed ones as they are : spelled out there.
#ifdef PIRENEUS_METAL
float4 metal_texture_ms_read(Texture2DMS<float4> texture, uint2 pixel, uint s)
{
    __intrinsic_asm "$0.read($1, $2)";
}
#endif

float4 texture_ms_load(uint texture, int2 pixel, int s)
{
#ifdef PIRENEUS_METAL
    return metal_texture_ms_read(g_textures_ms[texture], uint2(pixel), uint(s));
#else
    return g_textures_ms[texture].Load(pixel, s);
#endif
}

static const float PI = 3.14159265359;
static const uint NO_TEXTURE = 0xFFFFFFFFu;

[vk::push_constant]
cbuffer Push
{
    uint4 ids;      // x : frame buffer ; y : frame data offset ; z : instances offset ; w : draw index, and CROWD_DRAW
    uint4 inputs;   // the pass's textures
    float4 params;
    float4 params2;
};

// Which object a vertex belongs to. Drawn from the CPU : ids.w. Drawn indirectly (GpuIndirectDraw in gpu.h) :
// ids.w is 0 and the index comes as the first instance, which SV_VulkanInstanceID includes. HLSL's
// SV_InstanceID leaves it out : Direct3D 12 feeds a vertex attribute that counts the instances instead.
// Vertex shaders pass it on to the pixel shaders, which can't compute it.
#ifdef PIRENEUS_HLSL
#define SV_DrawInstance DRAW_INSTANCE
#else
#define SV_DrawInstance SV_VulkanInstanceID
#endif

//
// A crowd (render3d_crowd.c) : all of its members are instances of a single draw. Above the draw's own bits, this is which
// one : its place in the list that this pass draws.
static const uint CROWD_DRAW = 0x80000000u;
static const uint DRAW_BITS = 12u;
static const uint DRAW_MASK = (1u << DRAW_BITS) - 1u;

uint draw_index(uint instance)
{
    return (ids.w & CROWD_DRAW) != 0u ? (ids.w & DRAW_MASK) | (instance << DRAW_BITS) : ids.w + instance;
}

// Mirrors Render3DFrame in render3d_internal.h, field for field.
struct Frame
{
    float4 view_projection[4];
    float4 inverse_view_projection[4];
    float4 view[4];
    float4 inverse_projection[4];
    float4 camera_position;       // w : time
    float4 sun_direction;         // xyz : toward the sun ; w : tangent of its angular radius
    float4 sun_color;             // rgb : irradiance at normal incidence ; w : radiance of the visible disk
    float4 sh[9];                 // irradiance / PI, as spherical harmonics
    float4 environment;           // x : intensity ; y : prefiltered mips ; z : bounce light ; w : unused
    uint4 environment_textures;   // x : panorama ; y : prefiltered ; z : BRDF LUT ; w : ambient occlusion
    float4 fog_inscatter;         // rgb : color ; w : density
    float4 fog_sun;               // rgb : color toward the sun ; w : height falloff
    float4 fog_params;            // x : base height ; y : sun power
    float4 shadow_view_projection[16];
    float4 cascade_far;
    uint4 shadow_textures;
    float4 shadow_texel_world;    // world size of a texel, per cascade
    float4 shadow_depth_range;    // world depth covered by [0, 1], per cascade
    float4 shadow_params;         // x : normal offset (texels) ; y : samples ; z : cascades ; w : softness
    float4 resolution;            // xy ; zw : 1 / xy
    float4 cluster_params;        // x, y : clusters per pixel across, down ; z, w : depth slice = log(depth) * z + w
    uint4 cluster_grid;           // x, y, z : clusters across, down, deep ; w : light count
    uint4 light_data;             // offsets in g_buffers[ids.x] : x lights ; y clusters ; z light indices ; w shadow tiles
    uint4 local_shadows;          // x : the atlas ; y : filter taps
    float4 reprojection[4];       // this frame's unjittered NDC and depth -> the previous frame's clip space
    float4 jitter;                // xy : this frame's sub-pixel offset, in NDC ; z : frame number
    float4 clouds;                // x : coverage (0 = none) ; y : density ; z : altitude ; w : 1 / scale
    float4 clouds_motion;         // xy : where their noise is drawn, the wind included, in its units ; z : how dark their shadows are
    float4 volumetrics;           // x : 1 if the volumetric pass replaces the analytic fog ; y : anisotropy ; z : intensity
    float4 probe_origin;          // xyz : the probe volume's corner ; w : its root cells' size (0 : no volume)
    uint4 probe_grid;             // xyz : root cells across X, Y, Z ; w : its buffer
    uint4 probe_layout;           // x : densities ; offsets in that buffer : y children, z probes ; w : 1 if
                                  // they hold the sun's static shadows (bake_sun_shadows()), then not in the cascades
    uint4 reflection_probes;      // x : how many ; y : their offset in g_buffers[ids.x]
    float4 gi_origin;             // realtime GI : xyz the probe grid's corner ; w its spacing (0 : off)
    uint4 gi_grid;                // xyz : probes across X, Y, Z ; w : rays per probe
    uint4 gi_textures;            // the probes : red, green, blue coefficients, state
    float4 probe_params;          // meters, where the volume is looked up : x along the normal, y toward the eye ;
                                  // z : 1 if the sky changed since it was baked
    float4 probe_sky[9];          // that change : the current sky's spherical harmonics minus the baked one's
};

// Mirrors Render3DInstance in render3d_internal.h.
struct Instance
{
    float4 model[3];
    float4 normal_matrix[3];
    uint4 geometry;      // x : vertices ; y : indices ; z : first index ; w : flags (1 = alpha masked, 2 = no vertex colors,
                         // 4 = normal Y down, 8 = a terrain : its vertex colors are its layers' weights, 16 = an impostor :
                         // see impostor_common.slang for its fields, 32 and bits 8 to 15 : see faded_out(),
                         // 128 = a crowd : see place_member())
    float4 base_color;
    float4 emissive;     // w : metallic
    float4 surface;      // x : roughness ; y : normal scale ; z : occlusion strength ; w : alpha cutoff
    uint4 textures;      // x : base color ; y : normal ; z : metallic-roughness ; w : emissive
    uint4 textures2;     // x : occlusion ; not textures : y where its vertices start in their buffer (bytes) ;
                         // z a terrain's layers (TerrainLayer), a buffer ; an impostor's : z its views, w its light
    float4 uv_transform; // xy : scale ; zw : offset
    uint4 lightmap;      // x : its UVs (a float2 per vertex) ; y : its texture ; z : 0 if it has none, 1 : bilinear,
                         // 2 : bicubic, from 3 : bicubic within its charts, whose rectangles are in the buffer z - 3 ;
                         // w : 1 if its alpha shadows it from the sun (the frame's probe_layout.w says whether that's in use)
    float4 lightmap_transform; // xy : scale ; zw : offset, into its page
};

static const uint INSTANCE_SIZE = 240u;

// A vertex's lightmap UV, in the object's page.
float2 load_lightmap_uv(Instance instance, uint index)
{
    float2 uv = asfloat(g_buffers[NonUniformResourceIndex(instance.lightmap.x)].Load2(index * 8u));
    return uv * instance.lightmap_transform.xy + instance.lightmap_transform.zw;
}

static const uint CROWD_FLAG = 128u;

// The texels its triangles may read, the same for all three vertices : the first and the last one, each x | y << 16.
uint2 load_lightmap_rect(Instance instance, uint index)
{
    if (instance.lightmap.z < 3u)
    {
        return uint2(0u, 0xFFFFFFFFu);
    }

    uint2 rect = g_buffers[NonUniformResourceIndex(instance.lightmap.z - 3u)].Load2(index * 8u);

    // A crowd's are from the corner of each member's own.
    if ((instance.geometry.w & CROWD_FLAG) != 0u)
    {
        uint2 corner = uint2(round(instance.lightmap_transform.zw / instance.lightmap_transform.xy));
        rect += corner.x | corner.y << 16;
    }

    return rect;
}

// Bilinear filtering is creased along the texels' centers, which draws their grid all over soft shadows. A cubic
// B-spline isn't : 16 texels weighted smoothly, read in 4 bilinear ones (Sigg and Hadwiger, "Fast Third-Order
// Texture Filtering", GPU Gems 2). The bake sharpens its lightmaps by what this blurs.
float4 sample_lightmap(Instance instance, float2 uv, uint2 rect)
{
    Texture2D<float4> page = g_textures[NonUniformResourceIndex(instance.lightmap.y)];

    if (instance.lightmap.z == 1u)
    {
        return page.SampleLevel(g_sampler_linear, uv, 0.0);
    }

    uint width, height;
    page.GetDimensions(width, height);
    float2 size = float2(float(width), float(height));
    float2 p = uv * size - 0.5;
    float2 texel = floor(p);
    float2 f = p - texel;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    // The weights of the four texels across, two by two : where between each pair to read, and how much it counts.
    float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
    float2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
    float2 w3 = f3 / 6.0;
    float2 low_weight = w0 + w1;
    float2 high_weight = 1.0 - low_weight;
    float2 first = float2(float(rect.x & 0xFFFFu), float(rect.x >> 16));
    float2 last = float2(float(rect.y & 0xFFFFu), float(rect.y >> 16));
    float2 low = (clamp(texel - 1.0 + w1 / low_weight, first, last) + 0.5) / size;
    float2 high = (clamp(texel + 1.0 + w3 / high_weight, first, last) + 0.5) / size;

    return (page.SampleLevel(g_sampler_linear, low, 0.0) * low_weight.x + page.SampleLevel(g_sampler_linear, float2(high.x, low.y), 0.0) * high_weight.x) * low_weight.y +
        (page.SampleLevel(g_sampler_linear, float2(low.x, high.y), 0.0) * low_weight.x + page.SampleLevel(g_sampler_linear, high, 0.0) * high_weight.x) * high_weight.y;
}

Frame load_frame()
{
    return g_buffers[ids.x].Load<Frame>(ids.y);
}

// Where Frame.shadow_view_projection starts in the frame's buffer (render3d.c checks it against R3Frame).
static const uint FRAME_SHADOW_MATRICES_OFFSET = 528u;

// Row `row` of the sun's shadow matrices (four rows per cascade), read straight from the frame's buffer.
// Indexing the array of a loaded Frame with a value only known at run time makes Metal's compiler copy the
// whole Frame (about 1.5 KB) to memory first, for every vertex or pixel : the sun's shadow passes took
// 180 ms a frame on the Bistro (Apple M1), against 5 ms for the whole visibility buffer.
float4 frame_shadow_row(uint row)
{
    return asfloat(g_buffers[ids.x].Load4(ids.y + FRAME_SHADOW_MATRICES_OFFSET + row * 16u));
}

// Frame.camera_position, alone (render3d.c checks where it is).
static const uint FRAME_CAMERA_OFFSET = 256u;

static const uint IMPOSTOR_FLAG = 16u;
static const uint FADE_SECOND_FLAG = 32u;
static const uint CROWD_MEMBER_SIZE = 24u; // Render3DCrowdLight's too

float crowd_rotation(uint bits)
{
    return float(int(bits << 16) >> 16) / 32767.0;
}

// Not f16tof32() : to SPIR-V, Slang turns it into 16-bit types, hence the Int16 and Float16 capabilities, whose
// device features not every GPU has. This one is a plain instruction, that Vulkan always has.
float4 unpack_halves(uint2 packed)
{
    return float4(unpackHalf2x16ToFloat(packed.x), unpackHalf2x16ToFloat(packed.y));
}

// Makes a crowd's instance that of one of its members (Render3DCrowdMember) : where it is, and how much it has faded at that
// distance. In a crowd's instance, lightmap.x is the members' buffer ; y the list that the camera sees, in the frame's
// buffer : params2.x is the pass's own, if it has one. lightmap_transform : from where to where it appears, then leaves ;
// what's twice as large does twice as far. lightmap.z : the members' lights (Render3DCrowdLight), a buffer, plus one ; w, those
// lightmaps' size, whether they're bicubic (bit 16) and whether their alpha counts (17). A mesh's textures2.z and w : its UVs
// and its rectangles in them.
//
// An impostor's light comes out in lightmap_transform for what faces up, and in normal_matrix's w for what faces down.
void place_member(inout Instance instance, uint place)
{
    uint list = asuint(params2.x) != 0u ? asuint(params2.x) : instance.lightmap.y;
    uint member = g_buffers[NonUniformResourceIndex(ids.x)].Load(list + place * 4u) * CROWD_MEMBER_SIZE;
    float4 placed = asfloat(g_buffers[NonUniformResourceIndex(instance.lightmap.x)].Load4(member));
    uint2 bits = g_buffers[NonUniformResourceIndex(instance.lightmap.x)].Load2(member + 16u);
    float4 q = normalize(float4(crowd_rotation(bits.x), crowd_rotation(bits.x >> 16), crowd_rotation(bits.y), crowd_rotation(bits.y >> 16)));

    float3 x = float3(1.0 - 2.0 * (q.y * q.y + q.z * q.z), 2.0 * (q.x * q.y + q.z * q.w), 2.0 * (q.x * q.z - q.y * q.w));
    float3 y = float3(2.0 * (q.x * q.y - q.z * q.w), 1.0 - 2.0 * (q.x * q.x + q.z * q.z), 2.0 * (q.y * q.z + q.x * q.w));
    float3 z = float3(2.0 * (q.x * q.z + q.y * q.w), 2.0 * (q.y * q.z - q.x * q.w), 1.0 - 2.0 * (q.x * q.x + q.y * q.y));
    float3 world;

    for (int row = 0; row < 3; row++)
    {
        float4 m = instance.model[row];
        float3 n = instance.normal_matrix[row].xyz;
        world[row] = dot(m.xyz, placed.xyz) + m.w;
        instance.model[row] = float4(float3(dot(m.xyz, x), dot(m.xyz, y), dot(m.xyz, z)) * placed.w, world[row]);
        instance.normal_matrix[row] = float4(dot(n, x), dot(n, y), dot(n, z), 0.0);
    }

    float3 eye = asfloat(g_buffers[NonUniformResourceIndex(ids.x)].Load3(ids.y + FRAME_CAMERA_OFFSET));
    float away = distance(world, eye) / placed.w;
    float4 range = instance.lightmap_transform;
    bool appearing = away < range.y;
    float2 from = appearing ? range.xy : range.zw;
    float fade = saturate((away - from.x) / (from.y - from.x)) * 255.0;

    // Never nothing : that would be a whole one.
    instance.geometry.w |= appearing ? (uint(max(fade, 1.0)) << 8) | FADE_SECOND_FLAG : uint(fade) << 8;
    uint lights = instance.lightmap.z;
    uint format = instance.lightmap.w;
    instance.lightmap = uint4(0u, 0u, 0u, 0u);
    instance.textures2.y = 0u;

    if (lights == 0u)
    {
        return;
    }

    uint4 light = g_buffers[NonUniformResourceIndex(lights - 1u)].Load4(member);
    uint counts = (format >> 17) & 1u;

    if (light.x == 0u)
    {
        return;
    }

    if ((instance.geometry.w & IMPOSTOR_FLAG) != 0u)
    {
        float4 down = unpack_halves(g_buffers[NonUniformResourceIndex(lights - 1u)].Load2(member + 16u));
        instance.lightmap = uint4(0u, light.x - 1u, 1u, counts);
        instance.lightmap_transform = unpack_halves(light.zw);
        instance.normal_matrix[0].w = down.x;
        instance.normal_matrix[1].w = down.y;
        instance.normal_matrix[2].w = down.z;
        return;
    }

    float scale = 1.0 / float(format & 0xFFFFu);
    instance.lightmap = uint4(instance.textures2.z, light.x - 1u, (format & 0x10000u) != 0u ? instance.textures2.w + 3u : 1u, counts);
    instance.lightmap_transform = float4(scale, scale, float2(float(light.y & 0xFFFFu), float(light.y >> 16)) * scale);
}

Instance load_instance_alone(uint draw)
{
    return g_buffers[NonUniformResourceIndex(ids.x)].Load<Instance>(ids.z + draw * INSTANCE_SIZE);
}

// `index` : draw_index()'s.
Instance load_instance(uint index)
{
    Instance instance = load_instance_alone(index & DRAW_MASK);

    if ((instance.geometry.w & CROWD_FLAG) != 0u)
    {
        place_member(instance, index >> DRAW_BITS);
    }

    return instance;
}

float4 mul_rows(float4 m[4], float4 v)
{
    return float4(dot(m[0], v), dot(m[1], v), dot(m[2], v), dot(m[3], v));
}

float3 to_world(Instance instance, float3 p)
{
    float4 v = float4(p, 1.0);
    return float3(dot(instance.model[0], v), dot(instance.model[1], v), dot(instance.model[2], v));
}

float3 normal_to_world(Instance instance, float3 n)
{
    return normalize(float3(dot(instance.normal_matrix[0].xyz, n), dot(instance.normal_matrix[1].xyz, n), dot(instance.normal_matrix[2].xyz, n)));
}

struct VertexData
{
    float3 position;
    float3 normal;
    float4 color;
    float2 uv;
    float4 tangent;
};

// A MeshVertex (renderer.h) : 64 bytes. The mesh's own, or for an animated object, those deformed for this
// frame (render3d_skinning.c) : a part of a buffer they all share.
VertexData load_vertex(Instance instance, uint index)
{
    uint buffer = instance.geometry.x;
    uint base = instance.textures2.y + index * 64u;
    float4 a = asfloat(g_buffers[NonUniformResourceIndex(buffer)].Load4(base));
    float4 b = asfloat(g_buffers[NonUniformResourceIndex(buffer)].Load4(base + 16u));
    float4 c = asfloat(g_buffers[NonUniformResourceIndex(buffer)].Load4(base + 32u));
    float4 d = asfloat(g_buffers[NonUniformResourceIndex(buffer)].Load4(base + 48u));

    VertexData vertex;
    vertex.position = a.xyz;
    vertex.normal = float3(a.w, b.x, b.y);
    vertex.color = float4(b.z, b.w, c.x, c.y);
    vertex.uv = c.zw;
    vertex.tangent = d;
    return vertex;
}

// The clip-space position of a vertex, seen from the camera.
float4 clip_position(Frame frame, Instance instance, float3 position)
{
    return mul_rows(frame.view_projection, float4(to_world(instance, position), 1.0));
}

struct ScreenVaryings
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float interleaved_gradient_noise(float2 pixel)
{
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// The noise sampling patterns rotate with : a different one every frame with TAA (frame.jitter.z counts
// frames), which averages them away ; the same one otherwise, which doesn't flicker.
float frame_noise(Frame frame, float2 pixel)
{
    return interleaved_gradient_noise(pixel + frame.jitter.z * 5.588238);
}

// Two things that stand for each other share the pixels while one fades into the other : some are left out of the first
// (bits 8 to 15 : how many, of 255), and only those are drawn of the second (flag 32).
bool faded_out(Instance instance, float2 pixel)
{
    uint fade = (instance.geometry.w >> 8) & 0xFFu;

    if (fade == 0u)
    {
        return false;
    }

    Frame frame = load_frame();
    bool left_out = frame_noise(frame, pixel) * 255.0 < float(fade);
    return left_out != ((instance.geometry.w & FADE_SECOND_FLAG) != 0u);
}

float3 view_position(Frame frame, float2 uv, float depth)
{
    float4 p = mul_rows(frame.inverse_projection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    return p.xyz / p.w;
}

float load_depth(uint texture, int2 pixel)
{
    return g_textures[texture].Load(int3(pixel, 0)).r;
}

float2 panorama_uv(float3 d)
{
    return float2(0.5 + atan2(d.x, -d.z) / (2.0 * PI), acos(clamp(d.y, -1.0, 1.0)) / PI);
}

float3 sh_evaluate(float4 sh[9], float3 n)
{
    return
        sh[0].xyz * 0.282095 +
        sh[1].xyz * (0.488603 * n.y) +
        sh[2].xyz * (0.488603 * n.z) +
        sh[3].xyz * (0.488603 * n.x) +
        sh[4].xyz * (1.092548 * n.x * n.y) +
        sh[5].xyz * (1.092548 * n.y * n.z) +
        sh[6].xyz * (0.315392 * (3.0 * n.z * n.z - 1.0)) +
        sh[7].xyz * (1.092548 * n.x * n.z) +
        sh[8].xyz * (0.546274 * (n.x * n.x - n.y * n.y));
}

float3 sh_irradiance(Frame frame, float3 n)
{
    return max(sh_evaluate(frame.sh, n), float3(0.0, 0.0, 0.0));
}

float d_ggx(float n_dot_h, float a)
{
    float a2 = a * a;
    float f = (n_dot_h * a2 - n_dot_h) * n_dot_h + 1.0;
    return a2 / (PI * f * f);
}

float v_smith_ggx(float n_dot_v, float n_dot_l, float a)
{
    float a2 = a * a;
    float gv = n_dot_l * sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
    float gl = n_dot_v * sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-5);
}

float3 f_schlick(float3 f0, float v_dot_h)
{
    float f = pow(1.0 - v_dot_h, 5.0);
    return f0 + (1.0 - f0) * f;
}

float2 vogel_disk(int index, int count, float phi)
{
    float r = sqrt((float(index) + 0.5) / float(count));
    float angle = float(index) * 2.39996323 + phi;
    return r * float2(cos(angle), sin(angle));
}

// The sun's shadow cascade at this distance, -1 past the last one (or without any).
int shadow_cascade(Frame frame, float view_distance)
{
    int cascade_count = int(frame.shadow_params.z);
    int cascade = 0;

    for (int i = 0; i < cascade_count - 1; i++)
    {
        if (view_distance > frame.cascade_far[i])
        {
            cascade = i + 1;
        }
    }

    return cascade_count == 0 || view_distance > frame.cascade_far[cascade_count - 1] ? -1 : cascade;
}

// 1 = lit, 0 = in shadow : cascaded shadow maps with percentage-closer soft shadows, the penumbra widening
// with the distance to the occluder (contact hardening).
float sun_shadow(Frame frame, float3 world, float3 normal, float view_distance, float2 pixel)
{
    int cascade = shadow_cascade(frame, view_distance);

    if (cascade < 0)
    {
        return 1.0;
    }

    float texel_world = frame.shadow_texel_world[cascade];
    float depth_range = frame.shadow_depth_range[cascade];
    float3 offset_world = world + normal * (texel_world * frame.shadow_params.x);
    float4 p = float4(offset_world, 1.0);
    uint c = uint(cascade) * 4u;
    float4 clip = float4(dot(frame_shadow_row(c), p), dot(frame_shadow_row(c + 1u), p),
        dot(frame_shadow_row(c + 2u), p), dot(frame_shadow_row(c + 3u), p));
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);

    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0)
    {
        return 1.0;
    }

    uint map = frame.shadow_textures[cascade];
    float receiver = ndc.z - (texel_world * 0.5) / depth_range;
    float texel_uv = texel_world == 0.0 ? 0.0 : 1.0 / frame.resolution.x;
    int samples = int(frame.shadow_params.y);
    float phi = frame_noise(frame, pixel) * 2.0 * PI;
    float light_tan = frame.sun_direction.w * frame.shadow_params.w;

    // Texels per world unit, across the map : the map covers 2 * radius = texels * texel_world.
    uint map_w = 0u;
    uint map_h = 0u;
    g_textures[NonUniformResourceIndex(map)].GetDimensions(map_w, map_h);
    float texel = 1.0 / float(map_w);

    // Blocker search : how far is what shadows this point ?
    float search_world = light_tan * 20.0;
    float search_radius = clamp(search_world / texel_world, 2.0, 48.0) * texel;
    float blocker_sum = 0.0;
    float blocker_count = 0.0;

    for (int s = 0; s < 12; s++)
    {
        float2 offset = vogel_disk(s, 12, phi) * search_radius;
        float occluder = g_textures[NonUniformResourceIndex(map)].SampleLevel(g_sampler_point, uv + offset, 0.0).r;

        if (occluder < receiver)
        {
            blocker_sum += occluder;
            blocker_count += 1.0;
        }
    }

    if (blocker_count == 0.0)
    {
        return 1.0;
    }

    float distance_world = (receiver - blocker_sum / blocker_count) * depth_range;
    float penumbra_world = max(distance_world, 0.0) * light_tan * 2.0;
    float radius = clamp(penumbra_world / texel_world, 1.0, 48.0) * texel;

    float lit = 0.0;

    for (int s = 0; s < samples; s++)
    {
        float2 offset = vogel_disk(s, samples, phi) * radius;
        float occluder = g_textures[NonUniformResourceIndex(map)].SampleLevel(g_sampler_point, uv + offset, 0.0).r;
        lit += receiver <= occluder ? 1.0 : 0.0;
    }

    return lit / float(samples);
}

// Inigo Quilez, "better fog" : density falling off exponentially with height, integrated analytically
// along the view ray ; the fog takes the sun's color when looking toward it.
float3 apply_fog(Frame frame, float3 color, float3 origin, float3 direction, float distance)
{
    float density = frame.fog_inscatter.w;

    if (density <= 0.0)
    {
        return color;
    }

    float falloff = max(frame.fog_sun.w, 1e-4);
    float height = origin.y - frame.fog_params.x;
    float amount;

    if (abs(direction.y) < 1e-4)
    {
        amount = density * exp(-height * falloff) * distance;
    }
    else
    {
        amount = density * exp(-height * falloff) * (1.0 - exp(-distance * direction.y * falloff)) / (direction.y * falloff);
    }

    float sun_amount = pow(max(dot(direction, frame.sun_direction.xyz), 0.0), frame.fog_params.y);
    float3 fog_color = lerp(frame.fog_inscatter.xyz, frame.fog_sun.xyz, sun_amount);

    return lerp(color, fog_color, 1.0 - exp(-max(amount, 0.0)));
}

// --- Procedural clouds ------------------------------------------------------------------------------
//
// A thin layer at a fixed altitude : two-dimensional fractal noise, drifting with the wind. Lit by looking
// a little toward the sun through the same noise (the denser it is there, the darker), with a forward
// scattering lobe for the silver lining. Cheap enough for every sky pixel, and the same density darkens
// the ground below : cloud shadows.

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float value_noise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = hash12(i);
    float b = hash12(i + float2(1.0, 0.0));
    float c = hash12(i + float2(0.0, 1.0));
    float d = hash12(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float cloud_fbm(float2 p)
{
    float value = 0.0;
    float amplitude = 0.5;

    for (int i = 0; i < 5; i++)
    {
        value += value_noise(p) * amplitude;
        p = float2(p.x * 1.6 - p.y * 1.2, p.x * 1.2 + p.y * 1.6) + 17.3; // rotated, so the octaves don't align
        amplitude *= 0.5;
    }

    return value;
}

// The layer's opacity at a point of its plane (world XZ).
float cloud_opacity(Frame frame, float2 xz)
{
    float coverage = frame.clouds.x;

    if (coverage <= 0.0)
    {
        return 0.0;
    }

    float2 p = xz * frame.clouds.w + frame.clouds_motion.xy;
    float n = cloud_fbm(p + cloud_fbm(p * 0.5) * 0.6); // a little domain warping : billows rather than blobs
    float d = saturate((n - (1.0 - coverage)) / max(coverage, 0.05));
    return 1.0 - exp(-d * frame.clouds.y * 4.0);
}

// How much the clouds let the sun through, down to a point.
float cloud_shadow(Frame frame, float3 world)
{
    float3 L = frame.sun_direction.xyz;

    if (frame.clouds.x <= 0.0 || frame.clouds_motion.z <= 0.0 || L.y <= 0.02 || world.y >= frame.clouds.z)
    {
        return 1.0;
    }

    float2 hit = world.xz + L.xz * ((frame.clouds.z - world.y) / L.y);
    return 1.0 - cloud_opacity(frame, hit) * frame.clouds_motion.z;
}

float henyey_greenstein(float cos_angle, float g)
{
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * g * cos_angle, 1e-4), 1.5));
}

// with_sun : false for what already has the sun as a light (realtime GI's rays), which would otherwise
// count it twice, and in a disk so small that a ray finding it now and then makes the light flicker.
float3 sky_radiance(Frame frame, float3 direction, bool with_sun = true)
{
    float2 uv = panorama_uv(direction);
    float3 color = g_textures[frame.environment_textures.x].SampleLevel(g_sampler_panorama, uv, 0.0).rgb * frame.environment.x;

    // The sun's disk, when the environment doesn't already contain it.
    float cos_angle = dot(direction, frame.sun_direction.xyz);
    float cos_radius = 1.0 / sqrt(1.0 + frame.sun_direction.w * frame.sun_direction.w);

    if (with_sun && frame.sun_color.w > 0.0 && cos_angle > cos_radius)
    {
        color += frame.sun_color.rgb * frame.sun_color.w;
    }

    float3 eye = frame.camera_position.xyz;

    if (frame.clouds.x > 0.0 && direction.y > 0.01 && eye.y < frame.clouds.z)
    {
        float t = (frame.clouds.z - eye.y) / direction.y;
        float2 hit = eye.xz + direction.xz * t;
        float opacity = cloud_opacity(frame, hit);

        if (opacity > 0.0)
        {
            // Self-shadowing : the layer's own opacity a little toward the sun.
            float3 L = frame.sun_direction.xyz;
            float toward_sun = cloud_opacity(frame, hit + L.xz * (120.0 / max(L.y, 0.2)));
            float lit = exp(-toward_sun * 2.5) * saturate(L.y * 4.0 + 0.2);

            float3 ambient = max(frame.sh[0].xyz * 0.282095, float3(0.0, 0.0, 0.0)) * frame.environment.x * 1.6;
            float phase = 0.6 + henyey_greenstein(cos_angle, 0.6) * 4.0;
            float3 cloud = ambient + frame.sun_color.rgb * (lit * phase * 0.08);

            // Fading into the haze toward the horizon.
            float fade = saturate(direction.y * 6.0) * exp(-t * 0.00002);
            color = lerp(color, cloud, opacity * fade);
        }
    }

    return color;
}

// Octahedral unit vectors (Cigolle et al.) : a normal in two numbers.
float2 encode_octahedron(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.xy;

    if (n.z < 0.0)
    {
        e = (1.0 - abs(e.yx)) * float2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);
    }

    return e;
}

float3 decode_octahedron(float2 e)
{
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
    return normalize(n);
}

// --- Point and spot lights -------------------------------------------------------------------------
//
// Sorted on the CPU into clusters : the view cut into tiles across, and exponential slices in depth
// (Olsson's clustered shading, as id Tech 6 assigns them). Each cluster lists the lights reaching it.

// Mirrors R3Light in render3d_internal.h.
struct Light
{
    float4 position_range;  // w : range
    float4 color;           // rgb : color * intensity ; w : 1 / range^2
    float4 direction_type;  // xyz : where a spot points ; w : 0 point, 1 spot
    float4 spot_shadow;     // x, y : the cone's falloff, scale and offset on cos ; z : first shadow tile, < 0 : none
};

// Mirrors R3ShadowTile.
struct ShadowTile
{
    float4 view_projection[4];
    float4 rect;            // the tile in the atlas, in UV : offset xy, size zw
    float4 params;          // x : world size of a texel at 1 m from the light ; yzw : where the light is
};

static const uint LIGHT_SIZE = 64u;
static const uint SHADOW_TILE_SIZE = 96u;

Light load_light(Frame frame, uint index)
{
    return g_buffers[ids.x].Load<Light>(frame.light_data.x + index * LIGHT_SIZE);
}

ShadowTile load_shadow_tile(Frame frame, uint index)
{
    return g_buffers[ids.x].Load<ShadowTile>(frame.light_data.w + index * SHADOW_TILE_SIZE);
}

// The lights reaching this pixel's cluster : x first index, y count.
uint2 cluster_lights(Frame frame, float3 world, float2 pixel)
{
    float view_depth = -dot(frame.view[2], float4(world, 1.0));
    uint x = min(uint(pixel.x * frame.cluster_params.x), frame.cluster_grid.x - 1u);
    uint y = min(uint(pixel.y * frame.cluster_params.y), frame.cluster_grid.y - 1u);
    float slice = log(max(view_depth, 1e-4)) * frame.cluster_params.z + frame.cluster_params.w;
    uint z = uint(clamp(slice, 0.0, float(frame.cluster_grid.z - 1u)));
    uint cluster = (z * frame.cluster_grid.y + y) * frame.cluster_grid.x + x;
    return g_buffers[ids.x].Load2(frame.light_data.y + cluster * 8u);
}

// 1 = lit : the light's shadow tile (the cube face toward the point, for a point light), filtered.
float local_shadow(Frame frame, Light light, float3 world, float3 normal, float distance, float2 pixel)
{
    uint tile_index = uint(light.spot_shadow.z);

    if (light.direction_type.w < 0.5)
    {
        // The cube face : +X, -X, +Y, -Y, +Z, -Z.
        float3 d = world - light.position_range.xyz;
        float3 a = abs(d);
        uint face = a.x >= a.y && a.x >= a.z ? (d.x >= 0.0 ? 0u : 1u) : a.y >= a.z ? (d.y >= 0.0 ? 2u : 3u) : (d.z >= 0.0 ? 4u : 5u);
        tile_index += face;
    }

    ShadowTile tile = load_shadow_tile(frame, tile_index);

    // Pushed off the surface by a few texels of the tile, at this distance from the light.
    float4 p = float4(world + normal * (tile.params.x * distance * 2.0), 1.0);
    float4 clip = mul_rows(tile.view_projection, p);

    if (clip.w <= 0.0)
    {
        return 1.0;
    }

    float3 ndc = clip.xyz / clip.w;
    float2 local_uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);

    if (any(local_uv < 0.0) || any(local_uv > 1.0) || ndc.z > 1.0)
    {
        return 1.0;
    }

    uint atlas = frame.local_shadows.x;
    uint atlas_w = 0u;
    uint atlas_h = 0u;
    g_textures[NonUniformResourceIndex(atlas)].GetDimensions(atlas_w, atlas_h);
    float texel = 1.0 / float(atlas_w);

    // Inside the tile, by half a texel : the filter never reads a neighbor's depth.
    float2 lo = tile.rect.xy + texel * 0.5;
    float2 hi = tile.rect.xy + tile.rect.zw - texel * 0.5;
    float2 uv = tile.rect.xy + local_uv * tile.rect.zw;

    int taps = int(frame.local_shadows.y);
    float phi = frame_noise(frame, pixel) * 2.0 * PI;
    float lit = 0.0;

    for (int s = 0; s < taps; s++)
    {
        float2 offset = vogel_disk(s, taps, phi) * (texel * 1.75);
        float occluder = g_textures[NonUniformResourceIndex(atlas)].SampleLevel(g_sampler_point, clamp(uv + offset, lo, hi), 0.0).r;
        lit += ndc.z <= occluder ? 1.0 : 0.0;
    }

    return lit / float(taps);
}

// --- Baked probe volume ---------------------------------------------------------------------------------
//
// An adaptive volume of irradiance probes (after Unity's adaptive probe volumes), baked with the lightmaps
// (bake/bake.h has its layout) : bricks of 4 x 4 x 4 probes, each split into 27 bricks three times denser
// where there's geometry. Each probe is L1 spherical harmonics of irradiance / PI, already convolved with
// the cosine lobe ; the same for the share of the sky's that arrives ; and a validity : probes buried in
// geometry don't count. What lights the objects that have no lightmap, in both pipelines, per pixel.
//
// Needs nothing of the GPU but buffer reads : no ray tracing.

static const uint PROBE_SIZE = 36u;
static const uint BRICK_PROBES = 64u;
static const uint NO_BRICK = 0xFFFFFFFFu;
static const float PROBE_BURIED_VALIDITY = 0.004; // at most this : in geometry, its light filled in from around (bake.c)

struct ProbeSample
{
    float3 irradiance;
    float sky;         // the share of the sky's light that arrives, bounces included
    float sun;         // visibility of the sun past the static geometry
    float weight;      // 0 : outside the volume, the rest is meaningless
};

// The finest brick at a point.
struct ProbeBrick
{
    uint index;
    float3 f;          // the point in it, 0 to 1
    float size;        // meters
    int depth;         // how many times it was split from a root cell
};

// Where the volume is looked up for a surface : off it a little, along its normal and toward the eye, for
// lookups not to reach into the wall behind.
float3 probe_lookup_position(Frame frame, float3 world, float3 n)
{
    return world + n * frame.probe_params.x + normalize(frame.camera_position.xyz - world + 1e-5) * frame.probe_params.y;
}

// false : outside the volume.
bool find_probe_brick(Frame frame, float3 position, out ProbeBrick result)
{
    result.index = 0u;
    result.f = float3(0.0, 0.0, 0.0);
    result.size = frame.probe_origin.w;
    result.depth = 0;

    if (result.size <= 0.0)
    {
        return false;
    }

    float3 local = (position - frame.probe_origin.xyz) / result.size;
    int3 cells = int3(frame.probe_grid.xyz);

    if (any(local < 0.0) || any(local >= float3(cells)))
    {
        return false;
    }

    uint buffer = frame.probe_grid.w;
    int3 cell = min(int3(floor(local)), cells - 1);
    result.f = saturate(local - float3(cell));
    uint2 brick = g_buffers[buffer].Load2(uint((cell.z * cells.y + cell.y) * cells.x + cell.x) * 8u);

    if (brick.x == NO_BRICK) // between the volumes
    {
        return false;
    }

    // Down to the finest brick there : x is a brick, y its block of children.
    for (uint level = 1u; level < frame.probe_layout.x && brick.y != NO_BRICK; level++)
    {
        int3 c = min(int3(floor(result.f * 3.0)), int3(2, 2, 2));
        uint2 child = g_buffers[buffer].Load2(frame.probe_layout.y + (brick.y * 27u + uint((c.z * 3 + c.y) * 3 + c.x)) * 8u);

        if (child.x == NO_BRICK)
        {
            break;
        }

        brick = child;
        result.f = saturate(result.f * 3.0 - float3(c));
        result.size /= 3.0;
        result.depth++;
    }

    result.index = brick.x;
    return true;
}

// At a point, facing n (zero : no surface, a point of the air).
ProbeSample sample_probes(Frame frame, float3 world, float3 n)
{
    ProbeSample s;
    s.irradiance = float3(0.0, 0.0, 0.0);
    s.sky = 0.0;
    s.sun = 0.0;
    s.weight = 0.0;

    float3 biased = any(n != 0.0) ? probe_lookup_position(frame, world, n) : world;
    ProbeBrick brick;

    if (!find_probe_brick(frame, biased, brick))
    {
        return s;
    }

    uint buffer = frame.probe_grid.w;

    // Between its eight probes around the point, 3 intervals across.
    float3 fine = brick.f * 3.0;
    int3 base = min(int3(floor(fine)), int3(2, 2, 2));
    float3 t = fine - float3(base);
    float spacing = brick.size / 3.0;
    uint brick_offset = frame.probe_layout.z + brick.index * BRICK_PROBES * PROBE_SIZE;
    float4 basis = float4(0.282095, 0.488603 * n.y, 0.488603 * n.z, 0.488603 * n.x);

    for (int i = 0; i < 8; i++)
    {
        int3 corner = base + int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        float3 w3 = lerp(1.0 - t, t, float3(corner - base));
        uint offset = brick_offset + uint((corner.z * 4 + corner.y) * 4 + corner.x) * PROBE_SIZE;
        uint validity_sun = g_buffers[buffer].Load(offset + 32u);

        // A probe behind the surface counts little (as for realtime GI) : it may be on a wall's other side.
        float3 to_probe = normalize(biased + (float3(corner) - fine) * spacing - world + 1e-5);
        float wrap = (dot(to_probe, n) + 1.0) * 0.5;
        float w = w3.x * w3.y * w3.z * (wrap * wrap + 0.05) * unpackHalf2x16ToFloat(validity_sun).x;

        if (w <= 0.0)
        {
            continue;
        }

        uint4 rg = g_buffers[buffer].Load4(offset);
        uint4 b_sky = g_buffers[buffer].Load4(offset + 16u);
        s.irradiance += float3(dot(unpack_halves(rg.xy), basis), dot(unpack_halves(rg.zw), basis), dot(unpack_halves(b_sky.xy), basis)) * w;
        s.sky += dot(unpack_halves(b_sky.zw), basis) * w;
        s.sun += unpackHalf2x16ToFloat(validity_sun).y * w;
        s.weight += w;
    }

    if (s.weight <= 1e-7)
    {
        s.weight = 0.0;
        return s;
    }

    s.irradiance = max(s.irradiance / s.weight, float3(0.0, 0.0, 0.0));
    s.sky = max(s.sky / s.weight, 0.0);
    s.sun /= s.weight;
    return s;
}

// How much of what is interpolated at a point comes from valid probes, 0 to 1 (the debug views').
float probe_validity(Frame frame, ProbeBrick brick)
{
    float3 fine = brick.f * 3.0;
    int3 base = min(int3(floor(fine)), int3(2, 2, 2));
    float3 t = fine - float3(base);
    float sum = 0.0;

    for (int i = 0; i < 8; i++)
    {
        int3 corner = base + int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        float3 w3 = lerp(1.0 - t, t, float3(corner - base));
        uint offset = frame.probe_layout.z + (brick.index * BRICK_PROBES + uint((corner.z * 4 + corner.y) * 4 + corner.x)) * PROBE_SIZE;
        sum += w3.x * w3.y * w3.z * unpackHalf2x16ToFloat(g_buffers[frame.probe_grid.w].Load(offset + 32u)).x;
    }

    return saturate(sum);
}

// What the sky's change since the bake adds (or takes) there : only the difference goes through the
// probes' share of the sky, an approximation, so that nothing is lost while the sky is the baked one.
float3 probe_sky_change(Frame frame, ProbeSample s, float3 n)
{
    return s.weight > 0.0 ? sh_evaluate(frame.probe_sky, n) * s.sky : float3(0.0, 0.0, 0.0);
}

// Irradiance / PI at a point, facing n ; `found` stays false outside the volume (or among buried probes).
// `sun` : how much of the sun the static geometry lets through there (1 where unknown).
float3 probe_irradiance(Frame frame, float3 world, float3 n, out bool found, out float sun)
{
    ProbeSample s = sample_probes(frame, world, n);
    found = s.weight > 0.0;
    sun = found ? s.sun : 1.0;

    if (found && frame.probe_params.z > 0.0)
    {
        s.irradiance = max(s.irradiance + probe_sky_change(frame, s, n), float3(0.0, 0.0, 0.0));
    }

    return s.irradiance;
}

// The sun's static shadows from the probes alone, where the frame uses them (1 elsewhere).
float probe_sun_visibility(Frame frame, float3 world, float3 n)
{
    float sun = 1.0;

    if (frame.probe_layout.w != 0u)
    {
        ProbeSample s = sample_probes(frame, world, n);
        sun = s.weight > 0.0 ? s.sun : 1.0;
    }

    return sun;
}

// --- Realtime GI's probes (realtime_gi.slang updates them) --------------------------------------------

static const uint GI_TEXTURE_WIDTH = 128u; // probe p at texel (p % width, p / width)

float4 load_gi(uint texture, uint probe)
{
    return g_textures[NonUniformResourceIndex(texture)].Load(int3(probe % GI_TEXTURE_WIDTH, probe / GI_TEXTURE_WIDTH, 0));
}

// Irradiance / PI at a point, facing n : the eight probes around it, weighted by distance, validity, and
// how much they face the point's side (DDGI's wrap weight, against light leaking through thin walls).
float3 gi_irradiance_from(Frame frame, uint4 textures, float3 world, float3 n)
{
    float spacing = frame.gi_origin.w;
    int3 grid = int3(frame.gi_grid.xyz);
    float3 local = (world + n * (spacing * 0.2) - frame.gi_origin.xyz) / spacing;
    int3 base = clamp(int3(floor(local)), int3(0, 0, 0), grid - 2);
    float3 f = saturate(local - float3(base));

    float3 sum = float3(0.0, 0.0, 0.0);
    float weight_sum = 0.0;
    float4 basis = float4(0.282095, 0.488603 * n.y, 0.488603 * n.z, 0.488603 * n.x);

    for (int i = 0; i < 8; i++)
    {
        int3 corner = base + int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        float3 w3 = lerp(1.0 - f, f, float3(corner - base));
        uint probe = uint((corner.z * grid.y + corner.y) * grid.x + corner.x);
        float3 probe_position = frame.gi_origin.xyz + float3(corner) * spacing;
        float3 to_probe = normalize(probe_position - world + 1e-4);
        float wrap = (dot(to_probe, n) + 1.0) * 0.5;
        float w = w3.x * w3.y * w3.z * (wrap * wrap + 0.05) * load_gi(textures.w, probe).x;

        float3 value = float3(dot(load_gi(textures.x, probe), basis), dot(load_gi(textures.y, probe), basis), dot(load_gi(textures.z, probe), basis));
        sum += max(value, float3(0.0, 0.0, 0.0)) * w;
        weight_sum += w;
    }

    float3 irradiance = weight_sum > 1e-4 ? sum / weight_sum : float3(0.0, 0.0, 0.0);

    // Out of the probes' reach, in a world larger than their grid : the sky's light, over a few cells.
    float3 beyond = max(-local, local - float3(grid - 1));
    float outside = saturate(max(beyond.x, max(beyond.y, beyond.z)) * 0.25);
    return outside > 0.0 ? lerp(irradiance, sh_irradiance(frame, n) * frame.environment.x, outside) : irradiance;
}

// --- Materials and lighting -----------------------------------------------------------------------

// What a pass knows of the surface at a pixel, before the material is applied : interpolated by the
// rasterizer (Forward+) or rebuilt from the visibility buffer's triangle (Deferred+).
struct SurfaceInput
{
    float3 position;
    float3 geometric_normal; // either side
    float3 normal;           // the interpolated vertex normal, world space
    float4 tangent;          // world space ; w : bitangent sign
    float4 vertex_color;
    float2 uv;
    float2 uv_ddx;           // the UV's screen derivatives, for texture filtering
    float2 uv_ddy;
    float2 lightmap_uv;      // if the instance has a lightmap
    uint2 lightmap_rect;     // load_lightmap_rect()
    float3 position_ddx;     // the position's, for textures projected on it (terrains)
    float3 position_ddy;
};

struct Surface
{
    float3 position;
    float3 geometric_normal; // toward the viewer
    float3 normal;           // shading normal : normal-mapped
    float3 albedo;
    float metallic;
    float roughness;
    float occlusion;         // the material's own
    float3 emissive;
    float3 baked;            // with a lightmap : its irradiance / PI, else x < 0
    float baked_sun;         // the sun's static shadows from it, < 0 if it has none
};

// --- Terrains ---------------------------------------------------------------------------------------
//
// No UVs : each layer's textures are projected along the terrain's three axes, and blended by where the surface
// faces. They're fixed to the terrain, wherever it goes.

static const uint TERRAIN_FLAG = 8u;
static const uint SKIRTS_FLAG = 64u; // Render3DDrawOptions::has_skirts
static const uint TERRAIN_LAYERS = 4u;

// Mirrors GpuLayer in scene/scene_terrain.c.
struct TerrainLayer
{
    float4 color;    // w : the normal map's strength
    float4 params;   // x : repeats per meter ; y : roughness ; z : metallic ; w : variation
    uint4 textures;  // base color, normal, metallic-roughness, occlusion
    uint4 flags;     // x : 1 if the normal map's green points down
};

// A direction or an offset of the world's, in the object's space : its columns may be scaled, not skewed.
float3 to_object_direction(Instance instance, float3 d)
{
    float3 x = float3(instance.model[0].x, instance.model[1].x, instance.model[2].x);
    float3 y = float3(instance.model[0].y, instance.model[1].y, instance.model[2].y);
    float3 z = float3(instance.model[0].z, instance.model[1].z, instance.model[2].z);
    return float3(dot(x, d) / dot(x, x), dot(y, d) / dot(y, y), dot(z, d) / dot(z, z));
}

// The opposite of normal_to_world().
float3 to_object_normal(Instance instance, float3 n)
{
    float3 x = float3(instance.model[0].x, instance.model[1].x, instance.model[2].x);
    float3 y = float3(instance.model[0].y, instance.model[1].y, instance.model[2].y);
    float3 z = float3(instance.model[0].z, instance.model[1].z, instance.model[2].z);
    return normalize(float3(dot(x, n), dot(y, n), dot(z, n)));
}

float3 to_object(Instance instance, float3 world)
{
    return to_object_direction(instance, world - float3(instance.model[0].w, instance.model[1].w, instance.model[2].w));
}

// How much each axis' projection counts. Sharp : most places only need one.
float3 terrain_projection(float3 normal)
{
    float3 w = pow(abs(normal), float3(6.0, 6.0, 6.0));
    w = max(w / (w.x + w.y + w.z) - 0.04, float3(0.0, 0.0, 0.0));
    return w / (w.x + w.y + w.z);
}

// Large and medium stains, in place of the same color everywhere : about 1 on average.
float terrain_stains(float3 p, float3 projection)
{
    float3 a = p * 0.045 + 17.3;
    float3 b = p * 0.31 + 5.7;
    float large = value_noise(a.zy) * projection.x + value_noise(a.xz) * projection.y + value_noise(a.xy) * projection.z;
    float medium = value_noise(b.zy) * projection.x + value_noise(b.xz) * projection.y + value_noise(b.xy) * projection.z;
    return 0.62 + 0.46 * large + 0.30 * medium;
}

// In place of a texture, for layers that have none : grains, that fade where they'd be smaller than a pixel.
float terrain_grain(float3 p, float3 projection, float footprint)
{
    float3 a = p * 2.3 + 3.1;
    float3 b = p * 9.7 + 8.9;
    float coarse = value_noise(a.zy) * projection.x + value_noise(a.xz) * projection.y + value_noise(a.xy) * projection.z;
    float fine = value_noise(b.zy) * projection.x + value_noise(b.xz) * projection.y + value_noise(b.xy) * projection.z;
    return 1.0 + 0.45 * (coarse - 0.5) * saturate(1.5 - footprint * 2.3) + 0.35 * (fine - 0.5) * saturate(1.5 - footprint * 9.7);
}

// A projection's UV : images stand upright on the sides, and +X is to the right from above.
float2 terrain_uv(float3 p, int axis)
{
    return axis == 0 ? float2(p.z, -p.y) : axis == 1 ? float2(p.x, p.z) : float2(p.x, -p.y);
}

struct TerrainSurface
{
    float3 albedo;
    float metallic;
    float roughness;
    float occlusion;
    float3 normal;   // the object's space
};

float4 sample_terrain(uint texture, float2 uv, float2 uv_ddx, float2 uv_ddy)
{
    return g_textures[NonUniformResourceIndex(texture)].SampleGrad(g_sampler_anisotropic, uv, uv_ddx, uv_ddy);
}

TerrainSurface terrain_evaluate(Instance instance, float3 p, float3 p_ddx, float3 p_ddy, float3 normal, float4 weights)
{
    TerrainSurface s;
    s.albedo = float3(0.0, 0.0, 0.0);
    s.metallic = 0.0;
    s.roughness = 0.0;
    s.occlusion = 0.0;

    float3 projection = terrain_projection(normal);
    float3 slope = float3(0.0, 0.0, 0.0); // what the normal maps add to the normal
    float stains = terrain_stains(p, projection);
    float grain = terrain_grain(p, projection, max(length(p_ddx), length(p_ddy)));
    weights = max(weights, float4(0.0, 0.0, 0.0, 0.0));
    weights /= max(dot(weights, float4(1.0, 1.0, 1.0, 1.0)), 1e-4);

    for (uint l = 0u; l < TERRAIN_LAYERS; l++)
    {
        float weight = weights[l];

        if (weight < 0.004)
        {
            continue;
        }

        TerrainLayer layer = g_buffers[NonUniformResourceIndex(instance.textures2.z)].Load<TerrainLayer>(l * 64u);
        float3 albedo = float3(0.0, 0.0, 0.0);
        float2 rough_metal = float2(0.0, 0.0);
        float occlusion = 0.0;

        for (int axis = 0; axis < 3; axis++)
        {
            float w = projection[axis];

            if (w <= 0.0)
            {
                continue;
            }

            float2 uv = terrain_uv(p, axis) * layer.params.x;
            float2 uv_ddx = terrain_uv(p_ddx, axis) * layer.params.x;
            float2 uv_ddy = terrain_uv(p_ddy, axis) * layer.params.x;

            albedo += w * (layer.textures.x != NO_TEXTURE ? sample_terrain(layer.textures.x, uv, uv_ddx, uv_ddy).rgb : float3(1.0, 1.0, 1.0));
            rough_metal += w * (layer.textures.z != NO_TEXTURE ? sample_terrain(layer.textures.z, uv, uv_ddx, uv_ddy).gb : float2(1.0, 1.0));
            occlusion += w * (layer.textures.w != NO_TEXTURE ? sample_terrain(layer.textures.w, uv, uv_ddx, uv_ddy).r : 1.0);

            if (layer.textures.y != NO_TEXTURE)
            {
                float2 tn = sample_terrain(layer.textures.y, uv, uv_ddx, uv_ddy).xy * 2.0 - 1.0;
                tn.y = layer.flags.x != 0u ? -tn.y : tn.y;
                tn *= layer.color.w * weight * w / max(sqrt(saturate(1.0 - dot(tn, tn))), 0.2);

                // Along the image's right, and its top.
                slope += axis == 0 ? float3(0.0, tn.y, tn.x) : axis == 1 ? float3(tn.x, 0.0, -tn.y) : float3(tn.x, tn.y, 0.0);
            }
        }

        albedo *= layer.textures.x != NO_TEXTURE ? 1.0 : lerp(1.0, grain, layer.params.w);
        s.albedo += weight * albedo * layer.color.rgb * lerp(1.0, stains, layer.params.w);
        s.roughness += weight * rough_metal.x * layer.params.y;
        s.metallic += weight * rough_metal.y * layer.params.z;
        s.occlusion += weight * occlusion;
    }

    s.normal = normalize(normal + slope - normal * dot(slope, normal));
    return s;
}

// Its color alone, for what only needs an idea of it : the realtime GI's rays. `lod` : the textures'.
float3 terrain_albedo(Instance instance, float3 p, float3 normal, float4 weights, float lod)
{
    float3 projection = terrain_projection(normal);
    float3 a = abs(normal);
    int axis = a.x > a.y && a.x > a.z ? 0 : a.y > a.z ? 1 : 2;
    float stains = terrain_stains(p, projection);
    float3 albedo = float3(0.0, 0.0, 0.0);

    for (uint l = 0u; l < TERRAIN_LAYERS; l++)
    {
        if (weights[l] < 0.004)
        {
            continue;
        }

        TerrainLayer layer = g_buffers[NonUniformResourceIndex(instance.textures2.z)].Load<TerrainLayer>(l * 64u);
        float3 color = layer.color.rgb * lerp(1.0, stains, layer.params.w) * (1.0 - layer.params.z);

        if (layer.textures.x != NO_TEXTURE)
        {
            color *= g_textures[NonUniformResourceIndex(layer.textures.x)].SampleLevel(g_sampler_anisotropic, terrain_uv(p, axis) * layer.params.x, lod).rgb;
        }

        albedo += weights[l] * color;
    }

    return albedo;
}

// The material, applied to a surface seen along V (from the surface toward the eye).
Surface evaluate_surface(Instance instance, SurfaceInput input, float3 V)
{
    Surface s;
    s.position = input.position;
    s.geometric_normal = normalize(input.geometric_normal);
    float3 normal = normalize(input.normal);

    // A terrain's skirt, seen through a crack : as the surface it goes down from, which isn't in the ground's shadow.
    if ((instance.geometry.w & TERRAIN_FLAG) != 0u && input.uv.x > 0.0)
    {
        s.geometric_normal = normal;
        s.position += normal * input.uv.x * length(float3(instance.model[0].y, instance.model[1].y, instance.model[2].y));
    }

    // Single-sided geometry seen from behind : shade its other side.
    if (dot(s.geometric_normal, V) < 0.0)
    {
        s.geometric_normal = -s.geometric_normal;
    }

    if (dot(normal, s.geometric_normal) < 0.0)
    {
        // Or a skirt, seen through the crack it fills : it stands for the surface it goes down from.
        if ((instance.geometry.w & SKIRTS_FLAG) != 0u && dot(normal, V) > 0.0)
        {
            s.geometric_normal = normal;
        }
        else
        {
            normal = -normal;
        }
    }

    s.baked = float3(-1.0, 0.0, 0.0);
    s.baked_sun = -1.0;

    if (instance.lightmap.z != 0u)
    {
        float4 lightmap = sample_lightmap(instance, input.lightmap_uv, input.lightmap_rect);
        s.baked = lightmap.rgb;
        s.baked_sun = instance.lightmap.w != 0u ? saturate(lightmap.a) : -1.0; // sharpened : it may be past them
    }

    if ((instance.geometry.w & TERRAIN_FLAG) != 0u)
    {
        TerrainSurface terrain = terrain_evaluate(instance, to_object(instance, s.position), to_object_direction(instance, input.position_ddx),
            to_object_direction(instance, input.position_ddy), to_object_normal(instance, normal), input.vertex_color);

        s.albedo = terrain.albedo;
        s.metallic = terrain.metallic;
        s.roughness = clamp(terrain.roughness, 0.045, 1.0);
        s.occlusion = terrain.occlusion;
        s.emissive = float3(0.0, 0.0, 0.0);
        s.normal = normal_to_world(instance, terrain.normal);
        return s;
    }

    SamplerState material_sampler = g_sampler_anisotropic;
    float2 uv = input.uv;
    float2 uv_ddx = input.uv_ddx;
    float2 uv_ddy = input.uv_ddy;

    // Vertex colors already include the imported material's base color factor.
    float3 albedo = (instance.geometry.w & 2u) != 0u ? float3(1.0, 1.0, 1.0) : input.vertex_color.rgb;

    if (instance.textures.x != NO_TEXTURE)
    {
        albedo *= g_textures[NonUniformResourceIndex(instance.textures.x)].SampleGrad(material_sampler, uv, uv_ddx, uv_ddy).rgb;
    }

    s.albedo = albedo * instance.base_color.rgb;
    s.metallic = instance.emissive.w;
    s.roughness = instance.surface.x;

    if (instance.textures.z != NO_TEXTURE)
    {
        float4 mr = g_textures[NonUniformResourceIndex(instance.textures.z)].SampleGrad(material_sampler, uv, uv_ddx, uv_ddy);
        s.roughness *= mr.g;
        s.metallic *= mr.b;
    }

    s.normal = normal;

    if (instance.textures.y != NO_TEXTURE)
    {
        float3 T = normalize(input.tangent.xyz - normal * dot(input.tangent.xyz, normal));
        float3 B = cross(normal, T) * (input.tangent.w < 0.0 ? -1.0 : 1.0);
        // X and Y only, Z rebuilt : two-channel maps (BC5) hold no Z. geometry.w & 4 : DirectX's convention,
        // green pointing down.
        float3 tn;
        tn.xy = g_textures[NonUniformResourceIndex(instance.textures.y)].SampleGrad(material_sampler, uv, uv_ddx, uv_ddy).xy * 2.0 - 1.0;
        tn.y = (instance.geometry.w & 4u) != 0u ? -tn.y : tn.y;
        tn.z = sqrt(saturate(1.0 - dot(tn.xy, tn.xy)));
        tn.xy *= instance.surface.y;
        s.normal = normalize(T * tn.x + B * tn.y + normal * tn.z);
    }

    s.emissive = instance.emissive.xyz;

    if (instance.textures.w != NO_TEXTURE)
    {
        s.emissive *= g_textures[NonUniformResourceIndex(instance.textures.w)].SampleGrad(material_sampler, uv, uv_ddx, uv_ddy).rgb;
    }

    s.occlusion = 1.0;

    if (instance.textures2.x != NO_TEXTURE)
    {
        float o = g_textures[NonUniformResourceIndex(instance.textures2.x)].SampleGrad(material_sampler, uv, uv_ddx, uv_ddy).r;
        s.occlusion = lerp(1.0, o, instance.surface.z);
    }

    s.roughness = clamp(s.roughness, 0.045, 1.0);
    return s;
}

// A light from direction L (toward it), of unit irradiance at normal incidence : GGX specular and
// Lambert diffuse, with the energy single scattering loses put back (Fdez-Aguera).
float3 direct_light(float3 N, float3 V, float3 L, float n_dot_v, float a, float3 F0, float3 diffuse_color, float ess)
{
    float n_dot_l = saturate(dot(N, L));
    float3 H = normalize(V + L);
    float n_dot_h = saturate(dot(N, H));
    float v_dot_h = saturate(dot(V, H));
    float3 F = f_schlick(F0, v_dot_h);
    float3 specular = F * (d_ggx(n_dot_h, a) * v_smith_ggx(n_dot_v, n_dot_l, a));
    specular *= 1.0 + F0 * (1.0 / max(ess, 1e-3) - 1.0);
    float3 diffuse = diffuse_color * (1.0 - F) / PI;

    return (diffuse + specular) * n_dot_l;
}

// The screen-space ambient occlusion at this pixel, if that pass ran.
float screen_occlusion(Frame frame, int2 pixel)
{
    return frame.environment_textures.w != NO_TEXTURE ? g_textures[frame.environment_textures.w].Load(int3(pixel, 0)).r : 1.0;
}

// What the screen-space reflections need to replace the environment's reflection by their own : the
// reflection's weight (Fresnel and the BRDF's scale and bias), and the specular occlusion dimming it.
struct SpecularTerms
{
    float3 weight;
    float occlusion;
};

// --- Reflection probes ----------------------------------------------------------------------------
//
// Baked captures of the scene (environment probes) : each a prefiltered panorama like the sky's, with a
// box. A point inside a box reflects its probe, the reflection ray first moved onto the box's walls
// (box projection, Lagarde) : a room's reflections stay put as the camera moves. The two strongest
// probes blend at their boxes' edges, and over the sky where none reaches.

// Mirrors R3ReflectionProbe in render3d_internal.h.
struct ReflectionProbe
{
    float4 position;     // the capture point ; w : how far inside the box the fade ends, meters
    float4 box_min;      // w : its prefiltered panorama
    float4 box_max;      // w : that panorama's mips
};

static const uint REFLECTION_PROBE_SIZE = 48u;

float3 sample_panorama(uint texture, float mips, float3 direction, float roughness)
{
    return g_textures[NonUniformResourceIndex(texture)].SampleLevel(g_sampler_panorama, panorama_uv(direction), roughness * (mips - 1.0)).rgb;
}

// The environment's reflection along the dominant specular direction, at a point : what shade_surface()
// adds, and what the screen-space reflections replace where they find a hit.
float3 environment_reflection(Frame frame, float3 position, float3 N, float3 V, float roughness)
{
    float a = roughness * roughness;
    float3 R = normalize(lerp(reflect(-V, N), N, a)); // shifts toward the normal on rough surfaces
    float3 sky = sample_panorama(frame.environment_textures.y, frame.environment.y, R, roughness) * frame.environment.x;

    float3 sum = float3(0.0, 0.0, 0.0);
    float weight_sum = 0.0;

    for (uint i = 0u; i < frame.reflection_probes.x && weight_sum < 1.0; i++)
    {
        ReflectionProbe probe = g_buffers[ids.x].Load<ReflectionProbe>(frame.reflection_probes.y + i * REFLECTION_PROBE_SIZE);
        float3 inside = min(position - probe.box_min.xyz, probe.box_max.xyz - position);
        float edge = min(inside.x, min(inside.y, inside.z));

        if (edge <= 0.0)
        {
            continue;
        }

        // The ray from the point, to where it leaves the box : seen from the capture point.
        float3 far_planes = max((probe.box_max.xyz - position) / R, (probe.box_min.xyz - position) / R);
        float t = min(far_planes.x, min(far_planes.y, far_planes.z));
        float3 direction = normalize(position + R * t - probe.position.xyz);

        float w = saturate(edge / max(probe.position.w, 1e-3)) * (1.0 - weight_sum);
        sum += sample_panorama(asuint(probe.box_min.w), probe.box_max.w, direction, roughness) * w;
        weight_sum += w;
    }

    return sum + sky * (1.0 - weight_sum);
}

// The diffuse light from afar that a surface gets, and where from.
static const uint INDIRECT_ENVIRONMENT = 0u;
static const uint INDIRECT_REALTIME = 1u;
static const uint INDIRECT_LIGHTMAP = 2u;
static const uint INDIRECT_PROBES = 3u;

struct IndirectLight
{
    float3 irradiance; // / PI
    uint source;
    float probe_sun;   // from the probes : the sun's visibility they hold ; < 0 : not looked up
};

// Realtime GI's probes, else baked into the lightmap, or the probe volume, else the environment's.
IndirectLight indirect_light(Frame frame, Surface s, float3 N)
{
    IndirectLight light;
    light.source = INDIRECT_ENVIRONMENT;
    light.probe_sun = -1.0;

    if (frame.gi_origin.w > 0.0)
    {
        light.source = INDIRECT_REALTIME;
        light.irradiance = gi_irradiance_from(frame, frame.gi_textures, s.position, N);
    }
    else if (s.baked.x >= 0.0)
    {
        light.source = INDIRECT_LIGHTMAP;
        light.irradiance = s.baked;

        // The lightmap has the sky it was baked with : what changed since comes through the probes.
        if (frame.probe_params.z > 0.0)
        {
            light.irradiance = max(light.irradiance + probe_sky_change(frame, sample_probes(frame, s.position, N), N), float3(0.0, 0.0, 0.0));
        }
    }
    else
    {
        bool from_probes;
        light.irradiance = probe_irradiance(frame, s.position, N, from_probes, light.probe_sun);

        if (from_probes)
        {
            light.source = INDIRECT_PROBES;
        }
        else
        {
            light.irradiance = sh_irradiance(frame, N) * frame.environment.x;
        }
    }

    return light;
}

// How much of the sun reaches a surface facing it.
float sun_visibility(Frame frame, Surface s, IndirectLight indirect, float3 shadow_position, float view_length, float2 pixel)
{
    float shadow = sun_shadow(frame, shadow_position, s.geometric_normal, view_length, pixel);

    // The static geometry's shadows, baked : the cascades only have what moves.
    if (frame.probe_layout.w != 0u)
    {
        float baked_sun = s.baked_sun >= 0.0 ? s.baked_sun : indirect.probe_sun >= 0.0 ? indirect.probe_sun :
            probe_sun_visibility(frame, s.position, s.geometric_normal);
        shadow = min(shadow, baked_sun);
    }

    return shadow * cloud_shadow(frame, s.position);
}

// Everything that lights a surface : image-based lighting, the bounce light, the sun, emission, then fog.
// V : toward the eye, `view_length` away. `shadow_position` : where the sun's shadow is looked up
// (Deferred+ moves it off the flat triangles of coarse smooth-shaded meshes).
float3 shade_surface_terms(Frame frame, Surface s, float ao, float3 V, float view_length, float3 shadow_position, float2 pixel, out SpecularTerms terms)
{
    float3 N = s.normal;
    float roughness = s.roughness;
    float a = roughness * roughness;
    float3 F0 = lerp(float3(0.04, 0.04, 0.04), s.albedo, s.metallic);
    float3 diffuse_color = s.albedo * (1.0 - s.metallic);
    float n_dot_v = clamp(dot(N, V), 1e-3, 1.0);

    // Split-sum image-based lighting, with Fdez-Aguera's multi-scattering compensation.
    float2 dfg = g_textures[frame.environment_textures.z].SampleLevel(g_sampler_linear, float2(n_dot_v, roughness), 0.0).rg;
    float3 prefiltered = environment_reflection(frame, s.position, N, V, roughness);

    IndirectLight indirect = indirect_light(frame, s, N);

    float3 fss_ess = F0 * dfg.x + dfg.y;
    float ess = dfg.x + dfg.y;
    float ems = 1.0 - ess;
    float3 f_avg = F0 + (1.0 - F0) / 21.0;
    float3 fms_ems = fss_ess * f_avg * ems / (1.0 - f_avg * ems);
    float3 k_d = diffuse_color * (1.0 - fss_ess - fms_ems);

    // Specular occlusion (Lagarde) : AO barely dims what a smooth surface reflects at grazing angles.
    float specular_occlusion = saturate(pow(n_dot_v + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);

    float3 color = (fss_ess * prefiltered) * specular_occlusion + (fms_ems + k_d) * indirect.irradiance * ao;
    terms.weight = fss_ess;
    terms.occlusion = specular_occlusion;

    // Quilez's outdoors rig : what the sun bounces back from the ground, from the side opposite to it. A
    // stand-in for the indirect light that the lightmaps and probes, when there are some, have for real.
    if (indirect.source == INDIRECT_ENVIRONMENT)
    {
        float3 bounce_dir = normalize(frame.sun_direction.xyz * float3(-1.0, 0.0, -1.0) + float3(0.0, 1e-3, 0.0));
        float bounce = saturate(0.5 + 0.5 * dot(N, bounce_dir)) * saturate(1.0 - max(N.y, 0.0));
        color += diffuse_color * frame.sun_color.rgb * (frame.environment.z * bounce * ao / PI);
    }

    // The sun.
    float3 L = frame.sun_direction.xyz;

    if (dot(N, L) > 0.0)
    {
        float shadow = sun_visibility(frame, s, indirect, shadow_position, view_length, pixel);

        if (shadow > 0.0)
        {
            color += direct_light(N, V, L, n_dot_v, a, F0, diffuse_color, ess) * frame.sun_color.rgb * shadow;
        }
    }

    // Point and spot lights : those of this pixel's cluster.
    uint2 cluster = cluster_lights(frame, s.position, pixel);

    for (uint i = 0u; i < cluster.y; i++)
    {
        uint index = g_buffers[ids.x].Load(frame.light_data.z + (cluster.x + i) * 4u);
        Light light = load_light(frame, index);

        float3 to_light = light.position_range.xyz - s.position;
        float d2 = dot(to_light, to_light);
        float window = saturate(1.0 - d2 * d2 * light.color.w * light.color.w); // Karis : 1 - (d / range)^4

        if (window <= 0.0)
        {
            continue;
        }

        float distance = sqrt(d2);
        float3 Ll = to_light / max(distance, 1e-4);
        float attenuation = window * window / max(d2, 1e-4);

        if (light.direction_type.w > 0.5)
        {
            float cone = saturate(dot(-Ll, light.direction_type.xyz) * light.spot_shadow.x + light.spot_shadow.y);
            attenuation *= cone * cone;
        }

        if (attenuation <= 0.0 || dot(N, Ll) <= 0.0)
        {
            continue;
        }

        if (light.spot_shadow.z >= 0.0)
        {
            attenuation *= local_shadow(frame, light, shadow_position, s.geometric_normal, distance, pixel);
        }

        color += direct_light(N, V, Ll, n_dot_v, a, F0, diffuse_color, ess) * light.color.rgb * attenuation;
    }

    color += s.emissive;

    if (frame.volumetrics.x == 0.0)
    {
        color = apply_fog(frame, color, frame.camera_position.xyz, -V, view_length);
    }

    return min(color, float3(60000.0, 60000.0, 60000.0));
}

float3 shade_surface(Frame frame, Surface s, float ao, float3 V, float view_length, float3 shadow_position, float2 pixel)
{
    SpecularTerms terms;
    return shade_surface_terms(frame, s, ao, V, view_length, shadow_position, pixel, terms);
}

// The sky behind the pixel at this NDC position.
float3 background(Frame frame, float2 ndc)
{
    float4 far_point = mul_rows(frame.inverse_view_projection, float4(ndc, 1.0, 1.0));
    float3 direction = normalize(far_point.xyz / far_point.w - frame.camera_position.xyz);
    return sky_radiance(frame, direction);
}

#endif // RENDER3D_COMMON_SLANG
