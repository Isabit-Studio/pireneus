#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#define COBJMACROS
#include <d3d12.h>

#include <SDL3/SDL.h>

#include "renderer/dx12/dx12_pool.h"

#define BLOCK_SIZE D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT // 64 KB : what resources are aligned to
#define HEAP_BLOCKS 512                                       // 32 MB
#define MAX_BLOCKS (HEAP_BLOCKS / 2)                          // larger ones have a heap of their own
#define NOT_ZEROED ((D3D12_HEAP_FLAGS)0x1000)                 // D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, which older SDKs don't have

typedef struct
{
    ID3D12Heap* heap;            // NULL : a free slot
    int is_for_buffers;          // older GPUs want them apart from textures
    int used;                    // blocks
    uint8_t is_used[HEAP_BLOCKS];
} PoolHeap;

typedef struct
{
    void* resource;              // NULL : a free slot
    int heap;
    int first;
    int count;
} Allocation;

static ID3D12Device* device;
static D3D12_HEAP_FLAGS cleared = NOT_ZEROED; // 0 : Windows can't leave memory as it is
static PoolHeap* heaps;
static int heap_count;
static Allocation* allocations;  // an open-addressing table, by resource
static int allocation_capacity;  // a power of two
static int allocation_count;

void dx12_pool_open(ID3D12Device* new_device)
{
    device = new_device;
    cleared = NOT_ZEROED;
}

void dx12_pool_close(void)
{
    for (int i = 0; i < heap_count; i++)
    {
        if (heaps[i].heap)
        {
            ID3D12Heap_Release(heaps[i].heap);
        }
    }

    SDL_free(heaps);
    SDL_free(allocations);
    heaps = NULL;
    allocations = NULL;
    heap_count = allocation_capacity = allocation_count = 0;
    device = NULL;
}

// --- Which resource has which blocks ------------------------------------------------------------------

static uint32_t slot_of(const void* resource)
{
    return (uint32_t)((uintptr_t)resource >> 4) * 2654435761u >> 8;
}

static int find_allocation(const void* resource)
{
    uint32_t mask = (uint32_t)allocation_capacity - 1;

    for (uint32_t slot = slot_of(resource); allocation_capacity > 0 && allocations[slot & mask].resource; slot++)
    {
        if (allocations[slot & mask].resource == resource)
        {
            return (int)(slot & mask);
        }
    }

    return -1;
}

static void insert_allocation(Allocation allocation)
{
    uint32_t mask = (uint32_t)allocation_capacity - 1;
    uint32_t slot = slot_of(allocation.resource);

    while (allocations[slot & mask].resource)
    {
        slot++;
    }

    allocations[slot & mask] = allocation;
    allocation_count++;
}

static int reserve_allocation(void)
{
    if (allocation_count * 2 < allocation_capacity)
    {
        return 1;
    }

    Allocation* previous = allocations;
    int previous_capacity = allocation_capacity;
    int capacity = SDL_max(256, previous_capacity * 2);
    Allocation* grown = SDL_calloc((size_t)capacity, sizeof(Allocation));

    if (!grown)
    {
        return 0;
    }

    allocations = grown;
    allocation_capacity = capacity;
    allocation_count = 0;

    for (int i = 0; i < previous_capacity; i++)
    {
        if (previous[i].resource)
        {
            insert_allocation(previous[i]);
        }
    }

    SDL_free(previous);
    return 1;
}

// The ones after it move up, so that they're still found.
static void remove_allocation(int slot)
{
    uint32_t mask = (uint32_t)allocation_capacity - 1;
    uint32_t hole = (uint32_t)slot;
    allocation_count--;

    for (uint32_t next = hole + 1; allocations[next & mask].resource; next++)
    {
        uint32_t wanted = slot_of(allocations[next & mask].resource) & mask;

        if (((next - wanted) & mask) >= ((next - hole) & mask))
        {
            allocations[hole & mask] = allocations[next & mask];
            hole = next;
        }
    }

    allocations[hole & mask].resource = NULL;
}

// --- Blocks -------------------------------------------------------------------------------------------

// The first room that's large enough : what's freed is used again before the rest of the heap is. -1 : none.
static int find_room(const PoolHeap* heap, int count)
{
    int room = 0;

    for (int i = 0; i < HEAP_BLOCKS && heap->used + count <= HEAP_BLOCKS; i++)
    {
        room = heap->is_used[i] ? 0 : room + 1;

        if (room == count)
        {
            return i + 1 - count;
        }
    }

    return -1;
}

