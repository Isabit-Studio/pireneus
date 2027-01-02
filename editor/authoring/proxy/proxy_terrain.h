#ifndef _PROXY_TERRAIN_H_
#define _PROXY_TERRAIN_H_

#include "proxy/proxy_bake.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// The ground of a terrain (terrain/terrain.h), for the proxy baker : its layers as the renderer shows them, their textures
// projected along the three axes and blended as they were painted, all in the proxy's own textures.

typedef struct
{
    ProxyMaterial layers[TERRAIN_LAYERS]; // base color : times the layer's ; uv_scale[0] : how often they repeat, per meter
    float variation[TERRAIN_LAYERS];
} ProxyTerrainLook;

// A ProxySource's surface function, a ProxyTerrainLook as its context. The vertices : a TerrainMesh's.
void proxy_terrain_surface(const void* context, const ProxyPoint* point, ProxySurface* out_surface);

// A terrain is cut into cells that are simplified apart : along their borders, two proxies don't quite meet. Strips that
// go on past them, down below the neighbor's ground, hide that. They don't go down steeply, for them to be lit, and to have
// their texels, as a part of the ground they come from.
typedef struct
{
    ProxySource* sources;
    int count;
    ProxyLightmap* lightmaps;
} ProxySkirts;

// For the ones of these sources that have a surface function, where they end. `depth` : meters. The sources must stay
// as they are until it's freed.
void proxy_skirts_create(const ProxySource* sources, int source_count, float depth, ProxySkirts* out_skirts);
void proxy_skirts_free(ProxySkirts* skirts);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_TERRAIN_H_
