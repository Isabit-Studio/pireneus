#ifndef _PROXY_OBJECT_H_
#define _PROXY_OBJECT_H_

#include "proxy/proxy_bake.h"
#include "proxy/proxy_scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// Several of a scene's objects, baked into a single model with a single material : what's done by hand, for a prop made of
// many pieces or a building of many blocks, where HLODs (hlod/hlod_build.h) are made on their own, for what's far.
//
//     ProxyScene* proxies = proxy_scene_create(NULL);  // then proxy_scene_add() for each object
//     proxy_object_settings(&settings, 0.01f, 2048);
//     proxy_object_bake(proxies, &settings, "Statue", "C:/Game/Assets/Baked/Statue.glb", position);

// For a surface that moves by `max_error` at most (meters ; 0 : the triangles stay as they are, only their materials are
// merged), and textures of `texture_size`, used in full.
void proxy_object_settings(ProxySettings* out_settings, float max_error, int texture_size);

// On any thread. `proxies` : not loaded yet. The model's origin is under the middle of them, at their lowest :
// `out_position`, in the world. 0 on failure, or if it's cancelled.
int proxy_object_bake(ProxyScene* proxies, const ProxySettings* settings, const char* name, const char* path, double out_position[3]);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_OBJECT_H_
