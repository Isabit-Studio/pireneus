#ifndef _ASSET_STREAMING_H_
#define _ASSET_STREAMING_H_

#include <stdint.h>

#include "renderer/gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

// Textures and meshes of which only as much is in video memory as what's seen of them needs.
//
// An asset has levels, the finest first : a texture's mips, a mesh's levels of detail. Its coarsest ones come with it, and
// stay. The others are read in the background when something that shows them comes near, and go when the memory is needed
// for what shows more (streaming/stream_plan.h decides which). Until they're there, the coarser ones are drawn : nothing
// is ever missing, nor waited for, but what a game starts on.
//
// Whoever holds a Texture* or a Mesh* keeps it, and notices nothing : their contents change under it (gpu_swap_textures()).
//
// A scene says what it shows (scene/scene_detail.h), and this does the rest :
//
//     if (asset_streaming_is_due())
//     {
//         asset_streaming_want_texture(asset, size, 1); // ... for all that's drawn
//     }
//
//     asset_streaming_update(0);
//
// Where levels come from is up to who adds the asset : a game's pack (assets/pak.h). On the main thread only.

#define ASSET_STREAMING_MAX_LEVELS 16

// What reads levels, each a part of the source : a number of its own.
typedef struct
{
    void* context;
    void (*request)(void* context, int part); // starts reading it, in the background
    int (*take)(void* context, int part, int wait, void** out_data); // 1 : it's there, to be SDL_free()d ; 0 : not yet ; -1 : it can't be read
    void (*cancel)(void* context, int part);  // requested, and not taken
} AssetStreamingSource;

typedef struct
{
    int part;
    uint32_t size;       // bytes, in video memory and as they're read
    int vertex_count;    // a mesh's : with this level, and with only the coarser ones, as the vertices and the indices
    int index_count;     // are : the coarsest level's first
} AssetStreamingLevel;

// How much there may be.
typedef struct
{
    int enabled;         // 0 : everything is loaded in full
    int budget;          // MB of video memory for all that's streamed ; 0 : what the rest leaves of the GPU's
    float texture_detail; // levels finer (> 0) or coarser than one texel per pixel
    float mesh_error;    // pixels : how much simplified meshes may differ from the real ones
} AssetStreamingSettings;

void asset_streaming_default_settings(AssetStreamingSettings* out_settings);

void asset_streaming_set(const AssetStreamingSettings* settings);

// `texture` has the levels from `base` on, out of `level_count` ; `levels` has the `base` others, the finest first : rows as
// gpu_write_texture() takes them. `width`, `height` : of the whole. Returns its number, -1 if there's nothing to stream.
int asset_streaming_add_texture(Texture* texture, GpuFormat format, int width, int height, int base, const AssetStreamingLevel* levels,
    const AssetStreamingSource* source);

// The same. A level's data : the vertices it adds, then the indices. `vertex_count`, `index_count` : what `mesh` has.
int asset_streaming_add_mesh(Mesh* mesh, int vertex_count, int index_count, int base, const AssetStreamingLevel* levels,
    const AssetStreamingSource* source);

void asset_streaming_remove(int asset); // before what it's made of is destroyed. -1 : nothing

int asset_streaming_find_texture(const Texture* texture); // -1 : it isn't streamed

// What's wanted is asked for a few times a second only : whether this frame is one of those. Then it has to be said.
int asset_streaming_is_due(void);

// What it shows of an asset ; the most of what it's told. What nothing wants goes if the memory is needed.
// `size` : how many pixels the whole texture covers, from edge to edge, where it's seen the closest.
void asset_streaming_want_texture(int asset, float size, int is_visible);
void asset_streaming_want_level(int asset, int level, int is_visible); // a mesh's

int asset_streaming_level(int asset);  // the finest there is now
int asset_streaming_wanted(int asset); // the finest that was last wanted

// Once a frame, while nothing holds gpu_texture_index()s. `wait` : returns once all that's wanted and visible is there ;
// what's wanted must have been said, due or not.
void asset_streaming_update(int wait);

typedef struct
{
    int textures;
    int meshes;
    int loading;             // assets that wait for a level
    uint64_t memory;         // in video memory, bytes
    uint64_t wanted;         // what they'd take if all that shows were there
    uint64_t whole;          // what they'd take in full
    uint64_t budget;
    uint64_t texture_memory; // `memory`, the textures' share
    uint64_t read;           // bytes, since the start
    float bias;              // how many levels everything lost to the budget
    float update_ms;         // the last frame's, on the main thread, finding what's wanted included
    float worst_ms;          // since the last wait
} AssetStreamingStats;

void asset_streaming_get_stats(AssetStreamingStats* out_stats);

// Everything must have been removed.
void asset_streaming_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif // _ASSET_STREAMING_H_
