#include "terrain/terrain_file.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "jobs/jobs.h"
#include "miniz.h"

// A header, each block's compressed size, then the blocks : cut so that every core works on its own.
#define MAGIC "PIRENTER"
#define BLOCK_SIZE (1024u * 1024u)
#define MAX_SIZE (1ull << 32)

typedef struct
{
    char magic[8];
    uint64_t size;       // uncompressed
    uint32_t block_count;
    uint32_t reserved;
} FileHeader;

typedef struct
{
    const uint8_t* raw;
    size_t raw_size;
    uint8_t** blocks;
    uint32_t* sizes;     // 0 : it failed
} Packing;

static size_t block_size(size_t total, size_t block)
{
    return SDL_min((size_t)BLOCK_SIZE, total - block * BLOCK_SIZE);
}

static void pack_blocks(void* context, int begin, int end)
{
    Packing* packing = context;

    for (int i = begin; i < end; i++)
    {
        size_t size = block_size(packing->raw_size, (size_t)i);
        mz_ulong packed = mz_compressBound((mz_ulong)size);
        packing->blocks[i] = SDL_malloc(packed);

        if (packing->blocks[i] && mz_compress2(packing->blocks[i], &packed, packing->raw + (size_t)i * BLOCK_SIZE, (mz_ulong)size, 3) == MZ_OK)
        {
            packing->sizes[i] = (uint32_t)packed;
        }
    }
}

int terrain_save(const Terrain* terrain, const char* path)
{
    size_t size = 0;
    uint8_t* raw = terrain_serialize(terrain, &size);

    if (!raw)
    {
        printf("Could not save the terrain '%s' : there's no memory left.\n", path);
        return 0;
    }

    int count = (int)((size + BLOCK_SIZE - 1) / BLOCK_SIZE);
    Packing packing = { raw, size, SDL_calloc((size_t)count, sizeof(uint8_t*)), SDL_calloc((size_t)count, sizeof(uint32_t)) };
    int ok = packing.blocks && packing.sizes;

    if (ok)
    {
        jobs_parallel_for(count, 1, pack_blocks, &packing);
    }

    for (int i = 0; ok && i < count; i++)
    {
        ok = packing.sizes[i] > 0;
    }

    // Next to it first : a full disk mustn't cost the terrain that was there.
    char temporary[1100];
    SDL_snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    SDL_IOStream* file = ok ? SDL_IOFromFile(temporary, "wb") : NULL;
    FileHeader header;
    SDL_zero(header);
    SDL_memcpy(header.magic, MAGIC, sizeof(header.magic));
    header.size = SDL_Swap64LE((uint64_t)size);
    header.block_count = SDL_Swap32LE((uint32_t)count);
    ok = file && SDL_WriteIO(file, &header, sizeof(header)) == sizeof(header);

    for (int i = 0; ok && i < count; i++)
    {
        ok = SDL_WriteU32LE(file, packing.sizes[i]);
    }

    for (int i = 0; ok && i < count; i++)
    {
        ok = SDL_WriteIO(file, packing.blocks[i], packing.sizes[i]) == packing.sizes[i];
    }

    ok = (!file || SDL_CloseIO(file)) && ok;
    ok = ok && SDL_RenamePath(temporary, path);

    if (!ok)
    {
        printf("Could not save the terrain '%s' : %s\n", path, SDL_GetError());

        if (file)
        {
            SDL_RemovePath(temporary);
        }
    }

    for (int i = 0; packing.blocks && i < count; i++)
    {
        SDL_free(packing.blocks[i]);
    }

    SDL_free(packing.blocks);
    SDL_free(packing.sizes);
    SDL_free(raw);
    return ok;
}

typedef struct
{
    const uint8_t* const* blocks;
    const uint32_t* sizes;
    uint8_t* raw;
    size_t raw_size;
    SDL_AtomicInt failed;
} Unpacking;

static void unpack_blocks(void* context, int begin, int end)
{
    Unpacking* unpacking = context;

    for (int i = begin; i < end; i++)
    {
        size_t wanted = block_size(unpacking->raw_size, (size_t)i);
        mz_ulong size = (mz_ulong)wanted;

        if (mz_uncompress(unpacking->raw + (size_t)i * BLOCK_SIZE, &size, unpacking->blocks[i], unpacking->sizes[i]) != MZ_OK || size != wanted)
        {
            SDL_SetAtomicInt(&unpacking->failed, 1);
        }
    }
}

static Terrain* unpack(const uint8_t* data, size_t size)
{
    FileHeader header;

    if (size < sizeof(header))
    {
        return NULL;
    }

    SDL_memcpy(&header, data, sizeof(header));
    uint64_t raw_size = SDL_Swap64LE(header.size);
    uint64_t count = SDL_Swap32LE(header.block_count);

    if (SDL_memcmp(header.magic, MAGIC, sizeof(header.magic)) != 0 || raw_size == 0 || raw_size > MAX_SIZE ||
        count != (raw_size + BLOCK_SIZE - 1) / BLOCK_SIZE || size < sizeof(header) + count * sizeof(uint32_t))
    {
        return NULL;
    }

    const uint8_t** blocks = SDL_calloc((size_t)count, sizeof(uint8_t*));
    uint32_t* sizes = SDL_calloc((size_t)count, sizeof(uint32_t));
    uint8_t* raw = SDL_malloc((size_t)raw_size);
    size_t position = sizeof(header) + (size_t)count * sizeof(uint32_t);
    int ok = blocks && sizes && raw;

    for (size_t i = 0; ok && i < count; i++)
    {
        uint32_t packed;
        SDL_memcpy(&packed, data + sizeof(header) + i * sizeof(uint32_t), sizeof(packed));
        sizes[i] = SDL_Swap32LE(packed);
        blocks[i] = data + position;
        ok = sizes[i] <= size - position;
        position += ok ? sizes[i] : 0;
    }

    Terrain* terrain = NULL;

    if (ok)
    {
        Unpacking unpacking = { blocks, sizes, raw, (size_t)raw_size, { 0 } };
        jobs_parallel_for((int)count, 1, unpack_blocks, &unpacking);
        terrain = SDL_GetAtomicInt(&unpacking.failed) ? NULL : terrain_deserialize(raw, (size_t)raw_size);
    }

    SDL_free((void*)blocks);
    SDL_free(sizes);
    SDL_free(raw);
    return terrain;
}

Terrain* terrain_load(const char* path)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path, &size);

    if (!data)
    {
        printf("Could not read the terrain '%s' : %s\n", path, SDL_GetError());
        return NULL;
    }

    Terrain* terrain = unpack(data, size);
    SDL_free(data);

    if (!terrain)
    {
        printf("'%s' isn't a terrain, or another version of the engine's.\n", path);
    }

    return terrain;
}
