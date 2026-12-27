#ifndef _RENDER3D_DEBUG_API_H_
#define _RENDER3D_DEBUG_API_H_

// The 3D renderer's debug tools : what the editor's Rendering debug window drives. Games don't have them : the renderer
// only knows of them through hooks (R3DebugHooks), set by render3d_debug_enable().

#include "renderer/render3d/render3d_debug_view.h"

#ifdef __cplusplus
extern "C" {
#endif

void render3d_debug_enable(void); // before render3d_create()

void render3d_default_debug(Render3DDebug* out_debug);
void render3d_set_debug(const Render3DDebug* debug); // until the next call ; NULL : nothing of it

#ifdef __cplusplus
}
#endif

#endif // _RENDER3D_DEBUG_API_H_
