#ifndef _PAK_INTERNAL_H_
#define _PAK_INTERNAL_H_

// What an open pack is made of, shared by what reads it and makes the engine's assets from it (pak.c), and by what does
// so while the game is being played (pak_stream.c).

#include <SDL3/SDL.h>

#include "assets/pak.h"
#include "streaming/asset_streaming.h"

typedef enum
{
    SLOT_EMPTY,
    SLOT_LOADED,
    SLOT_FAILED // not tried again
} SlotState;

// Where an entry's data is, between the disk and its value. Under the reading thread's lock.
typedef enum
{
    READ_NONE,
    READ_QUEUED,
    READ_BUSY,
    READ_DONE   // PakSlot::data has it ; NULL : it couldn't be read
} ReadState;

// What an entry was loaded as.
typedef struct
{
    void* value;
    void* data;          // read ahead, and decompressed
    uint64_t unused_since; // milliseconds
    int users;           // the groups it's in. 0 : released after a while
    uint32_t mark;       // the last search that went through it
    uint8_t state;       // SlotState
    uint8_t read;        // ReadState
    uint8_t is_dropped;  // nobody wants it anymore, but it's being read
    uint8_t is_pinned;   // asked for by itself : it stays until the scene is left
    uint8_t is_unused;   // it's in the list of those to be released
} PakSlot;

typedef struct
{
    SDL_IOStream* file;
    char path[1024];
    PakEntry* entries;
    uint32_t* links;
    PakSlot* slots;
    int entry_count;
    char scene[SCENE_PATH_SIZE]; // the current one's path
    int is_headless;
} PakState;

extern PakState pak;

int pak_find_entry(uint64_t key); // -1 : there's none
int pak_read_at(SDL_IOStream* file, uint64_t offset, void* out, uint64_t size);
int pak_unpack(const PakEntry* entry, const void* packed, void* out);
void* pak_read_entry(int index); // alone, and now. SDL_free() it ; NULL on failure

int pak_is_transient(uint32_t kind); // its data is only needed until it's on the GPU
int pak_is_skipped(uint32_t kind);   // a server has no use for it
void pak_finish_entry(int index, void* data); // makes its value. Takes `data` ; NULL : it failed
void pak_empty_slot(int index);      // releases its value
void pak_load_entries(int* indices, int count); // now, on every core. Sorts them
int SDLCALL pak_compare_loads(const void* a, const void* b); // of two indices : the one to load first

// --- pak_stream.c : entries that come and go together, read in the background -----------------------------------

typedef struct
{
    int* entries;        // in the order they're to be loaded
    int count;
    int next;
} PakGroup;

int pak_stream_open(void);
void pak_stream_close(void); // every group must have been freed

// These entries, and all they're linked to. Each stays loaded as long as one group has it.
PakGroup* pak_group_create(const int* roots, int count);
int pak_group_load(PakGroup* group, uint64_t deadline); // as SceneWorld::load()
void pak_group_free(PakGroup* group);

void pak_demand(int index);      // one that no group asked for, now : it stays until pak_unpin_all()
void pak_unpin_all(void);
void pak_release_unused(int all); // those that had no use for a while ; `all` : or since just now

const AssetStreamingSource* pak_level_source(void); // of PAK_STREAMED entries : their parts are entries' indices

void pak_open_world(void);       // the current scene's, if it's partitioned
void pak_close_world(void);

#endif // _PAK_INTERNAL_H_
