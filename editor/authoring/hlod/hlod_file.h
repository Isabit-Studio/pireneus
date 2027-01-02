#ifndef _HLOD_FILE_H_
#define _HLOD_FILE_H_

#include "hlod/hlod_data.h"
#include "proxy/proxy_bake.h"

#ifdef __cplusplus
extern "C" {
#endif

// A scene's HLODs on the disk, next to it (<scene>.hlod) : their tree, then the proxies, read one at a time when they're
// needed. A game has the same in its pack.

typedef struct HlodFile HlodFile;

HlodFile* hlod_file_open(const char* path); // absolute. NULL : there's none, or another version's
void hlod_file_close(HlodFile* file);
const HlodHeader* hlod_file_header(const HlodFile* file);

// A node's proxy, SDL_malloc()ed ; NULL if it can't be read, or if it has none. From any thread.
HlodMesh* hlod_file_read(HlodFile* file, int node);
void* hlod_file_read_packed(HlodFile* file, int node); // as it's stored

// `packed` : per node, its proxy as it's stored, `packed_size` bytes, or NULL ; the nodes' offsets are filled. 0 on failure.
int hlod_file_write(const char* path, HlodHeader* header, void* const* packed);

// A baked proxy as it's stored, its textures block-compressed, and back (from any thread). SDL_malloc()ed.
HlodMesh* hlod_mesh_create(const ProxyMesh* proxy, size_t* out_size);
int hlod_mesh_read(const HlodMesh* mesh, ProxyMesh* out_proxy); // 0 on failure ; proxy_mesh_free() it
void* hlod_mesh_pack(const HlodMesh* mesh, size_t size, size_t* out_packed_size);
HlodMesh* hlod_mesh_unpack(const void* packed, size_t packed_size, size_t size); // NULL on failure

#ifdef __cplusplus
}
#endif

#endif // _HLOD_FILE_H_
