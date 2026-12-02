/* The game's addresses in the running release (release.h). The Japanese game's, from the North American game's,
   as ranges that moved alike: tools/msr/recomp/release_map.py made the table from both games' code. */
#include "release.h"
#include "dump.h"
#include <pthread.h>
#include <stdio.h>

typedef struct { uint32_t lo, hi; int32_t delta; } Range;
static const Range japan[] = {
#include "../../tools/msr/recomp/release_map_japan.inc"
};

uint32_t msr_addr(uint32_t usa) {
    if (g_release != MSR_JAPAN || !usa) return usa;
    size_t lo = 0, hi = sizeof japan / sizeof japan[0];   /* the last range starting at or below usa */
    while (lo < hi) { const size_t mid = (lo + hi) / 2; if (japan[mid].lo <= usa) lo = mid + 1; else hi = mid; }
    if (lo && usa < japan[lo - 1].hi) return (uint32_t)((int64_t)usa + japan[lo - 1].delta);
    {   /* (once for each address) */
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static uint32_t told[64]; static int n;
        int seen = 0;
        pthread_mutex_lock(&lock);
        for (int i = 0; i < n; i++) seen |= told[i] == usa;
        if (!seen && n < 64) told[n++] = usa;
        pthread_mutex_unlock(&lock);
        if (!seen) fprintf(stderr, "release: the Japanese game has no counterpart of %08x (code or data it changed)\n", usa);
    }
    return 0;
}

uint32_t msr_word(uint32_t usa, uint32_t word) {
    if (g_release != MSR_JAPAN || (word & 0x0E000000u) != 0x0A000000u) return word;   /* not B, BL or BLX (immediate) */
    const int blx = (word >> 28) == 0xF;
    const int32_t offset = (int32_t)(word << 8) >> 6 | (blx ? (int32_t)(word >> 23 & 2) : 0);
    const uint32_t at = msr_addr(usa), target = msr_addr(usa + 8 + (uint32_t)offset);
    if (!at || !target) return 0;
    const int32_t moved = (int32_t)(target - at - 8);
    return (word & (blx ? 0xFE000000u : 0xFF000000u)) | (blx ? (uint32_t)(moved & 2) << 23 : 0) | ((uint32_t)moved >> 2 & 0xFFFFFFu);
}
