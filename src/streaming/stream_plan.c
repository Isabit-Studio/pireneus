#include "streaming/stream_plan.h"

#include <SDL3/SDL.h>

#define MAX_BIAS 16.0f       // levels
#define HIDDEN_RATE 2.0f     // what's out of sight loses this many levels while the rest loses one
#define HYSTERESIS 0.15f     // of a level : what moves back and forth doesn't keep loading and dropping it

uint64_t stream_plan_size(const StreamPlanItem* item, int level)
{
    uint64_t size = 0;

    for (int l = level; l < item->base; l++)
    {
        size += item->sizes[l];
    }

    return size;
}

static int level_at(const StreamPlanItem* item, float bias)
{
    float wanted = item->wanted + bias * (item->is_visible ? 1.0f : HIDDEN_RATE);

    if (wanted >= (float)item->base)
    {
        return item->base;
    }

    int level = wanted > 0.0f ? (int)wanted : 0;
    return level == item->resident - 1 && wanted > (float)level + 1.0f - HYSTERESIS ? item->resident : level;
}

static uint64_t size_at(const StreamPlanItem* items, int count, float bias)
{
    uint64_t size = 0;

    for (int i = 0; i < count; i++)
    {
        size += stream_plan_size(&items[i], level_at(&items[i], bias));
    }

    return size;
}

// The longest unused first.
static int SDLCALL compare_idle(void* context, const void* a, const void* b)
{
    const StreamPlanItem* items = context;
    uint32_t x = items[*(const int*)a].idle;
    uint32_t y = items[*(const int*)b].idle;
    return x > y ? -1 : x < y ? 1 : *(const int*)a - *(const int*)b;
}

float stream_plan(StreamPlanItem* items, int count, uint64_t budget, int* order)
{
    float bias = 0.0f;

    if (size_at(items, count, 0.0f) > budget)
    {
        float low = 0.0f;
        bias = MAX_BIAS;

        for (int step = 0; step < 12; step++) // to a 256th of a level
        {
            float middle = (low + bias) * 0.5f;

            if (size_at(items, count, middle) > budget)
            {
                low = middle;
            }
            else
            {
                bias = middle;
            }
        }
    }

    // What's finer than that stays, if it fits.
    uint64_t size = 0;
    int finer = 0;

    for (int i = 0; i < count; i++)
    {
        items[i].target = level_at(&items[i], bias);
        size += stream_plan_size(&items[i], SDL_min(items[i].target, items[i].resident));

        if (items[i].resident < items[i].target)
        {
            order[finer++] = i;
        }
    }

    if (size > budget)
    {
        SDL_qsort_r(order, (size_t)finer, sizeof(int), compare_idle, items);
    }

    for (int i = 0; i < finer; i++)
    {
        StreamPlanItem* item = &items[order[i]];

        // A level at a time, for as long as it takes.
        for (; item->resident < item->target && size > budget; item->resident++)
        {
            size -= item->sizes[item->resident];
        }

        item->target = item->resident;
    }

    return bias;
}
