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

typedef struct
{
    uint64_t from;
    uint64_t to;
} Link;

struct PakWriter
{
    SDL_IOStream* file;
    char path[1024];
    uint64_t offset;
    int failed;
    PakEntry* entries;               // written, or about to be
    int count;
    int capacity;
    uint64_t* keys;                  // the entries', by hash : 0 : free
    int key_capacity;                // a power of two
    Link* links;
    int link_count;
    int link_capacity;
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

// Where a key is, or would be.
static int key_slot(const uint64_t* keys, int capacity, uint64_t key)
{
    int slot = (int)((key ^ key >> 32) & (uint64_t)(capacity - 1));

    while (keys[slot] && keys[slot] != key)
    {
        slot = (slot + 1) & (capacity - 1);
    }

    return slot;
}

static void add_key(PakWriter* writer, uint64_t key)
{
    if (writer->count * 2 >= writer->key_capacity)
    {
        int capacity = SDL_max(1024, writer->key_capacity * 2);
        uint64_t* keys = SDL_calloc((size_t)capacity, sizeof(uint64_t));

        for (int i = 0; i < writer->key_capacity; i++)
        {
            if (writer->keys[i])
            {
                keys[key_slot(keys, capacity, writer->keys[i])] = writer->keys[i];
            }
        }

        SDL_free(writer->keys);
        writer->keys = keys;
        writer->key_capacity = capacity;
    }

    writer->keys[key_slot(writer->keys, writer->key_capacity, key)] = key;
}

int pak_writer_has(const PakWriter* writer, uint64_t key)
{
    return writer->key_capacity > 0 && writer->keys[key_slot(writer->keys, writer->key_capacity, key)] == key;
}

void pak_writer_link(PakWriter* writer, uint64_t from, uint64_t to)
{
    if (writer->link_count == writer->link_capacity)
    {
        writer->link_capacity = SDL_max(1024, writer->link_capacity * 2);
        writer->links = SDL_realloc(writer->links, sizeof(Link) * (size_t)writer->link_capacity);
    }

    Link link = { from, to };
    writer->links[writer->link_count++] = link;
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
    pak_writer_add_key(writer, kind, pak_key(kind, name), data, size, info);
}

void pak_writer_add_key(PakWriter* writer, PakKind kind, uint64_t key, void* data, size_t size, const uint32_t info[3])
{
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

    add_key(writer, key);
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

static int SDLCALL compare_links(const void* a, const void* b)
{
    const Link* x = a;
    const Link* y = b;

    if (x->from != y->from)
    {
        return x->from < y->from ? -1 : 1;
    }

    return x->to < y->to ? -1 : x->to > y->to;
}

static int find_entry(const PakWriter* writer, uint64_t key)
{
    PakEntry wanted = { .key = key };
    const PakEntry* found = SDL_bsearch(&wanted, writer->entries, (size_t)writer->count, sizeof(PakEntry), compare_keys);
    return found ? (int)(found - writer->entries) : -1;
}

// From keys to the sorted entries' indices. SDL_free() it.
static uint32_t* resolve_links(PakWriter* writer, uint64_t* out_count)
{
    uint32_t* resolved = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, writer->link_count));
    uint32_t count = 0;
    int from = -1;
    SDL_qsort(writer->links, (size_t)writer->link_count, sizeof(Link), compare_links);

    for (int i = 0; i < writer->link_count; i++)
    {
        const Link* link = &writer->links[i];
        int is_new = i == 0 || link->from != link[-1].from;

        if (is_new)
        {
            from = find_entry(writer, link->from);
        }

        int to = from >= 0 && (is_new || link->to != link[-1].to) ? find_entry(writer, link->to) : -1;

        if (is_new && from >= 0)
        {
            writer->entries[from].first_link = count;
        }

        if (to >= 0)
        {
            resolved[count++] = (uint32_t)to;
            writer->entries[from].link_count++;
        }
    }

    *out_count = count;
    return resolved;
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
    uint32_t* links = resolve_links(writer, &header.link_count);
    write_bytes(writer, zeros, (PAK_ALIGNMENT - writer->offset % PAK_ALIGNMENT) % PAK_ALIGNMENT);
    header.toc_offset = writer->offset;
    write_bytes(writer, writer->entries, sizeof(PakEntry) * (uint64_t)writer->count);
    header.links_offset = writer->offset;
    write_bytes(writer, links, sizeof(uint32_t) * header.link_count);
    SDL_free(links);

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
    SDL_free(writer->keys);
    SDL_free(writer->links);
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
