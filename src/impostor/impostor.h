#ifndef _IMPOSTOR_H_
#define _IMPOSTOR_H_

#include <stddef.h>
#include <stdint.h>

#include "renderer/render3d/render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

// An impostor : what stands for an object that's far away, whatever it's made of (a tree, a rock, a whole island or
// planet). It was looked at from all around, and what was seen is kept : a grid of views, each one a small image of its
// color, normals, depth, material, and baked light if it had some. It's then a box with a shader, that finds in the three
// closest views where each pixel's ray meets the object (shaders/impostor_common.slang) : it's lit, casts shadows and
// goes through the rest of the scene like the object does.
//
// The editor bakes them (editor/authoring/impostor) ; scene/scene_impostor.h decides when they're drawn. This is what's
// common to both : how the views are laid out, and how all of it is stored.

#define IMPOSTOR_EXTENSION ".impostor"
#define IMPOSTOR_MAX_FRAMES 32
#define IMPOSTOR_MIN_FRAMES 4
#define IMPOSTOR_MAX_FRAME_SIZE 512
#define IMPOSTOR_MIN_FRAME_SIZE 32
#define IMPOSTOR_SMALLEST_FRAME 8 // texels : of the last level's views. Smaller ones would mix with each other

typedef enum
{
    IMPOSTOR_BASE_COLOR,     // sRGB ; alpha : how much of the texel it covers
    IMPOSTOR_NORMAL,         // to the right and to the top of the view ; toward it : the rest
    IMPOSTOR_SURFACE,        // occlusion, roughness, metallic ; alpha : how close to the view, 1 is the closest
    IMPOSTOR_EMISSIVE,       // sRGB, times emissive_scale ; optional
    IMPOSTOR_LIGHT,          // RGBA16F, half as large : its lightmap's light ; optional
    IMPOSTOR_TEXTURE_COUNT
} ImpostorTextureSlot;

typedef struct
{
    int32_t width, height;
    int32_t format;          // GpuFormat
    int32_t mip_count;       // 0 : there's no such texture
    uint64_t offset;         // from the ImpostorHeader's start : its levels, one after the other
} ImpostorTexture;

#define IMPOSTOR_MAGIC "PIRIMPO1"

typedef struct
{
    char magic[8];
    uint32_t layout;         // impostor_layout()
    int32_t frames;          // the grid has frames * frames views
    int32_t frame_size;      // texels
    int32_t from_above;      // the views are all around the upper half only, twice as close to each other ; 0 : everywhere
    float center[3];         // of the sphere that the views are taken from, in the object's space
    float radius;            // what a view shows, from its center to its edges
    float bounds[6];         // the object's : min xyz, max xyz
    float emissive_scale;
    uint64_t look;           // what it was made from (scene_impostor_look()) : an object that's no longer so isn't replaced
    uint64_t light;          // the same for its light (scene_impostor_light()) ; 0 : none
    ImpostorTexture textures[IMPOSTOR_TEXTURE_COUNT];
    // The textures.
} ImpostorHeader;

uint32_t impostor_layout(void); // of the structs above : a file made with others isn't read
int impostor_valid(const ImpostorHeader* header, size_t size);

// Where a view of the grid looks from, as a unit vector from the center ; and its axes, to its right and to its top.
// The shaders have the same (impostor_common.slang).
void impostor_view(int frames, int from_above, int x, int y, float out_toward[3], float out_right[3], float out_up[3]);

// On the GPU, ready to be drawn.
typedef struct
{
    ImpostorHeader header;
    Render3DImpostor draw;
} Impostor;

Impostor* impostor_create(const void* data, size_t size); // from a whole file's content, which isn't kept. NULL on failure
void impostor_destroy(Impostor* impostor); // the GPU must be done with it

#ifdef __cplusplus
}
#endif

#endif // _IMPOSTOR_H_
