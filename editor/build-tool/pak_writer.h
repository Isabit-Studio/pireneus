#ifndef _PAK_WRITER_H_
#define _PAK_WRITER_H_

#include "assets/pak.h"

// Writes a pack (assets/pak.h). Entries follow each other in the file in the order they're added : what's loaded
// together should be added together.

typedef struct PakWriter PakWriter;

PakWriter* pak_writer_open(const char* path); // NULL on failure
int pak_writer_has(const PakWriter* writer, uint64_t key);

// Takes `data` (SDL_free()d). `info` : PakEntry::info, NULL for zeros. An entry that's already there isn't added again.
void pak_writer_add(PakWriter* writer, PakKind kind, const char* name, void* data, size_t size, const uint32_t info[3]);

// The same, by its key.
void pak_writer_add_key(PakWriter* writer, PakKind kind, uint64_t key, void* data, size_t size, const uint32_t info[3]);

// An entry needs another to be used : it's loaded with it. In any order, whether they're added yet or not ; one that never
// is doesn't count.
void pak_writer_link(PakWriter* writer, uint64_t from, uint64_t to);

int pak_writer_close(PakWriter* writer); // 0 if anything couldn't be written : the file is then deleted

// An entry being put together : blocks one after the other, each at a multiple of PAK_ALIGNMENT.
typedef struct
{
    uint8_t* data;
    size_t size;
    size_t capacity;
} Blob;

uint64_t blob_add(Blob* blob, const void* data, size_t size); // copies ; returns its offset

#endif // _PAK_WRITER_H_
