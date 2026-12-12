#ifndef TEX_BUDGET_H
#define TEX_BUDGET_H
#include <stdint.h>
/* How much of the texture cache (pica_vk.c, pica_gl.c: the game's textures as drawn and a texture pack's replacements)
   has to go for the GPU's memory to last (#123: every one ever drawn was kept, 5.4 GB after two hours with an HD pack on
   a GPU with 2 GB). bytes, images: what the cache holds now; max_images: how many allocations the driver allows (0: no
   limit). 1: *drop_bytes or *drop_images of it should go, and those not drawn for *idle_ms may. */
int tex_budget_over(uint64_t bytes, unsigned images, unsigned max_images, uint64_t *drop_bytes, unsigned *drop_images, double *idle_ms);
/* the cache's numbers for the log (main.c's memory lines): what it holds, how many of those are a pack's, and what was let go */
extern unsigned g_tex_held, g_tex_packed, g_tex_dropped;
extern uint64_t g_tex_held_bytes, g_tex_dropped_bytes;
/* the RGBA8 bytes of a texture with its mipmaps */
static inline uint64_t tex_bytes_of(uint32_t w, uint32_t h, int levels) { const uint64_t b = (uint64_t)w * h * 4; return levels > 1 ? b + b / 3 : b; }
#endif
