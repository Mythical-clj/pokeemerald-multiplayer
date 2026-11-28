#include "global.h"
#include "random.h"

EWRAM_DATA static u8 sUnknown = 0;
EWRAM_DATA static u32 sRandCount = 0;

// IWRAM common
COMMON_DATA u32 gRngValue = 0;
COMMON_DATA u32 gRng2Value = 0;
COMMON_DATA u32 gAiRngValue = 0;

u16 Random(void)
{
    gRngValue = ISO_RANDOMIZE1(gRngValue);
    sRandCount++;
    return gRngValue >> 16;
}

void SeedRng(u16 seed)
{
    gRngValue = seed;
    sUnknown = 0;
}

void SeedRng2(u16 seed)
{
    gRng2Value = seed;
}

u16 Random2(void)
{
    gRng2Value = ISO_RANDOMIZE1(gRng2Value);
    return gRng2Value >> 16;
}

// The trainers' AI has a stream of its own. Animations draw from the others
// at a different pace on every game, so sharing would make two players'
// battles (and a watcher's replay) pick different moves.
u16 AiRandom(void)
{
    gAiRngValue = ISO_RANDOMIZE1(gAiRngValue);
    return gAiRngValue >> 16;
}
