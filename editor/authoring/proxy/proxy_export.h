#ifndef _PROXY_EXPORT_H_
#define _PROXY_EXPORT_H_

#include "proxy/proxy_bake.h"

#ifdef __cplusplus
extern "C" {
#endif

// A baked mesh (proxy/proxy_bake.h) as a binary glTF file (.glb), its textures in it as PNGs : an asset like any other
// model, that other programs open too. Its lightmap stays out of it : glTF has none.
//
// `path` : absolute. 0 on failure.
int proxy_export_glb(const ProxyMesh* mesh, const char* name, const char* path);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_EXPORT_H_
