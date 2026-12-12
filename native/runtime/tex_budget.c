/* The texture cache's limit (tex_budget.h). The driver's own numbers decide where it gives them (VK_EXT_memory_budget):
   past nine tenths of what it lets this program have, textures go until it is at eight. Graphics built into the processor
   take the computer's memory, and their driver's budget can be nearly all of it (a phone's, 7.4 of 7.5 GB): a fifth of it
   for textures there at most. Without the driver's numbers (OpenGL, an old driver), half of the GPU's memory, or a sixth of
   the computer's. */
#include <stdio.h>
#include <stdlib.h>
#include "gpu.h"
#include "tex_budget.h"

unsigned g_tex_held, g_tex_packed, g_tex_dropped;
uint64_t g_tex_held_bytes, g_tex_dropped_bytes;

static uint64_t cap_of_shape(int have_budget) {   /* the most the textures may take whatever the driver's budget; 0: none */
    static int forced = -1; static uint64_t limit;
    if (forced < 0) {   /* PWR_TEX_LIMIT_MB=<n>: that many megabytes of textures (tests) */
        const char *e = getenv("PWR_TEX_LIMIT_MB"); forced = e && atoi(e) > 0;
        if (forced) limit = (uint64_t)atoi(e) << 20;
    }
    if (forced) return limit;
    const uint64_t ram = (uint64_t)(memory_gb() * 1073741824.0), floor_ = (uint64_t)384 << 20;
    uint64_t heap = 0, cap = 0; const int integrated = video_gpu_shape(&heap);
    if (integrated == 1) cap = ram / 5;
    else if (!have_budget) cap = heap ? heap / 2 : ram / 6;
    return cap && cap < floor_ ? floor_ : cap;
}

int tex_budget_over(uint64_t bytes, unsigned images, unsigned max_images, uint64_t *drop_bytes, unsigned *drop_images, double *idle_ms) {
    uint64_t used = 0, budget = 0, size = 0;
    const int known = video_gpu_memory(&used, &budget, &size) && budget;
    *drop_bytes = 0; *drop_images = 0;
    *idle_ms = known && used > budget ? 3000 : 10000;
    if (known && used > budget / 10 * 9) *drop_bytes = used - budget / 10 * 8;
    const uint64_t cap = cap_of_shape(known);
    if (cap && bytes > cap) {
        const uint64_t over = bytes - cap / 10 * 9;
        if (over > *drop_bytes) *drop_bytes = over;
    }
    /* each texture is an allocation of its own, and many drivers allow 4096 of them */
    if (max_images && images > max_images / 100 * 65) *drop_images = images - max_images / 100 * 55;
    return *drop_bytes || *drop_images;
}
