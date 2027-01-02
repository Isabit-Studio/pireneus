#ifndef _PROXY_BAKE_H_
#define _PROXY_BAKE_H_

#include <stdint.h>

#include <SDL3/SDL_atomic.h>

#include "proxy/proxy_texture.h"
#include "renderer/renderer.h" // MeshVertex only : this module never calls the renderer

#ifdef __cplusplus
extern "C" {
#endif

// Many meshes and materials baked into a single one : a proxy, that looks the same from far enough, and is drawn at once.
//
// - Their triangles are merged, and simplified as one surface (proxy/proxy_simplify.h) ; what would be too small to be
//   seen, or is shut in, goes away.
// - It's unwrapped (proxy/proxy_unwrap.h), and each texel takes the look of the source it stands for, found by a ray :
//   base color, normals, roughness, metalness, occlusion, emission, and the light of the sources' lightmaps.
// - What's cut out by its alpha (foliage, fences) can't be simplified as a surface is. It keeps its triangles, a part of
//   them from far away, made larger to cover as much ; their materials become tiles of the same textures.
//
// The sources are only described : meshes and materials (proxy/proxy_scene.h finds them for a scene's objects), or
// surfaces with a look of their own, that a function gives (a terrain's layers). With no GPU, and thread-safe : several
// proxies can be baked at once.

typedef enum
{
    PROXY_BASE_COLOR,            // sRGB ; alpha : its cutout
    PROXY_NORMAL,
    PROXY_METALLIC_ROUGHNESS,    // G = roughness, B = metallic
    PROXY_EMISSIVE,              // sRGB
    PROXY_OCCLUSION,             // R
    PROXY_TEXTURE_COUNT
} ProxyTextureSlot;

// The same as the renderer's PbrMaterial (render3d.h), its textures on the CPU.
typedef struct
{
    float base_color[4];
    float emissive[3];
    float metallic;
    float roughness;
    float normal_scale;
    float occlusion_strength;
    float alpha_cutoff;          // 0 : opaque
    int ignore_vertex_color;
    int normal_y_down;
    float uv_scale[2];
    float uv_offset[2];
    const ProxyTexture* textures[PROXY_TEXTURE_COUNT]; // NULL : none
    uint64_t id;                 // cut out : sources with the same id share their tile. 0 : never
} ProxyMaterial;

void proxy_default_material(ProxyMaterial* out_material);

// Where a surface is looked at : in its mesh's space, interpolated between its vertices.
typedef struct
{
    MeshVertex vertex;
    float footprint;             // how wide a piece of it is asked for, in its mesh's units
} ProxyPoint;

typedef struct
{
    float base_color[3];         // linear
    float emissive[3];
    float metallic;
    float roughness;
    float occlusion;
    float normal[3];             // in the mesh's space ; its length doesn't matter
} ProxySurface;

// Called from several threads.
typedef void (*ProxySurfaceFunction)(const void* context, const ProxyPoint* point, ProxySurface* out_surface);

// A lightmap, as bake/bake_data.h gives it.
typedef struct
{
    const float* uvs;            // per vertex
    const uint16_t* pixels;      // RGBA16F ; alpha : the sun's static shadows, maybe a little out of 0 to 1
    int width, height;
} ProxyLightmap;

// A run of a mesh's triangles, somewhere.
typedef struct
{
    const MeshVertex* vertices;
    const uint32_t* indices;     // those of the triangles alone : already at the first one's
    int index_count;
    float transform[16];         // row-major : to the proxy's space
    const ProxyMaterial* material; // may be NULL with `surface`
    ProxySurfaceFunction surface; // NULL : the material
    const void* surface_context;
    const ProxyLightmap* lightmap; // NULL : none
} ProxySource;

typedef struct
{
    float max_error;             // meters : how far the surface may move ; 0 : the triangles stay as they are
    float texel_size;            // meters
    int max_texture_size;        // wider texels if that's not enough ; a power of two
    int max_triangles;           // 0 : no limit
    float drop_size;             // meters : smaller pieces go away ; 0 : none do
    int remove_hidden;           // the triangles that nothing outside can see
    float crack_size;            // meters : the sources may not quite meet (they're proxies themselves) : what's that close
                                 // behind others isn't hidden, it may be what shows between them
    float cutout_size;           // meters : what's cut out becomes fewer pieces, larger, at least about that wide, that cover
                                 // as much (leaves, mostly : what's larger already stays) ; 0 : it all stays
    int samples;                 // per texel : 1 to 16
    int lightmap;                // bake the sources' too, if they have one
    int thread_count;            // 0 : one per core
    SDL_AtomicInt* cancelled;    // not 0 anymore : gives up ; NULL : never
} ProxySettings;

void proxy_default_settings(ProxySettings* out_settings);

// A cutout material's rectangle in the textures : what of the material's own texture space it holds.
typedef struct
{
    uint64_t id;
    int x, y, width, height;     // texels
    float uv_min[2];             // after the material's scale and offset
    float uv_max[2];
    int first_index, index_count; // of the triangles that show it
} ProxyTile;

typedef struct
{
    MeshVertex* vertices;
    int vertex_count;
    uint32_t* indices;
    int index_count;
    int opaque_index_count;      // the first ones ; the rest is cut out, at an alpha of 0.5, tile by tile
    float bounds[6];             // min xyz, max xyz
    float error;                 // meters : how far from the sources its surface may be
    float texel_size;            // meters

    int width, height;           // of its textures, RGBA8 each
    uint8_t* base_color;         // sRGB
    uint8_t* normal;             // green points up
    uint8_t* surface;            // occlusion, roughness, metallic : the occlusion and the metallic-roughness textures
    uint8_t* emissive;           // sRGB, times emissive_scale ; NULL : nothing glows
    float emissive_scale;
    ProxyTile* tiles;
    int tile_count;

    uint16_t* light;             // RGBA16F, with the same UVs ; NULL : no lightmap
    int light_width, light_height;
    uint16_t* light_rects;       // per vertex, the first and last of its texels that are its chart's : x, y, x, y
                                 // (Render3DLightmap::rects)
} ProxyMesh;

// 0 on failure : nothing left to draw, or cancelled.
int proxy_bake(const ProxySource* sources, int source_count, const ProxySettings* settings, ProxyMesh* out_mesh);
void proxy_mesh_free(ProxyMesh* mesh);

// A proxy's textures with their levels, ready to be compressed or given to the GPU. The cutouts cover as much on
// every level. pbr_image_free() it.
void proxy_mesh_image(const ProxyMesh* mesh, ProxyTextureSlot slot, PbrImage* out_image);

// A proxy as the sources of a coarser one : its surface, then its tiles, each a material of its own, so that the same one
// in several proxies becomes a single tile again.
typedef struct
{
    ProxySource* sources;        // of the proxy's vertices and indices, which must stay there. Not transformed
    int count;
    ProxyMaterial* materials;
    ProxyTexture** textures;
    int texture_count;
    ProxyLightmap lightmap;
    float* lightmap_uvs;
} ProxyMeshSources;

void proxy_mesh_sources(const ProxyMesh* mesh, ProxyMeshSources* out_sources);
void proxy_mesh_sources_free(ProxyMeshSources* sources);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_BAKE_H_
