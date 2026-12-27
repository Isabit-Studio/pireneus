#ifndef _ASSET_THUMBNAILS_H_
#define _ASSET_THUMBNAILS_H_

#include "renderer/renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

// A small preview of an asset, for asset_get_thumbnail() (which keeps it) ; NULL if it can't have one.
Texture* asset_create_thumbnail(const char* path, const char* absolute_path);

#ifdef __cplusplus
}
#endif

#endif // _ASSET_THUMBNAILS_H_
