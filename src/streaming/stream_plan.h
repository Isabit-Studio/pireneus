#ifndef _STREAM_PLAN_H_
#define _STREAM_PLAN_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Which levels of each streamed asset should be in video memory, for what's seen of them to fit in a budget. Only
// arithmetic : asset_streaming.c does what it says.
//
// An asset has levels, the finest first (a texture's mips, a mesh's levels of detail), each of which needs all those after
// it. From `base` on, they're always there.
//
// Everything gets what it shows when that fits. When it doesn't, everything loses as much : half a level, one, two...
// whatever it takes, twice as much for what's out of sight. Nothing is then much blurrier than its surroundings. What's
// finer than it has to be stays for as long as there's room : whoever turns around finds it still there.

typedef struct
{
    const uint32_t* sizes;   // bytes that each level adds
    int base;
    int resident;            // the finest that's there ; <= base
    float wanted;            // the finest that shows ; 1.5 : halfway between the second and the third. >= base : none
    int is_visible;
    uint32_t idle;           // milliseconds since all that's there was last wanted
    int target;              // the result : the finest to have there
} StreamPlanItem;

// Returns how many levels everything lost : 0, unless what's wanted doesn't fit. `budget` : bytes, for the levels before
// `base`. `order` : room for `count` integers.
float stream_plan(StreamPlanItem* items, int count, uint64_t budget, int* order);

// What those from `level` to `base` take, in bytes.
uint64_t stream_plan_size(const StreamPlanItem* item, int level);

#ifdef __cplusplus
}
#endif

#endif // _STREAM_PLAN_H_