static int add_heap(int is_for_buffers)
{
    int index = 0;

    while (index < heap_count && heaps[index].heap)
    {
        index++;
    }

    if (index == heap_count)
    {
        PoolHeap* grown = SDL_realloc(heaps, sizeof(PoolHeap) * (size_t)(heap_count + 1));

        if (!grown)
        {
            return -1;
        }

        heaps = grown;
        SDL_zero(heaps[heap_count++]);
    }

    PoolHeap* heap = &heaps[index];
    SDL_zerop(heap);
    heap->is_for_buffers = is_for_buffers;

    D3D12_HEAP_DESC desc = {
        .SizeInBytes = (UINT64)HEAP_BLOCKS * BLOCK_SIZE,
        .Properties.Type = D3D12_HEAP_TYPE_DEFAULT,
        .Flags = (is_for_buffers ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES) | cleared
    };

    if (FAILED(ID3D12Device_CreateHeap(device, &desc, &IID_ID3D12Heap, (void**)&heap->heap)))
    {
        desc.Flags &= ~NOT_ZEROED;

        if (!cleared || FAILED(ID3D12Device_CreateHeap(device, &desc, &IID_ID3D12Heap, (void**)&heap->heap)))
        {
            heap->heap = NULL;
            return -1;
        }

        cleared = D3D12_HEAP_FLAG_NONE;
    }

    return index;
}

static ID3D12Resource* create_alone(const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES properties = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    ID3D12Resource* resource = NULL;

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &properties, cleared, desc, state, NULL, &IID_ID3D12Resource, (void**)&resource)) &&
        FAILED(ID3D12Device_CreateCommittedResource(device, &properties, D3D12_HEAP_FLAG_NONE, desc, state, NULL, &IID_ID3D12Resource, (void**)&resource)))
    {
        return NULL;
    }

    return resource;
}

ID3D12Resource* dx12_pool_create(const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_ALLOCATION_INFO info;
    ID3D12Device_GetResourceAllocationInfo(device, &info, 0, 1, desc);

    if (info.SizeInBytes > (UINT64)MAX_BLOCKS * BLOCK_SIZE || info.Alignment > BLOCK_SIZE || !reserve_allocation())
    {
        return create_alone(desc, state);
    }

    int is_for_buffers = desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    Allocation allocation = { NULL, -1, -1, (int)((info.SizeInBytes + BLOCK_SIZE - 1) / BLOCK_SIZE) };

    for (int i = 0; i < heap_count && allocation.first < 0; i++)
    {
        if (heaps[i].heap && heaps[i].is_for_buffers == is_for_buffers)
        {
            allocation.heap = i;
            allocation.first = find_room(&heaps[i], allocation.count);
        }
    }

    if (allocation.first < 0)
    {
        allocation.heap = add_heap(is_for_buffers);
        allocation.first = 0;
    }

    ID3D12Resource* resource = NULL;

    if (allocation.heap < 0 || FAILED(ID3D12Device_CreatePlacedResource(device, heaps[allocation.heap].heap, (UINT64)allocation.first * BLOCK_SIZE, desc,
        state, NULL, &IID_ID3D12Resource, (void**)&resource)))
    {
        return create_alone(desc, state);
    }

    PoolHeap* heap = &heaps[allocation.heap];
    SDL_memset(&heap->is_used[allocation.first], 1, (size_t)allocation.count);
    heap->used += allocation.count;
    allocation.resource = resource;
    insert_allocation(allocation);
    return resource;
}

// One is kept for each kind : what just left may well come back.
static void release_empty_heaps(int is_for_buffers)
{
    int empty = 0;

    for (int i = 0; i < heap_count; i++)
    {
        if (heaps[i].heap && heaps[i].is_for_buffers == is_for_buffers && heaps[i].used == 0 && ++empty > 1)
        {
            ID3D12Heap_Release(heaps[i].heap);
            heaps[i].heap = NULL;
        }
    }
}

void dx12_pool_release(IUnknown* object)
{
    int slot = find_allocation(object);
    IUnknown_Release(object);

    if (slot >= 0)
    {
        PoolHeap* heap = &heaps[allocations[slot].heap];
        SDL_memset(&heap->is_used[allocations[slot].first], 0, (size_t)allocations[slot].count);
        heap->used -= allocations[slot].count;
        remove_allocation(slot);

        if (heap->used == 0)
        {
            release_empty_heaps(heap->is_for_buffers);
        }
    }
}
