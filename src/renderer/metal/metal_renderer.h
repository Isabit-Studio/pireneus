// The Metal backend (macOS) : fills a RendererBackend, see renderer_backend.h.

#ifndef _METAL_RENDERER_H_
#define _METAL_RENDERER_H_

#include "renderer/renderer_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

const RendererBackend* metal_get_backend(void);

#ifdef __cplusplus
}
#endif

#endif // _METAL_RENDERER_H_
