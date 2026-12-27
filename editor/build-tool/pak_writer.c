#include "pak_writer.h"

#include <SDL3/SDL.h>
#include <lz4.h>
#include <lz4hc.h>
#include <stdio.h>

#include "jobs/jobs.h"

#define COMPRESSION_LEVEL 9          // of 12 : beyond, several times slower for a percent
#define MIN_GAIN 0.97                // stored as it is if it doesn't get at least this much smaller
#define PENDING_SIZE (256u << 20)    // compressed at once, on every core

typedef struct
{
    PakEntry entry;
    void* data;
    void* packed;                    // NULL : stored as it is
} Pending;

struct PakWriter
{
    SDL_IOStream* file;
    char path[1024];
    uint64_t offset;
    int failed;
    PakEntry* entries;               // written, or about to be
    int count;
    int capacity;
    Pending* pending;
    int pending_count;
    int pending_capacity;
    size_t pending_size;
};

static void write_bytes(PakWriter* writer, const void* data, uint64_t size)
{
    if (size > 0 && SDL_WriteIO(writer->file, data, (size_t)size) != (size_t)size)
    {
        writer->failed = 1;
    }

    writer->offset += size;
}

PakWriter* pak_writer_open(const char* path)
{
    PakWriter* writer = SDL_calloc(1, sizeof(PakWriter));
    SDL_snprintf(writer->path, sizeof(writer->path), "%s", path);
    writer->file = SDL_IOFromFile(path, "wb");

    if (!writer->file)
    {
        printf("Could not write '%s': %s\n", path, SDL_GetError());
        SDL_free(writer);
        return NULL;
    }

    // Written for real at the end.
    PakHeader header;
    SDL_zero(header);
    write_bytes(writer, &header, sizeof(header));

    return writer;
}

int pak_writer_has(const PakWriter* writer, uint64_t key)
{
    for (int i = 0; i < writer->count; i++)
    {
        if (writer->entries[i].key == key)
        {
            return 1;
        }
    }

    return 0;
}

static void compress_entries(void* context, int begin, int end)
{
    Pending* pending = context;

    for (int i = begin; i < end; i++)
    {
        PakEntry* entry = &pending[i].entry;
        entry->packed_size = entry->size;

        if (entry->size < 64 || entry->size > LZ4_MAX_INPUT_SIZE)
        {
            continue;
        }

        int capacity = (int)((double)entry->size * MIN_GAIN);
        pending[i].packed = SDL_malloc((size_t)capacity);
        int size = LZ4_compress_HC(pending[i].data, pending[i].packed, (int)entry->size, capacity, COMPRESSION_LEVEL);

        if (size > 0)
        {
            entry->packed_size = (uint64_t)size;
        }
        else
        {
            SDL_free(pending[i].packed);
            pending[i].packed = NULL;
        }
    }
}

static void flush(PakWriter* writer)
{
    jobs_parallel_for(writer->pending_count, 1, compress_entries, writer->pending);

    for (int i = 0; i < writer->pending_count; i++)
    {
        static const uint8_t zeros[PAK_ALIGNMENT];
        Pending* pending = &writer->pending[i];
        write_bytes(writer, zeros, (PAK_ALIGNMENT - writer->offset % PAK_ALIGNMENT) % PAK_ALIGNMENT);
        pending->entry.offset = writer->offset;
        write_bytes(writer, pending->packed ? pending->packed : pending->data, pending->entry.packed_size);
        writer->entries[writer->count - writer->pending_count + i] = pending->entry;
        SDL_free(pending->packed);
        SDL_free(pending->data);
    }

    writer->pending_count = 0;
    writer->pending_size = 0;
}

void pak_writer_add(PakWriter* writer, PakKind kind, const char* name, void* data, size_t size, const uint32_t info[3])
{
    uint64_t key = pak_key(kind, name);

    if (pak_writer_has(writer, key))
    {
        SDL_free(data);
        return;
    }

    if (writer->count == writer->capacity)
    {
        writer->capacity = SDL_max(256, writer->capacity * 2);
        writer->entries = SDL_realloc(writer->entries, sizeof(PakEntry) * (size_t)writer->capacity);
    }

    if (writer->pending_count == writer->pending_capacity)
    {
        writer->pending_capacity = SDL_max(256, writer->pending_capacity * 2);
        writer->pending = SDL_realloc(writer->pending, sizeof(Pending) * (size_t)writer->pending_capacity);
    }

    Pending* pending = &writer->pending[writer->pending_count++];
    SDL_zerop(pending);
    pending->entry.key = key;
    pending->entry.kind = (uint32_t)kind;
    pending->entry.size = size;
    pending->data = data;

    if (info)
    {
        SDL_memcpy(pending->entry.info, info, sizeof(pending->entry.info));
    }

    writer->entries[writer->count++] = pending->entry;
    writer->pending_size += size;

    if (writer->pending_size > PENDING_SIZE)
    {
        flush(writer);
    }
}

static int SDLCALL compare_keys(const void* a, const void* b)
{
    uint64_t x = ((const PakEntry*)a)->key;
    uint64_t y = ((const PakEntry*)b)->key;
    return x < y ? -1 : x > y;
}

int pak_writer_close(PakWriter* writer)
{
    static const uint8_t zeros[PAK_ALIGNMENT];
    flush(writer);
    SDL_qsort(writer->entries, (size_t)writer->count, sizeof(PakEntry), compare_keys);

    PakHeader header;
    SDL_zero(header);
    SDL_memcpy(header.magic, PAK_MAGIC, sizeof(header.magic));
    header.layout = pak_layout();
    header.entry_count = (uint32_t)writer->count;
    write_bytes(writer, zeros, (PAK_ALIGNMENT - writer->offset % PAK_ALIGNMENT) % PAK_ALIGNMENT);
    header.toc_offset = writer->offset;
    write_bytes(writer, writer->entries, sizeof(PakEntry) * (uint64_t)writer->count);

    if (SDL_SeekIO(writer->file, 0, SDL_IO_SEEK_SET) != 0)
    {
        writer->failed = 1;
    }

    write_bytes(writer, &header, sizeof(header));

    if (!SDL_CloseIO(writer->file))
    {
        writer->failed = 1;
    }

    int written = !writer->failed;

    if (!written)
    {
        printf("Could not write '%s': %s\n", writer->path, SDL_GetError());
        SDL_RemovePath(writer->path);
    }

    SDL_free(writer->entries);
    SDL_free(writer->pending);
    SDL_free(writer);

    return written;
}

uint64_t blob_add(Blob* blob, const void* data, size_t size)
{
    size_t offset = (blob->size + PAK_ALIGNMENT - 1) / PAK_ALIGNMENT * PAK_ALIGNMENT;

    if (offset + size > blob->capacity)
    {
        blob->capacity = SDL_max(offset + size, blob->capacity * 2);
        blob->data = SDL_realloc(blob->data, SDL_max(1, blob->capacity));
    }

    SDL_memset(blob->data + blob->size, 0, offset - blob->size);

    if (size > 0)
    {
        SDL_memcpy(blob->data + offset, data, size);
    }

    blob->size = offset + size;
    return offset;
}
