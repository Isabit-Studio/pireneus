#ifndef _BAKE_DATA_INTERNAL_H_
#define _BAKE_DATA_INTERNAL_H_

// What a BakeResult holds : for bake_data.c, and for what makes one (the baker, its files, the asset compiler).

#include "bake/bake_data.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BAKE_NO_BRICK 0xFFFFFFFFu
#define BAKE_BRICK_PROBES 64    // 4 x 4 x 4
#define BAKE_BRICK_CHILDREN 27  // 3 x 3 x 3
#define BAKE_PROBE_BYTES 36     // 18 halves : light (12), the sky's share (4), validity, sun

typedef struct
{
    uint32_t key;
    int vertex_count;
    int* part_pages;    // per part : its page, -1 for none
    int part_count;
    float* uvs;         // vertex_count * 2 ; NULL : no lightmap at all
    uint16_t* rects;    // vertex_count * 4 : bake_object_lightmap_rects() ; NULL : not known
} BakeObjectEntry;

struct BakeResult
{
    int page_size;
    int page_count;
    uint32_t id;        // bake_id() ; 0 : not asked for yet
    uint16_t* pages;    // page_count * page_size^2 * 4 halves ; NULL in a compiled game : they're textures of their own

    BakeObjectEntry* objects;
    int object_count;

    BakeCrowdLightmaps* crowds;    // what they point at is owned, but in a compiled game
    int crowd_count;
    BakeCrowdGroup* crowd_groups;  // by key
    int crowd_group_count;

    int has_sun;              // the sun's static shadows : the pages' alpha, and the probes'
    float sun_direction[3];   // toward the sun, as it was baked

    int has_probes;
    BakeProbeVolume probes;
    uint8_t* probe_data;      // NULL in a compiled game : a buffer of its own
    int probes_cover;         // bake_probes_cover_scene()

    int has_culling;
    float culling_origin[3];
    float culling_cell;
    int culling_cells[3];
    int culling_objects;      // bits per cell, in the objects' order
    uint8_t* culling_bits;    // per cell : (culling_objects + 7) / 8 bytes

    BakeReflectionProbe* reflection_probes; // their pixels owned ; NULL in a compiled game
    int reflection_probe_count;

    int* sorted;              // the objects by key, for bake_find_object() : made when first needed
    void* storage;            // a compiled game's : what the arrays above point into, rather than being owned
};

#ifdef __cplusplus
}
#endif

#endif // _BAKE_DATA_INTERNAL_H_
