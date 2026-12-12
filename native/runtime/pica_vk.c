/* Vulkan PICA200 renderer. Vertices are shaded on the CPU (pica_sw.c, worker pool); clipping, rasterization,
 * texturing, lighting, TEV, alpha/depth test and blending run on the GPU (shaders/pica.frag mirrors pica_sw.c).
 *
 * By default the guest vertex shader also runs on the GPU (shaders/pica_vs.vert interprets its bytecode; the CPU
 * only fetches attributes); PWR_VK_CPU_VS=1 uses the CPU interpreter's results instead (reference for A/B checks).
 *
 * Guest memory stays authoritative, because the game reads render targets back (DisplayTransfer to the LCD
 * framebuffers, TextureCopy, sampling a target as a texture):
 *   - draws are recorded as DrawRec and replayed grouped by color target ("seal"), because the game interleaves
 *     draws to its two eye targets and a render pass per switch cost ~27 ms of GPU time per frame. Order per target
 *     is kept; a segment is sealed early when a draw samples a target drawn in it, or when two color targets would
 *     share a depth buffer (their interleaving matters then);
 *   - a batch is one submission holding any number of render passes; it ends at the end of a command list, or
 *     early when a draw samples a texture overlapping a color target drawn in this batch. Ending it: record the
 *     download of every color target drawn in it and submit, without waiting (three batch sets in turn, each with its
 *     own command buffers, rings and fence). A target's newest download is converted back into the tiled guest
 *     framebuffer only when something reads its guest bytes (wb_complete: a GX command over them, a texture or another
 *     target there, the VBlank tick, a save state) or its set comes round again (2026-11-02: waiting for the GPU after
 *     every command list kept 144 FPS at ~120);
 *   - a target is uploaded from guest memory at the start of a batch only when the guest bytes changed since we last
 *     synced them (64-bit hash), e.g. after a MemoryFill clear. Depth is not written back (games here don't read it);
 *     its image stays authoritative until the guest bytes change;
 *   - textures are decoded to RGBA8 on the CPU and cached by (address, size, format), re-checked by hash once per
 *     command list. A texture whose bytes change after it was used in the current batch gets a new image.
 * Fog (mode 5) and stencil (D24S8) as in pica_sw.c. Not yet: gas, procedural textures, cube/shadow/projected textures, logic ops. */
#include "pica_int.h"
#include "runtime.h"
#include "msr/msr.h"
#include <vulkan/vulkan.h>
#include "vk_push.h"
#include "vk_rp.h"
#include "vk_wait.h"
#include "vk_diag.h"
#include "tex_budget.h"
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#ifdef __APPLE__
#include <sys/sysctl.h>   /* pipe_threads: the performance cores */
#endif

#define R(i) pica_regs[i]
VkShaderModule pica_vsgen_module(VkDevice dev);   /* pica_vsgen.c */
/* Presenting with OpenGL (video_gl.c), the PICA renderer is pica_gl.c's: the public functions below forward to it */
#ifdef MSR_OPENGL
#include "pica_gl.h"
#define GL_FWD(value) do { if (pica_gl_on()) return value; } while (0)
#define GL_FWD_VOID(call) do { if (pica_gl_on()) { call; return; } } while (0)
#else
#define GL_FWD(value) ((void)0)
#define GL_FWD_VOID(call) ((void)0)
#endif

int video_vk(VkPhysicalDevice *p, VkDevice *d, VkQueue *q, uint32_t *family);
void video_queue_lock(void);
void video_queue_unlock(void);
VkResult video_queue_submit(uint32_t n, const VkCommandBuffer *cbs, VkFence fence);   /* never waits for presenting (video.c) */
int video_fence_kept(VkFence fence);
void video_fence_submitted(VkFence fence);

static const uint32_t vert_spv[] =
#include "pica.vert.inc"
;
static const uint32_t vs_spv[] =
#include "pica_vs.vert.inc"
;
static const uint32_t frag_spv[] =
#include "pica.frag.inc"
;
static const uint32_t frag_nd_spv[] =   /* same shader without the gl_FragDepth write */
#include "pica_nd.frag.inc"
;
/* the same for the Vulkan 1.1 mode (vk_rp.h: SPIR-V 1.3, discard as such) */
static const uint32_t vert_spv11[] =
#include "pica.vert.11.inc"
;
static const uint32_t vs_spv11[] =
#include "pica_vs.vert.11.inc"
;
static const uint32_t frag_spv11[] =
#include "pica.frag.11.inc"
;
static const uint32_t frag_nd_spv11[] =
#include "pica_nd.frag.11.inc"
;
static const uint32_t frag_simple_spv[] =   /* PWR_VK_DBG=simplefs, in both modes (SPIR-V 1.3) */
#include "pica_simple.frag.inc"
;
/* GPU-cost tests, PWR_VK_DBG (the picture is wrong; the log's GPU times say what the left-out part cost, #37):
   scissor: a 1x1 scissor (no pixels), nodraw: state and descriptors only, half: every second draw, simplefs: a fragment
   shader that only passes the vertex color on (the pixels without pica.frag's shading), nolight: no fragment
   lighting, notex: no texture units (in the specialized pipelines: the generic ones, used while those compile, as ever),
   nofragdepth: no gl_FragDepth write (the world's W-buffered depth is then wrong: what losing the depth test before the
   shader costs; on a Ryzen's integrated Radeon at 4x, 4.2 of 18.4 ms a frame) */
enum { DBG_NONE, DBG_SCISSOR, DBG_NODRAW, DBG_HALF, DBG_SIMPLEFS, DBG_NOLIGHT, DBG_NOTEX, DBG_NOFRAGDEPTH };
static int vk_dbg;
/* the lighting setup in the pipeline key (pica_sc_light), else read from the registers (SC_LNUM bit 31): pica_vk_init */
static int light_spec = 1;

static VkPhysicalDevice phys; static VkDevice dev; static VkQueue queue; static uint32_t qfam;
/* This thread's fences, whose submission video.c may still hold (video_queue_submit): a wait has it submitted first, a
   status counts it as not done, so no fence is used here while the main thread submits it. */
static VkResult gx_fence_wait(VkFence *fence) { video_fence_submitted(*fence); return vk_wait_fences(dev, 1, fence); }
static int gx_fence_done(VkFence fence) { return !video_fence_kept(fence) && vkGetFenceStatus(dev, fence) == VK_SUCCESS; }
static VkCommandPool cpool; static VkCommandBuffer cb_up, cb_draw; static VkFence fence;
/* a batch is submitted in parts (see kick()): each part has its own upload and draw command buffers */
#define MAX_PARTS 32
static VkCommandBuffer cb_part[MAX_PARTS][2]; static int part;
static VkDescriptorSetLayout dsl; static VkPipelineLayout playout; static VkShaderModule vs_mod, vsi_mod, fs_mod, fs_nd_mod;
static int gpu_vs = 1;
/* Two things Azahar does on phones' drivers (init):
   static_ds: the depth, stencil and culling state baked into the pipelines (the pipeline key's ds), not set as Vulkan
   1.3's extended dynamic state, which Azahar leaves off on ARM's and Qualcomm's drivers as broken (vk_instance.cpp).
   On in the Vulkan 1.1 mode (its render passes need it anyway) and on ARM's driver (#52: Mali-G57, black screen).
   PWR_VK_STATIC_DS=1 or 0 forces it either way (A/B, e.g. on Adreno).
   no_interp: a draw whose translated vertex shader (pica_vsgen.c) or its pipeline is not ready yet is shaded on the
   CPU, not by the vertex-shader interpreter on the GPU (pica_vs.vert: a 65,536-step loop over dynamically indexed
   register arrays, a shader old Adreno compilers choke on: #53, an Adreno 640 crashing at the first new draws). Azahar
   has no GPU interpreter at all. On Android; PWR_VK_GPU_INTERP=1 or 0 forces it either way. */
extern int g_vk_driver_id;   /* video.c */
extern uint32_t g_vk_driver_version;   /* video.c */
static int static_ds, no_interp;
/* The depth targets' format (init): D32_SFLOAT_S8_UINT where the GPU has it, else D24_UNORM_S8_UINT (Adreno 6xx has
   only that one with stencil, and Azahar uses it there), else D32_SFLOAT without the stencil test. Up to 2.0.8 a GPU
   without D32S8 went straight to D32_SFLOAT: #53, an Adreno 640 (Vulkan 1.1 mode) crashed in vkCreateFramebuffer at the
   first pass with such a depth attachment, and the game's stencil test was off there. depth_d24: the depth aspect's
   bytes are 24-bit unsigned in 32 (the top byte unused), not a float (surf_upload_, surf_detile). */
static VkFormat depth_format;
static int has_stencil, depth_d24; static VkImageAspectFlags ds_aspect;
static int depth_blit;   /* the depth format can be blitted: a depth target is written back from a 1x copy (nearest) */
static int state = -1;   /* -1 unknown, 0 off, 1 on */
static int vtrace;       /* PWR_VK_TRACE=1: log target uploads and fills */
static int q_res = 1, q_aniso = 1;   /* video.c settings: 3D internal resolution, anisotropic filtering (1 = off) */
static int cur_scale = 1;            /* render targets are cur_scale times their guest size (q_res, applied between batches) */
#define NSCAN_CB 4   /* scan-out copies (below), two a frame (top and bottom screen): each its command buffer and fence in turn */
static VkCommandBuffer cb_scans[NSCAN_CB]; static VkFence scan_fences[NSCAN_CB]; static int scan_used[NSCAN_CB], scan_next;

/* ---------------- memory ---------------- */
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *ptr; VkDeviceSize size, used; int noncoherent, uncached; } Ring;
static VkDeviceSize nc_atom;   /* nonCoherentAtomSize: what an invalidated range is rounded to */
static int ring_init(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage, int cached) {
    memset(r, 0, sizeof *r);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
    if (vkCreateBuffer(dev, &bi, NULL, &r->buf)) return -1;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, r->buf, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    /* CPU reads (downloads) need cached memory: reads from write-combined or uncached memory are very slow. (3DNewLand #15) Mali
       drivers offer cached memory only without coherence: taken then, its downloads invalidated by hand before they are
       read (dl_invalidate). Before, such a phone read its downloads from uncached memory: 15-19 ms of the GX thread a
       frame went to the write-backs (0.2-0.5 ms on a PC at 9x). PWR_VK_DL_MEM=uncached / noncoherent: as such a GPU. */
    if (cached) {
        static int force = -1;
        if (force < 0) { const char *e = getenv("PWR_VK_DL_MEM"); force = !e ? 0 : !strcmp(e, "uncached") ? 1 : !strcmp(e, "noncoherent") ? 2 : 0; }
        const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, hc = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, hk = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        uint32_t t = force ? UINT32_MAX : mem_type(mr.memoryTypeBits, hv | hc | hk);
        if (t != UINT32_MAX) ai.memoryTypeIndex = t;
        else if (force != 1 && (t = mem_type(mr.memoryTypeBits, hv | hk)) != UINT32_MAX) { ai.memoryTypeIndex = t; r->noncoherent = 1; }
        else if (force == 1) {   /* (the test: a host-visible type without the cached bit, if the GPU has one) */
            VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
            for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
                if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & (hv | hc | hk)) == (hv | hc)) { ai.memoryTypeIndex = i; break; }
        }
        { VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
          r->uncached = ai.memoryTypeIndex < mp.memoryTypeCount && !(mp.memoryTypes[ai.memoryTypeIndex].propertyFlags & hk); }
        if (force == 2) r->noncoherent = 1;   /* (coherent memory, invalidated anyway: the calls are checked on any GPU) */
        if (!nc_atom) { VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceProperties(phys, &dp); nc_atom = dp.limits.nonCoherentAtomSize ? dp.limits.nonCoherentAtomSize : 1; }
        static int said;
        if (!said) {
            said = 1;
            VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
            const VkMemoryPropertyFlags f = ai.memoryTypeIndex < mp.memoryTypeCount ? mp.memoryTypes[ai.memoryTypeIndex].propertyFlags : 0;
            fprintf(stderr, "pica_vk: downloads (write-backs) in %s memory (type %u)%s\n", (f & hk) ? "cached" : "uncached", ai.memoryTypeIndex,
                    !(f & hk) ? ": the GPU has no cached host memory for them (each is copied out whole before it is read)"
                    : r->noncoherent ? (f & hc ? ", invalidated by hand (PWR_VK_DL_MEM test)" : ", not coherent: invalidated by hand before each is read") : "");
        }
    }
    if (vkAllocateMemory(dev, &ai, NULL, &r->mem) || vkBindBufferMemory(dev, r->buf, r->mem, 0)) return -1;
    if (vkMapMemory(dev, r->mem, 0, size, 0, (void **)&r->ptr)) return -1;
    r->size = size; r->used = 0; return 0;
}
/* the CPU is about to read [off, off + len) of a download ring the GPU wrote (its batch's fence waited for): from memory
   that is not coherent, its cache lines are dropped first (rounded out to the atom, or to the end of the mapping) */
static void dl_invalidate(VkDeviceMemory mem, VkDeviceSize mapped, VkDeviceSize off, VkDeviceSize len) {
    const VkDeviceSize a = nc_atom ? nc_atom : 1, o = off / a * a, e = (off + len + a - 1) / a * a;
    VkMappedMemoryRange mr = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mem, .offset = o, .size = e >= mapped ? VK_WHOLE_SIZE : e - o };
    vkInvalidateMappedMemoryRanges(dev, 1, &mr);
}
static void ring_free(Ring *r) {   /* (also a ring_init that failed part of the way) */
    if (r->ptr) vkUnmapMemory(dev, r->mem);
    if (r->buf) vkDestroyBuffer(dev, r->buf, NULL);
    if (r->mem) vkFreeMemory(dev, r->mem, NULL);
    memset(r, 0, sizeof *r);
}
/* A set's download ring at internal resolution S: 8 MB (color targets come down at 1x, depth too where its format can
   be blitted), plus room for two depth targets (400x240, 4 + 1 bytes a pixel) at S where it cannot: 104 MB at 10x.
   Sized for the resolution in use (rescale makes them again), not for 10x from the start: on a phone, where the GPU's
   memory is the device's, twelve sets of 104 MB took 1.2 GB before the game drew anything (#66: a phone with 12 GB ran
   out of memory and froze). */
static VkDeviceSize dl_size(int S) { return (8u << 20) + (depth_blit ? 0 : (VkDeviceSize)2 * 400 * 240 * 5 * (VkDeviceSize)(S * S)); }
/* space in a ring for this batch, or UINT64_MAX when full (caller flushes and retries) */
static VkDeviceSize ring_alloc(Ring *r, VkDeviceSize n, VkDeviceSize align) {
    VkDeviceSize o = (r->used + align - 1) / align * align;
    if (o + n > r->size) return UINT64_MAX;
    r->used = o + n; return o;
}
static Ring vbuf, ibuf, ubuf, lbuf, upbuf, dlbuf, abuf, pbuf;   /* abuf: vertex attributes, pbuf: shader programs */
static Ring *const set_ring_ptr[8] = { &vbuf, &ibuf, &ubuf, &lbuf, &upbuf, &dlbuf, &abuf, &pbuf };

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; } Img;
static int img_create_mip(Img *im, uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(dev, &ci, NULL, &im->img)) return -1;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im->img, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &im->mem) || vkBindImageMemory(dev, im->img, im->mem, 0)) return -1;
    im->view = VK_NULL_HANDLE;   /* copies and blits only (the 1x read-back images): no view (it needs a view usage) */
    if (!(usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) return 0;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .subresourceRange = { aspect, 0, levels, 0, 1 } };
    return vkCreateImageView(dev, &vi, NULL, &im->view) ? -1 : 0;
}
static int img_create(Img *im, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    return img_create_mip(im, w, h, 1, fmt, usage, aspect);
}
/* Batch sets: a batch is submitted without waiting, so twelve sets of command buffers, rings and fences take turns (a
   frame is about 10 batches; with six, a GPU running behind for a moment held the GX worker up to 4 ms, a frame missed at
   144 FPS); a set is used again once its last batch has finished (set_next). The rings above are the current set's. */
#define NSETS 12
#define MAX_SBUF 64
typedef struct {
    VkCommandBuffer cb[MAX_PARTS][2]; VkFence fence; int in_flight;
    VkQueryPool qp;   /* the batch's GPU time (start, end), then each pass's (PQ_MAX at most), read when the set comes round again */
    uint8_t npq, pq_depth[64];   /* passes timed; whether each used its depth attachment */
    Ring rings[8];
    Img dead[512]; int ndead;   /* images let go while it was current: destroyed once its next batch has finished */
    VkBuffer dbuf[8]; VkDeviceMemory dmem[8]; int ndbuf;   /* one-off upload buffers (up_alloc), likewise */
    VkBuffer sbuf[MAX_SBUF]; VkDeviceMemory smem[MAX_SBUF]; int nsbuf;   /* texture packs' staging buffers (stage_make), likewise */
    VkPushArena push;   /* its draws' descriptor sets where the device has no push descriptors (vk_push.c), likewise */
} BatchSet;
static BatchSet sets[NSETS]; static int cur_set;
static void img_destroy(Img *im) {
    if (g_vk_rp) vk_rp_forget(im->view);   /* the Vulkan 1.1 mode's framebuffers made with it */
    vkDestroyImageView(dev, im->view, NULL); vkDestroyImage(dev, im->img, NULL); vkFreeMemory(dev, im->mem, NULL);
}
static void sets_idle(void);
static void img_retire(Img *im) {
    BatchSet *b = &sets[cur_set];
    if (b->ndead == 512) sets_idle();
    b->dead[b->ndead++] = *im; memset(im, 0, sizeof *im);
}
static void set_free_dead(BatchSet *b) {
    for (int i = 0; i < b->ndead; i++) img_destroy(&b->dead[i]);
    b->ndead = 0;
    for (int i = 0; i < b->ndbuf; i++) { vkDestroyBuffer(dev, b->dbuf[i], NULL); vkFreeMemory(dev, b->dmem[i], NULL); }
    b->ndbuf = 0;
    for (int i = 0; i < b->nsbuf; i++) { vkDestroyBuffer(dev, b->sbuf[i], NULL); vkFreeMemory(dev, b->smem[i], NULL); }
    b->nsbuf = 0;
}

/* where a command list's time goes: main.c's GX line in the log (always, #37: ~550 clock readings a frame, ~20 us), and
   gsp.c's PWR_GX_STATS lines */
unsigned long long g_prof_hash_ns, g_prof_wb_ns, g_prof_flush_ns, g_prof_draw_ns, g_prof_list_ns, g_prof_fence_ns, g_prof_tex_ns;
uint64_t prof_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t hash_mem_(uint32_t addr, uint32_t size);
static uint64_t hash_mem(uint32_t addr, uint32_t size) { uint64_t t0 = prof_ns(), h = hash_mem_(addr, size); g_prof_hash_ns += prof_ns() - t0; return h; }
static uint64_t hash_bytes(const uint8_t *p, uint32_t size);
static uint64_t hash_mem_(uint32_t addr, uint32_t size) { return hash_bytes(g_mem + addr, size); }
static uint64_t hash_bytes(const uint8_t *p, uint32_t size) {
    /* four independent lanes: one multiply chain was latency-bound (~1.5 bytes per cycle) */
    uint64_t h[4] = { 0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
    uint32_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int l = 0; l < 4; l++) { uint64_t v; memcpy(&v, p + i + 8 * l, 8); h[l] = (h[l] ^ v) * 0x100000001B3ull; h[l] ^= h[l] >> 29; }
    uint64_t r = h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
    for (; i < size; i++) r = (r ^ p[i]) * 0x100000001B3ull;
    return r;
}
/* (#37) A cached texture, target or copy is hashed again only when something wrote one of its pages after its last hash
   (runtime.c: the game's cache flushes, GX commands, file reads, our write-backs): before, each was hashed again in every
   command list that used it. gen 0: never hashed, always checked. PWR_VK_HASH_CHECK=1: hashed anyway, and a change no
   tracked write explains is logged (and taken). */
unsigned long long g_vk_hash_bytes, g_vk_hash_skipped;   /* bytes hashed, and bytes a check did not need to hash (main.c) */
static uint64_t hash_note(uint32_t addr, uint32_t size, uint32_t *gen) { *gen = rt_mem_gen(); g_vk_hash_bytes += size; return hash_mem(addr, size); }
/* the guest bytes of [addr, addr + size) differ from *hash: then *hash is theirs (with *gen) */
static int hash_check(void) { static int on = -1; if (on < 0) on = getenv("PWR_VK_HASH_CHECK") != NULL; return on; }
static int bytes_changed(uint32_t addr, uint32_t size, uint64_t *hash, uint32_t *gen, const char *what) {
    const int check = hash_check();
    const uint32_t g = rt_mem_gen();
    if (*gen && !rt_mem_written_since(addr, addr + size, *gen)) {
        g_vk_hash_skipped += size;
        if (check) {
            const uint64_t h = hash_mem(addr, size);
            if (h != *hash) {
                static int told; if (told++ < 50) fprintf(stderr, "pica_vk: hash check: the %s at %08x (%u bytes) changed without a write the tracking saw\n", what, addr, size);
                *hash = h; *gen = g; return 1;
            }
        }
        *gen = g; return 0;
    }
    g_vk_hash_bytes += size;
    const uint64_t h = hash_mem(addr, size);
    *gen = g;
    if (h == *hash) return 0;
    *hash = h; return 1;
}

/* ---------------- batch / command buffers ---------------- */
/* a call that can wait, as the GX thread's stage while it runs (gpu.h: the watchdog and the crash report) */
#define GX_WAIT(what, call) do { const char *was_ = stage_set(STAGE_GX, what); call; stage_set(STAGE_GX, was_); } while (0)
static int recording;
static int st_valid;   /* the dynamic state of the open draw command buffer is known (cleared when it begins) */
static int seal_before_draw;   /* set by tex_get: this draw samples a target drawn in the open segment */
static uint32_t lut_uploaded_version = UINT32_MAX; static VkDeviceSize lut_off;   /* LUT copy in this batch's ring */
static uint32_t prog_uploaded_version = UINT32_MAX; static VkDeviceSize prog_off;  /* same for the vertex shader program */
unsigned long long g_vk_draws, g_vk_batches, g_vk_uploads, g_vk_tex_uploads, g_vk_passes, g_vk_gpu_us, g_vk_wait_us, g_vk_flush_us, g_vk_verts, g_vk_idx;
/* the GPU time of passes whose draws use their depth attachment (the scene), of the others (full-screen effects: their
   depth attachment neither loaded nor stored where the device can), and how many of those (main.c's 2 s line) */
unsigned long long g_vk_gpu_depth_us, g_vk_gpu_flat_us, g_vk_passes_flat;
#define PQ_MAX 48
extern int g_vk_attachment_none;   /* video.c: VK_ATTACHMENT_LOAD_OP_NONE and STORE_OP_NONE can be used */
/* one command list's costs, for the "slow list" report in pica_vk_flush (lists of 50 ms and more) */
static struct { double t0, pipe_ms, tex_ms, surf_ms, vs_ms; unsigned pipes, texs, surfs, vss; unsigned long long draws0, passes0; } bs;
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
static VkQueryPool qpool; static float ts_period;
static uint32_t batch_no, list_no = 1;   /* list_no: bumped at every flush; guest bytes are re-checked once per value */
static void barrier_all(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst, VkAccessFlags da) {
    VkMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da };
    vkCmdPipelineBarrier(cb, src, dst, 0, 1, &b, 0, NULL, 0, NULL);
}
/* Done words (#117, from Nikguy321): a word the GPU writes at the end of each batch, and of each read-back of the bottom
   screen, so that the checks which must never wait (pica_vk_sync_ready at the VBlank, pica_vk_bottom_pixels) ask the
   driver about a fence only once the GPU has got that far. Turnip before Mesa 26.3 (e984ef29, "tu/kgsl: Prevent
   indefinite wait times for 0 timeout waits") turns vkGetFenceStatus into a KGSL wait with no timeout, which KGSL takes
   as one without end: the check then waited for the GPU at every VBlank, holding the GSP's lock (on an AYN Thor at 5x
   6.5 ms each, 51 of 60 FPS; 0.03 ms and 56 with the words, the GPU's own limit there). The fence stays the guarantee.
   Every Turnip gets them (its builds name no Mesa version that tells); PWR_VK_DONE_WORDS=0 / 1: none, or on any driver.
   A word has 64 bytes to itself, filled whole: Turnip is slower at a part of a cache line. */
#define DONE_SIZE 64u
#define NDONE (NSETS + NSCAN_CB)
static Ring done_ring; static int done_words;
static uint32_t done_no[NDONE], scan_done_seq;   /* the number each is to hold: the batch's, or the read-back's */
static int done_reached(int slot) { return !done_words || *(volatile const uint32_t *)(const void *)(done_ring.ptr + DONE_SIZE * (unsigned)slot) == done_no[slot]; }
/* into the commands, after all the earlier ones; the caller's barrier from the transfer stage to the host follows */
static void done_write(VkCommandBuffer cb, int slot, uint32_t v) {
    if (!done_words) return;
    barrier_all(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdFillBuffer(cb, done_ring.buf, DONE_SIZE * (VkDeviceSize)slot, DONE_SIZE, v);
    done_no[slot] = v;
}
static void done_init(void) {
    const char *e = getenv("PWR_VK_DONE_WORDS");
    /* (a Turnip build that calls itself Qualcomm's driver: that one's versions are 512 and up) */
    const int turnip = g_vk_driver_id == VK_DRIVER_ID_MESA_TURNIP ||
                       (g_vk_driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY && VK_VERSION_MAJOR(g_vk_driver_version) < 100);
    if (!(e ? atoi(e) != 0 : turnip)) return;
    if (ring_init(&done_ring, DONE_SIZE * NDONE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0)) { ring_free(&done_ring); return; }
    memset(done_ring.ptr, 0, DONE_SIZE * NDONE);   /* (batches and read-backs count from 1) */
    done_words = 1;
    fprintf(stderr, "pica_vk: fences asked about only once the GPU has written its word (#117)\n");
}
static void to_general(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1 } };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static double tex_now;   /* this batch's start (ms): when the textures it draws with were last used */
static void tex_trim(void);
static void begin_batch(void) {
    if (recording) return;
    vbuf.used = ibuf.used = ubuf.used = lbuf.used = upbuf.used = dlbuf.used = abuf.used = pbuf.used = 0;
    lut_uploaded_version = prog_uploaded_version = UINT32_MAX;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    part = 0; cb_up = cb_part[0][0]; cb_draw = cb_part[0][1];
    vkResetCommandBuffer(cb_up, 0); vkBeginCommandBuffer(cb_up, &bi);
    if (sets[cur_set].qp) { vkCmdResetQueryPool(cb_up, sets[cur_set].qp, 0, 2 + 2 * PQ_MAX); vkCmdWriteTimestamp(cb_up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, sets[cur_set].qp, 0); }
    sets[cur_set].npq = 0;
    vkResetCommandBuffer(cb_draw, 0); vkBeginCommandBuffer(cb_draw, &bi);
    st_valid = 0;
    recording = 1; batch_no++;
    vk_mark(cb_up, VKM_UPLOAD, batch_no); vk_mark(cb_draw, VKM_BATCH, batch_no);   /* (vk_diag.h) */
    memset(&bs, 0, sizeof bs); bs.t0 = tex_now = now_ms(); bs.draws0 = g_vk_draws; bs.passes0 = g_vk_passes;
    tex_trim();
}

/* ---------------- render targets ---------------- */
typedef struct { uint32_t addr, w, h; int fmt, depth; Img im; uint64_t hash; uint32_t hgen; int synced; uint32_t dirty_batch, checked_list, last_batch, seg_id; void *seg_color; VkDeviceSize dl_off;
                 int pending_clear; uint8_t clear_px[4], clear_st; Img down; int sub; uint32_t use_seq, frame_last, frames;
                 int read_back;
                 int fill_lazy; uint32_t fill_value, fill_width, fill_phase;
                 int wb_pending, wb_set; const uint8_t *wb_ptr; int wb_scale;
                 VkDeviceSize dl_len; VkDeviceMemory wb_mem; VkDeviceSize wb_off, wb_len, wb_map; int wb_nc, wb_uc; } Surf;   /* wb_scale: a depth download's scale */   /* a download not yet in guest memory: in set wb_set's ring */   /* read_back: a depth target whose bytes the game copies (GX), written back too */   /* clear_px: RGBA8, or float depth; clear_st: stencil;
                                                                          down: guest-size copy for write-back when cur_scale > 1;
                                                                          sub: a depth window into a larger depth target (see depth_window);
                                                                          frames: game frames in a row it was drawn to, up to frame_last */
#define MAX_SURF 64
static Surf surfs[MAX_SURF]; static int nsurf;
static Surf *cur_c, *cur_d;

static const uint8_t mx[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
static inline uint32_t fb_off(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bpp) {
    y = h - 1 - y;
    return (mx[x & 7] + my[y & 7] + (x & ~7u) * 8 + (y & ~7u) * w) * bpp;
}
static uint32_t surf_bpp(const Surf *s) {
    static const uint32_t cb[5] = { 4, 3, 2, 2, 2 }, db[4] = { 2, 3, 3, 4 };
    return s->depth ? db[s->fmt & 3] : cb[s->fmt < 5 ? s->fmt : 0];
}
static uint32_t surf_size(const Surf *s) { return s->w * s->h * surf_bpp(s); }

static void wb_complete(Surf *s);
static Surf *surf_get(uint32_t addr, uint32_t w, uint32_t h, int fmt, int depth) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s->depth == depth && !s->sub) return s;
    }
    /* surfaces of different sizes may share an address (the game reuses one depth buffer for several passes); each
       keeps its own image and is kept coherent through the guest bytes' hash. When full, evict the least recently used. */
    Surf *s = NULL;
    if (nsurf < MAX_SURF) s = &surfs[nsurf++];
    else {
        for (int i = 0; i < nsurf; i++) {
            Surf *c = &surfs[i];
            if (c == cur_c || c == cur_d || c->dirty_batch == batch_no) continue;
            if (!s || c->last_batch < s->last_batch) s = c;
        }
        if (!s) return NULL;
        wb_complete(s);
        img_retire(&s->im); if (s->down.img) img_retire(&s->down);
    }
    memset(s, 0, sizeof *s);
    s->addr = addr; s->w = w; s->h = h; s->fmt = fmt; s->depth = depth;
    uint32_t S = (uint32_t)cur_scale;
    if (!depth && S > 1) {
        img_create(&s->down, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        to_general(cb_up, s->down.img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    w *= S; h *= S;   /* the image; s->w/h stay the guest size */
    if (depth) img_create(&s->im, w, h, depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ds_aspect);
    else img_create(&s->im, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    to_general(cb_up, s->im.img, depth ? ds_aspect : VK_IMAGE_ASPECT_COLOR_BIT);
    return s;
}

/* one guest pixel -> RGBA8 (color) or float (depth) */
static void decode_px(const Surf *s, const uint8_t *p, uint8_t *o) {
    uint32_t v;
    if (s->depth) {
        float z = s->fmt == 0 ? (float)(p[0] | p[1] << 8) / 65535.f : (float)(p[0] | p[1] << 8 | p[2] << 16) / 16777215.f;
        memcpy(o, &z, 4); return;
    }
    switch (s->fmt) {
    case 0: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    case 1: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case 2: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 6 & 31) * 255 / 31); o[2] = (uint8_t)((v >> 1 & 31) * 255 / 31); o[3] = (v & 1) ? 255 : 0; break;
    case 3: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 5 & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
    default: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)((v >> 8 & 15) * 17); o[2] = (uint8_t)((v >> 4 & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break;
    }
}

/* GX MemoryFill over exactly a known target: the next batch clears the image on the GPU instead of uploading. Its bytes
   are the fill's value (width bytes from start, little-endian), so their hash is made from that only when a check needs
   it (surf_fill_hash, #37): the scene's targets are filled every frame and mostly written back before any check. */
void pica_vk_filled(uint32_t start, uint32_t end, uint32_t value, uint32_t width) {
    GL_FWD_VOID(pica_gl_filled(start, end));
    if (state != 1) return;
    if (vtrace) fprintf(stderr, "vk: fill %08x-%08x\n", start, end);
    const uint32_t written = width ? start + (end - start) / width * width : start;   /* (gsp.c memory_fill: whole values) */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr < start || s->addr + surf_size(s) > end) continue;   /* the fill covers the whole surface */
        decode_px(s, g_mem + s->addr, s->clear_px);
        s->clear_st = s->depth && s->fmt == 3 ? g_mem[s->addr + 3] : 0;   /* D24S8: stencil in the top byte */
        s->pending_clear = 1; s->synced = 1;
        if (width >= 2 && width <= 4 && s->addr + surf_size(s) <= written) {
            s->fill_lazy = 1; s->fill_value = value; s->fill_width = width; s->fill_phase = (s->addr - start) % width; s->hgen = rt_mem_gen();
        } else { s->fill_lazy = 0; s->hash = hash_note(s->addr, surf_size(s), &s->hgen); }
    }
}
/* a filled target's hash, from the fill's value */
static void surf_fill_hash(Surf *s) {
    if (!s->fill_lazy) return;
    s->fill_lazy = 0;
    const uint32_t n = surf_size(s);
    uint8_t *b = malloc(n);
    if (!b) { s->hash = 0; s->hgen = 0; return; }   /* (checked against the bytes: taken as changed) */
    for (uint32_t i = 0; i < n && i < 12; i++) b[i] = (uint8_t)(s->fill_value >> (8 * ((s->fill_phase + i) % s->fill_width)));
    for (uint32_t k = 12; k < n; k *= 2) memcpy(b + k, b, k < n - k ? k : n - k);   /* (12 bytes: a whole number of 2, 3 or 4) */
    g_vk_hash_bytes += n; s->hash = hash_bytes(b, n);
    free(b);
}

/* space for an upload in this batch: the upload ring, or for a big one (a target at a high internal resolution: 38 MB
   at 10x) a buffer of its own, destroyed once the batch has finished; NULL when the ring is full */
static uint8_t *up_alloc(VkDeviceSize n, VkBuffer *buf, VkDeviceSize *off) {
    if (n <= upbuf.size / 2) {
        *off = ring_alloc(&upbuf, n, 16);
        if (*off == UINT64_MAX) return NULL;
        *buf = upbuf.buf; return upbuf.ptr + *off;
    }
    BatchSet *b = &sets[cur_set];
    if (b->ndbuf == 8) return NULL;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VkBuffer vb; VkDeviceMemory mem; uint8_t *ptr;
    if (vkCreateBuffer(dev, &bi, NULL, &vb)) return NULL;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, vb, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &mem)) { vkDestroyBuffer(dev, vb, NULL); return NULL; }
    if (vkBindBufferMemory(dev, vb, mem, 0) || vkMapMemory(dev, mem, 0, n, 0, (void **)&ptr)) { vkDestroyBuffer(dev, vb, NULL); vkFreeMemory(dev, mem, NULL); return NULL; }
    b->dbuf[b->ndbuf] = vb; b->dmem[b->ndbuf] = mem; b->ndbuf++;
    *buf = vb; *off = 0; return ptr;
}

/* guest bytes -> image, through the upload ring (recorded in cb_up, which runs before cb_draw) */
static int surf_upload_(Surf *s);
static int surf_upload(Surf *s) { double t = now_ms(); int r = surf_upload_(s); bs.surf_ms += now_ms() - t; bs.surfs++; return r; }
static int surf_upload_(Surf *s) {
    uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (vtrace) fprintf(stderr, "vk: upload %s %08x %ux%u fmt%d size %x (synced %d)\n", s->depth ? "depth" : "color", s->addr, w, h, s->fmt, surf_size(s), s->synced);
    uint32_t S = (uint32_t)cur_scale, W = w * S;   /* higher internal resolution: each guest pixel fills S x S image pixels */
    VkBuffer ub; VkDeviceSize off;
    uint8_t *d = up_alloc((VkDeviceSize)w * h * 4 * S * S, &ub, &off);
    if (!d) return -1;
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        uint8_t px[4]; const uint8_t *p = g_mem + s->addr + fb_off(x, y, w, h, bpp);
        if (s->depth && depth_d24) {   /* D24_UNORM_S8_UINT's depth aspect: 24 bits in 32 (D16's scaled to 24) */
            uint32_t v = s->fmt == 0 ? (uint32_t)(((uint64_t)(p[0] | p[1] << 8) * 16777215u + 32767u) / 65535u) : (uint32_t)(p[0] | p[1] << 8 | p[2] << 16);
            memcpy(px, &v, 4);
        } else decode_px(s, p, px);
        for (uint32_t j = 0; j < S; j++) for (uint32_t i = 0; i < S; i++) memcpy(d + ((size_t)(y * S + j) * W + x * S + i) * 4, px, 4);
    }
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, h * S, 1 } };
    vkCmdCopyBufferToImage(cb_up, ub, s->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    if (s->depth && has_stencil) {   /* stencil aspect: the top byte of D24S8 pixels, 0 for the other depth formats */
        VkBuffer sb; VkDeviceSize so;
        uint8_t *sd = up_alloc((VkDeviceSize)w * h * S * S, &sb, &so);
        if (!sd) return -1;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            uint8_t v = s->fmt == 3 ? g_mem[s->addr + fb_off(x, y, w, h, bpp) + 3] : 0;
            for (uint32_t j = 0; j < S; j++) memset(sd + (size_t)(y * S + j) * W + x * S, v, S);
        }
        VkBufferImageCopy sc = { .bufferOffset = so, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { W, h * S, 1 } };
        vkCmdCopyBufferToImage(cb_up, sb, s->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &sc);
    }
    s->hash = hash_note(s->addr, surf_size(s), &s->hgen); s->fill_lazy = 0; s->synced = 1; g_vk_uploads++;
    return 0;
}

/* image (downloaded to dlbuf) -> guest bytes */
/* a write-back's bytes are in guest memory: what else is cached over them sees the write, the target its own hash */
static void surf_written(Surf *s) { rt_mem_written(s->addr, s->addr + surf_size(s)); s->hash = hash_note(s->addr, surf_size(s), &s->hgen); s->fill_lazy = 0; s->synced = 1; }
/* a download -> the guest's tiled layout at dst (guest memory: to_guest, which also notes its hash) */
static void surf_detile(Surf *s, const uint8_t *src, uint8_t *dst, int to_guest) {
    uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (s->depth) {   /* depth (a float, or 24 bits in 32: depth_d24) + stencil bytes after it, at the download's scale -> D16 / D24 / D24S8 */
        uint32_t S = (uint32_t)(s->wb_scale > 0 ? s->wb_scale : cur_scale), W = w * S;
        const uint8_t *st = src + (size_t)W * h * S * 4;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            size_t k = (size_t)y * S * W + (size_t)x * S;
            uint8_t *q = dst + fb_off(x, y, w, h, bpp);
            uint32_t v;
            if (depth_d24) {
                uint32_t d; memcpy(&d, src + k * 4, 4); d &= 0xFFFFFFu;
                v = s->fmt == 0 ? (uint32_t)(((uint64_t)d * 65535u + 8388607u) / 16777215u) : d;
            } else {
                float z; memcpy(&z, src + k * 4, 4);
                z = z < 0 ? 0 : z > 1 ? 1 : z;
                v = (uint32_t)(z * (s->fmt == 0 ? 65535.f : 16777215.f) + .5f);
            }
            q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8);
            if (s->fmt != 0) q[2] = (uint8_t)(v >> 16);
            if (s->fmt == 3) q[3] = has_stencil ? st[k] : 0;
        }
        if (to_guest) surf_written(s);
        return;
    }
    {   /* PWR_VK_DUMPSURF=<hex addr>[,<hex addr>] or all (every FCRAM target): write that target to surf_<addr>.ppm (rgb) and _a.pgm (alpha), top row first */
        static char *dl = (char *)1; if (dl == (char *)1) dl = getenv("PWR_VK_DUMPSURF");
        char key[16]; snprintf(key, sizeof key, "%08x", s->addr);
        if (to_guest && dl && (strstr(dl, key) || (!strcmp(dl, "all") && !s->depth && (s->addr < 0x1f000000u)))) {   /* "all": FCRAM targets */
            /* written under a temporary name and renamed, so a run killed mid-write leaves the previous complete dump */
            static int seq_mode = -1; static unsigned seq, seq_cap = 300; if (seq_mode < 0) { const char *e = getenv("PWR_VK_DUMPSURF_SEQ"); seq_mode = e != NULL; if (e && atoi(e) > 1) seq_cap = (unsigned)atoi(e); }   /* every write-back to its own file, up to 300 */
            char fn[80], gn[80], kname[32]; snprintf(kname, sizeof kname, seq_mode ? "%s_%03u_%ux%u" : "%s", key, seq, w, h);
            { extern unsigned g_gsp_top_swaps; static long from = -2; if (from == -2) { const char *e = getenv("PWR_VK_DUMPSURF_FROM"); from = e ? atol(e) : 0; } if ((long)g_gsp_top_swaps < from) goto dump_done; }
            if (seq_mode && seq++ >= seq_cap) goto dump_done;
            snprintf(fn, sizeof fn, "surf_%s.ppm.tmp", kname); FILE *f = fopen(fn, "wb");
            snprintf(gn, sizeof gn, "surf_%s_a.pgm.tmp", kname); FILE *g = fopen(gn, "wb");
            if (f && g) {
                fprintf(f, "P6 %u %u 255\n", w, h); fprintf(g, "P5 %u %u 255\n", w, h);
                for (uint32_t y = h; y-- > 0;) for (uint32_t x = 0; x < w; x++) { fwrite(src + ((size_t)y * w + x) * 4, 1, 3, f); fputc(src[((size_t)y * w + x) * 4 + 3], g); }
            }
            if (f) fclose(f); if (g) fclose(g);
            if (f && g) {
                char d[80]; snprintf(d, sizeof d, "surf_%s.ppm", kname); rename(fn, d);
                snprintf(d, sizeof d, "surf_%s_a.pgm", kname); rename(gn, d);
            }
        }
        dump_done:;
    }
    if (!(w & 7) && !(h & 7) && (s->fmt == 0 || s->fmt == 1)) {
        /* RGBA8/RGB8 targets (the eye and display targets, every frame): walk the guest tiles in memory order with the
           in-tile offsets precomputed, instead of fb_off per pixel */
        static uint8_t ox[64], oy[64];
        if (!oy[63]) for (int i = 0; i < 64; i++) { ox[i] = (uint8_t)((i & 1) | (i >> 1 & 2) | (i >> 2 & 4)); oy[i] = (uint8_t)((i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4)); }
        uint8_t *p = dst;
        for (uint32_t ty = 0; ty < h; ty += 8) for (uint32_t tx = 0; tx < w; tx += 8)
            for (int i = 0; i < 64; i++, p += bpp) {
                const uint8_t *c = src + ((size_t)(h - 1 - (ty + oy[i])) * w + tx + ox[i]) * 4;
                if (bpp == 4) { p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; }
                else { p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; }
            }
        if (to_guest) surf_written(s);
        return;
    }
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const uint8_t *c = src + ((size_t)y * w + x) * 4;
        uint8_t *p = dst + fb_off(x, y, w, h, bpp);
        uint32_t r = c[0], g = c[1], b = c[2], a = c[3], v;
        switch (s->fmt) {
        case 0: p[0] = (uint8_t)a; p[1] = (uint8_t)b; p[2] = (uint8_t)g; p[3] = (uint8_t)r; break;
        case 1: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
        case 2: v = (r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | (a >= 128); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        case 3: v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        default: v = (r >> 4) << 12 | (g >> 4) << 8 | (b >> 4) << 4 | (a >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        }
    }
    if (to_guest) surf_written(s);
}

static void surf_writeback(Surf *s, const uint8_t *src) { surf_detile(s, src, g_mem + s->addr, 1); }

/* a target's newest download into guest memory (waiting for its batch first) */
unsigned long long g_prof_wait_why[5];   /* PWR_GX_STATS: GPU waits by cause: 0 texture/target, 1 GX command, 2 set reuse (its write-backs), 3 VBlank, 4 set reuse (fence) */
static int wb_why;
static void wb_complete(Surf *s) {
    if (!s->wb_pending) return;
    uint64_t t0 = prof_ns();
    BatchSet *b = &sets[s->wb_set];
    if (b->in_flight) { uint64_t f0 = prof_ns(); GX_WAIT("waiting for the GPU to finish an earlier batch (its set reused)", gx_fence_wait(&b->fence)); uint64_t d = prof_ns() - f0; g_prof_fence_ns += d; g_prof_wait_why[wb_why] += d; }
    s->wb_pending = 0;
    if (s->wb_nc) dl_invalidate(s->wb_mem, s->wb_map, s->wb_off, s->wb_len);
    const uint8_t *src = s->wb_ptr;
    if (s->wb_uc) {   /* uncached memory: read once, in order and whole (memcpy's wide loads), not a pixel at a time */
        static uint8_t *bounce; static size_t cap;
        if (s->wb_len > cap) { uint8_t *nb = realloc(bounce, (size_t)s->wb_len); if (nb) { bounce = nb; cap = (size_t)s->wb_len; } }
        if (s->wb_len <= cap) { memcpy(bounce, s->wb_ptr, (size_t)s->wb_len); src = bounce; }
    }
    surf_writeback(s, src);
    g_prof_wb_ns += prof_ns() - t0;
}
/* every target with bytes not yet in guest memory over [start, end), but `except` */
static int aliases_touch(uint32_t start, uint32_t end);
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush);
static void wb_complete_range(uint32_t start, uint32_t end, const Surf *except) {
    if (!except && aliases_touch(start, end)) aliases_writeback(start, end, 0);   /* (while a draw is recorded: no flush) */   /* (surf_sync: a target is not such a texture) */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && s != except && start < s->addr + surf_size(s) && s->addr < end) wb_complete(s);
    }
}
static int pending_any(void) { for (int i = 0; i < nsurf; i++) if (surfs[i].wb_pending) return 1; return 0; }
/* GX operations done on the GPU only (pica_vk_texture_copy, pica_vk_transfer_gpu): the TextureCopy of a render target into
   the texture the final pass samples, and the bloom chain's downscales of it, run between images at the internal
   resolution, which the textures sample (aliases), so the target's bytes need not reach guest memory for them (that
   wait took 0.3-0.6 ms per copy, 2 ms of a frame at 9x). Such an alias's guest bytes are made from its image only when
   something needs them (alias_writeback: a GX command or another texture over them, a save state), filtered down to
   the guest size. */
static int aliases_touch(uint32_t start, uint32_t end);
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush);
/* gsp.c: a GX command (or the CPU, at the VBlank tick) is about to read or write these guest bytes *//* gsp.c: a GX command (or the CPU, at the VBlank tick) is about to read or write these guest bytes */
void pica_vk_sync_range(uint32_t start, uint32_t end) {
    GL_FWD_VOID(pica_gl_sync_range(start, end));
    if (state != 1) return;
    wb_why = 1;
    if (aliases_touch(start, end)) aliases_writeback(start, end, 1);
    wb_complete_range(start, end, NULL);
    wb_why = 0;
}
void pica_vk_sync_all(void) { GL_FWD_VOID(pica_gl_sync_all()); if (state != 1) return; aliases_writeback(0, 0xFFFFFFFFu, 1); if (pending_any()) wb_complete_range(0, 0xFFFFFFFFu, NULL); }
/* the VBlank tick: the downloads whose batches have finished land; nothing waits for the GPU */
void pica_vk_sync_ready(void) {
    GL_FWD_VOID(pica_gl_sync_ready());
    if (state != 1) return;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->wb_pending && (!sets[s->wb_set].in_flight || (done_reached(s->wb_set) && gx_fence_done(sets[s->wb_set].fence)))) wb_complete(s);
    }
}
void pica_vk_alias_discard(uint32_t start, uint32_t end);
void pica_vk_discard_range(uint32_t start, uint32_t end) {   /* a fill over the whole target: its download is not needed */
    GL_FWD_VOID(pica_gl_discard_range(start, end));
    if (state != 1) return;
    pica_vk_alias_discard(start, end);
    for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (s->wb_pending && s->addr >= start && s->addr + surf_size(s) <= end) s->wb_pending = 0; }
    wb_complete_range(start, end, NULL);   /* the ones only partly under it */
}

/* the GPU idle: every set's batch done, its write-backs landed, its images destroyed */
static void sets_idle(void) {
    video_queue_lock(); GX_WAIT("waiting for the GPU to go idle", vk_wait_queue(queue)); video_queue_unlock();
    for (int i = 0; i < nsurf; i++) wb_complete(&surfs[i]);
    for (int k = 0; k < NSETS; k++) {
        BatchSet *b = &sets[k];
        if (b->in_flight) { vkResetFences(dev, 1, &b->fence); b->in_flight = 0; }
        set_free_dead(b);
    }
}
/* after a submission: the next set becomes current, once its previous batch has finished */
static void set_next(void) {
    for (int k = 0; k < 8; k++) sets[cur_set].rings[k] = *set_ring_ptr[k];
    cur_set = (cur_set + 1) % NSETS;
    BatchSet *b = &sets[cur_set];
    if (b->in_flight) {
        wb_why = 2;
        for (int i = 0; i < nsurf; i++) if (surfs[i].wb_pending && surfs[i].wb_set == cur_set) wb_complete(&surfs[i]);   /* its ring is used again */
        wb_why = 0;
        uint64_t f0 = prof_ns(); GX_WAIT("waiting for the GPU to finish a batch (its write-backs)", gx_fence_wait(&b->fence)); uint64_t d = prof_ns() - f0; g_prof_fence_ns += d; g_prof_wait_why[4] += d;
        vkResetFences(dev, 1, &b->fence); b->in_flight = 0;
        uint64_t ts[2 + 2 * PQ_MAX];
        if (b->qp && !vkGetQueryPoolResults(dev, b->qp, 0, 2 + 2u * b->npq, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) && ts[1] > ts[0]) {
            g_vk_gpu_us += (unsigned long long)((double)(ts[1] - ts[0]) * ts_period / 1000.0);
            for (int q = 0; q < b->npq; q++) if (ts[3 + 2 * q] > ts[2 + 2 * q]) {
                const unsigned long long us = (unsigned long long)((double)(ts[3 + 2 * q] - ts[2 + 2 * q]) * ts_period / 1000.0);
                if (b->pq_depth[q]) g_vk_gpu_depth_us += us; else g_vk_gpu_flat_us += us;
            }
        }
    }
    vk_push_reset(&b->push);   /* its last batch has finished */
    set_free_dead(b);
    for (int k = 0; k < 8; k++) *set_ring_ptr[k] = b->rings[k];
    memcpy(cb_part, b->cb, sizeof cb_part); fence = b->fence;
}

/* ---------------- textures ---------------- */
typedef struct { uint32_t addr, w, h; int fmt, levels; Img im; uint64_t hash; uint32_t hgen, checked_list, used_batch, last_batch;
                 uint64_t rep_key; Img rep; int rep_extra; int find_pending; unsigned dump_gen;
                 double last_ms; uint64_t rep_bytes;   /* when it was last drawn with (tex_trim); the replacement's size */
                 int glyph_sheet; unsigned glyph_ver; int gui; } Tex;   /* glyph_sheet: one of the game's face-button icon sheets (msr/glyphs.cpp) */   /* rep: a texture pack's replacement (msr/textures.cpp), rep_extra
                                                                          more mip levels than the game's (its scale, as a power of two) */
static int tex_lod_extra[3];   /* per unit, for sampler_for: the replacement's extra levels */
static int tex_packed[3];      /* per unit, for sampler_for: a texture pack's replacement is bound (smooth_packs) */
static int tex_gui[3];         /* per unit, for sampler_for: one of the game's interface atlases (sharp_ui, #106) */
static Tex *texs; static int ntex, cap_tex;
static Img white;

/* The cache within the GPU's memory (tex_budget.c, #123): once a second the numbers are looked at, and when there is too
   much, the textures drawn longest ago go, two a batch (about twenty a frame: the driver takes its time to free each). One
   drawn again is made again, its pack's replacement from the pixels still in memory or its file (the game's own texture
   shows meanwhile). At a batch's start: nothing of this batch uses one yet, and the earlier ones have finished when the
   images are destroyed (img_retire). */
static void tex_let_go(int i) {
    Tex *t = &texs[i];
    const uint64_t bytes = tex_bytes_of(t->w, t->h, t->levels) + t->rep_bytes;
    if (t->im.img) img_retire(&t->im);
    if (t->rep.img) { img_retire(&t->rep); g_tex_packed--; }
    g_tex_held_bytes -= bytes; g_tex_dropped_bytes += bytes; g_tex_dropped++;
    texs[i] = texs[--ntex]; g_tex_held = (unsigned)ntex;
}
static void tex_trim(void) {
    static double next, idle, since; static uint64_t bytes_left; static unsigned images_left, let_go, told; static uint64_t let_go_bytes;
    if (!bytes_left && !images_left) {
        if (tex_now < next) return;
        next = tex_now + 1000;
        static unsigned most; if (!most) { VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceProperties(phys, &dp); most = dp.limits.maxMemoryAllocationCount; }
        if (!tex_budget_over(g_tex_held_bytes, g_tex_held + g_tex_packed, most, &bytes_left, &images_left, &idle)) { since = 0; return; }
        if (!since) since = tex_now;
        let_go = 0; let_go_bytes = 0;
    }
    int more = 1;
    for (int n = 0; n < 2 && more && (bytes_left || images_left); n++) {
        int oldest = -1;
        for (int i = 0; i < ntex; i++) if (oldest < 0 || texs[i].last_ms < texs[oldest].last_ms) oldest = i;
        if (oldest < 0 || tex_now - texs[oldest].last_ms < idle) { more = 0; break; }
        const uint64_t bytes = tex_bytes_of(texs[oldest].w, texs[oldest].h, texs[oldest].levels) + texs[oldest].rep_bytes;
        const unsigned images = texs[oldest].rep.img ? 2 : 1;
        tex_let_go(oldest);
        let_go++; let_go_bytes += bytes;
        bytes_left -= bytes < bytes_left ? bytes : bytes_left; images_left -= images < images_left ? images : images_left;
    }
    if (more && (bytes_left || images_left)) return;   /* (the next batch goes on) */
    if (let_go && told++ < 20)
        fprintf(stderr, "pica_vk: textures: %u not drawn lately let go (%llu MB) to stay within the GPU's memory; %d held (%llu MB)%s\n", let_go,
                (unsigned long long)(let_go_bytes >> 20), ntex, (unsigned long long)(g_tex_held_bytes >> 20), told == 20 ? " (not told again)" : "");
    /* everything left is in use, and it has been too much for half a minute: the pack is too big for this GPU */
    static int warned; uint64_t used, budget, size;
    if (!more && !warned && g_tex_packed && tex_now - since > 30000 && video_gpu_memory(&used, &budget, &size) && used > budget) {
        warned = 1;
        fprintf(stderr, "pica_vk: textures: those in use take more than the GPU has (%llu MB of %llu): the Textures tab's Texture pack size at Half takes a quarter of the memory\n",
                (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20));
    }
    bytes_left = 0; images_left = 0; next = tex_now + 1000;
}

/* bytes of one mip level; levels follow each other in guest memory, level 0 first */
static uint32_t tex_level_size(const Tex *t, int l) { return (t->w >> l) * (t->h >> l) * (uint32_t)pica_tex_bpp[t->fmt] / 8; }

static int tex_upload_(Tex *t);
static int tex_upload(Tex *t) { double t0 = now_ms(); int r = tex_upload_(t); bs.tex_ms += now_ms() - t0; bs.texs++; return r; }
static int tex_upload_(Tex *t) {
    if (vtrace) fprintf(stderr, "vk: tex upload %08x %ux%u fmt%d levels %d\n", t->addr, t->w, t->h, t->fmt, t->levels);
    VkDeviceSize total = 0;
    for (int l = 0; l < t->levels; l++) total += (VkDeviceSize)(t->w >> l) * (t->h >> l) * 4;
    VkDeviceSize off = ring_alloc(&upbuf, total, 16);
    if (off == UINT64_MAX) return -1;
    VkDeviceSize boff = off; uint32_t maddr = t->addr;
    static uint32_t *dec; static size_t cap_dec;   /* decoded in cached memory, then one copy into the (write-combined) ring */
    for (int l = 0; l < t->levels; l++) {
        uint32_t lw = t->w >> l, lh = t->h >> l;
        if (cap_dec < (size_t)lw * lh) { cap_dec = (size_t)lw * lh; free(dec); dec = malloc(cap_dec * 4); if (!dec) { cap_dec = 0; return -1; } }
        uint32_t *d = dec;
        pica_decode_level(maddr, t->fmt, lw, lh, d);   /* image row j = texture coordinate t; memory rows run top-down */
        if (l == 0 && t->glyph_sheet) msr_glyph_patch(t->glyph_sheet, (uint8_t *)d, lw, lh);   /* the device's face-button icons */
        if (l == 0) {   /* PWR_VK_DUMPTEX=<hex va>[,<hex va>] or "all": write each upload of that texture (level 0) to tex_<va>_<n>.pam (RGBA, top row = t 1) */
            static char *dl = (char *)1; if (dl == (char *)1) dl = getenv("PWR_VK_DUMPTEX");
            char key[16]; snprintf(key, sizeof key, "%08x", t->addr);
            static int seq;
            if (dl && (!strcmp(dl, "all") || strstr(dl, key)) && seq < (strcmp(dl, "all") ? 64 : 400)) {
                char fn[64]; snprintf(fn, sizeof fn, "tex_%s_%02d.pam", key, seq++);
                FILE *f = fopen(fn, "wb");
                if (f) {
                    fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", t->w, t->h);
                    for (uint32_t j = t->h; j-- > 0;) fwrite(d + (size_t)j * t->w, 4, t->w, f);
                    fclose(f);
                }
            }
        }
        memcpy(upbuf.ptr + boff, d, (size_t)lw * lh * 4);
        VkBufferImageCopy cp = { .bufferOffset = boff, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, 0, 1 }, .imageExtent = { lw, lh, 1 } };
        vkCmdCopyBufferToImage(cb_up, upbuf.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        boff += (VkDeviceSize)lw * lh * 4; maddr += tex_level_size(t, l);
    }
    g_vk_tex_uploads++;
    return 0;
}

/* ---------------- render targets copied into textures (GX TextureCopy) at the internal resolution ----------------
   Samus Returns renders its scene into a 240x400 target and TextureCopies it, tile row by tile row, into a 256x512
   texture the final composite samples. gsp.c copies the guest bytes (written back at 1x); this keeps the same copy at
   the internal resolution: the target's image goes into an image shaped like the texture (rows in this cache's order:
   the copied memory rows end up at the top of the texture's image rows), recorded after the draws so far. tex_get uses
   it while the texture's guest bytes still hold what that copy wrote. */
static void seal(void);
typedef struct { uint32_t addr, w, h, fmt, span, checked_list, hgen; uint64_t hash; int valid, deferred; uint32_t cw, ch, batch; Img im; } CopyAlias;
/* deferred: its guest bytes are not written (only the image has the copy); cw x ch: the part written (a TextureCopy of a
   target: its width, the first ch memory rows), batch: the batch holding the GPU work */
#define MAX_ALIAS 8
static CopyAlias aliases[MAX_ALIAS];
static unsigned alias_seq;

static VkCommandBuffer cb_mat; static VkFence mat_fence;   /* an alias's write-back (alias_writeback) */
static Img mat_img; static Ring mat_buf;
static int aliases_touch(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->valid && a->deferred && start < a->addr + a->span && a->addr < end) return 1; }
    return 0;
}
/* an alias's image -> its guest bytes (the texture's tiled RGBA8, the part the GX operation wrote): filtered to the guest
   size on the GPU, then tiled here. Waits for the GPU (rare: nothing reads these bytes in the usual frame). */
static void alias_writeback(CopyAlias *a, int can_flush) {
    if (!a->deferred) return;
    if (recording && a->batch == batch_no) {   /* its copy is in the batch being recorded */
        if (!can_flush) return;   /* inside a draw: left for later */
        pica_vk_flush();
    }
    a->deferred = 0;
    uint32_t W = a->w, H = a->h, S = (uint32_t)cur_scale;
    if (!mat_img.img || !mat_buf.buf) {
        if (img_create(&mat_img, 1024, 1024, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            ring_init(&mat_buf, 1024u * 1024u * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) { fprintf(stderr, "pica_vk: alias write-back unavailable\n"); return; }
    }
    if (W > 1024 || H > 1024) return;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_mat, 0); vkBeginCommandBuffer(cb_mat, &bi);
    { static uint32_t copies; vk_mark(cb_mat, VKM_COPY, ++copies); }
    static int fresh = 1; if (fresh) { to_general(cb_mat, mat_img.img, VK_IMAGE_ASPECT_COLOR_BIT); fresh = 0; }
    barrier_all(cb_mat, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)(W * S), (int)(H * S), 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)W, (int)H, 1 } } };
    vkCmdBlitImage(cb_mat, a->im.img, VK_IMAGE_LAYOUT_GENERAL, mat_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all(cb_mat, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy cp = { .bufferOffset = 0, .bufferRowLength = W, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    vkCmdCopyImageToBuffer(cb_mat, mat_img.img, VK_IMAGE_LAYOUT_GENERAL, mat_buf.buf, 1, &cp);
    barrier_all(cb_mat, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    vkEndCommandBuffer(cb_mat);
    VkResult r = video_queue_submit(1, &cb_mat, mat_fence);
    if (r) return;
    GX_WAIT("waiting for the GPU to finish a copy", gx_fence_wait(&mat_fence)); vkResetFences(dev, 1, &mat_fence);
    if (mat_buf.noncoherent) dl_invalidate(mat_buf.mem, mat_buf.size, 0, (VkDeviceSize)W * H * 4);
    /* image row j = memory row H - 1 - j (tex_upload's order); the copy wrote memory rows 0..ch-1, columns 0..cw-1 */
    static const uint8_t mx2[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my2[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    const uint8_t *src = mat_buf.ptr; uint8_t *base = g_mem + a->addr;
    for (uint32_t r2 = 0; r2 < a->ch; r2++) {
        const uint8_t *row = src + (size_t)(H - 1 - r2) * W * 4;
        for (uint32_t x = 0; x < a->cw; x++) {
            uint8_t *q = base + (mx2[x & 7] + my2[r2 & 7] + (x & ~7u) * 8 + (r2 & ~7u) * W) * 4;
            const uint8_t *c = row + (size_t)x * 4;
            q[0] = c[3]; q[1] = c[2]; q[2] = c[1]; q[3] = c[0];   /* RGBA8 in memory: A, B, G, R */
        }
    }
    rt_mem_written(a->addr, a->addr + a->span);
    a->hash = hash_note(a->addr, a->span, &a->hgen); a->checked_list = list_no;
}
static void aliases_writeback(uint32_t start, uint32_t end, int can_flush) {
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->valid && a->deferred && start < a->addr + a->span && a->addr < end) alias_writeback(a, can_flush); }
}
/* gsp.c: a GX operation overwrites these bytes: the GPU-only textures wholly inside need never get their bytes */
void pica_vk_alias_discard(uint32_t start, uint32_t end) {
    GL_FWD_VOID(pica_gl_alias_discard(start, end));
    if (state != 1) return;
    for (int i = 0; i < MAX_ALIAS; i++) { CopyAlias *a = &aliases[i]; if (a->deferred && a->addr >= start && a->addr + a->span <= end) a->deferred = 0; }
}
static void aliases_drop(void) { for (int i = 0; i < MAX_ALIAS; i++) { if (aliases[i].im.img) img_retire(&aliases[i].im); memset(&aliases[i], 0, sizeof aliases[i]); } }

int pica_vk_texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL;   /* A/B: the CPU copies as before */
    GL_FWD(pica_gl_texture_copy(in, out, size, in_line, out_line));
    if (state != 1 || off) return 0;
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].valid && aliases[i].addr < out + size && out < aliases[i].addr + aliases[i].span) aliases[i].valid = 0;
    Surf *s = NULL;
    for (int i = 0; i < nsurf; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == in && surfs[i].synced && surf_size(&surfs[i]) == size) { s = &surfs[i]; break; }
    if (!s) return 0;
    uint32_t bpp = surf_bpp(s), iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16, ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
    if (iw != s->w * 8 * bpp || ig || ow != iw || (iw + og) % (8 * bpp)) return 0;   /* whole tile rows, repacked with a gap */
    uint32_t W = (iw + og) / (8 * bpp), H = 8; while (H < s->h) H <<= 1;   /* the texture's shape: its width from the stride, power-of-two height */
    uint32_t S = (uint32_t)cur_scale, span = (s->h / 8) * (iw + og);
    CopyAlias *a = NULL;
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (aliases[i].im.img && aliases[i].addr == out) a = &aliases[i];
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (!aliases[i].im.img) a = &aliases[i];
    if (!a) a = &aliases[alias_seq++ % MAX_ALIAS];
    int fresh = 0;
    if (!a->im.img || a->w != W || a->h != H) {
        if (a->im.img) img_retire(&a->im);
        if (img_create(&a->im, W * S, H * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); return 0; }
        fresh = 1;
    }
    begin_batch();
    seal();   /* the draws recorded so far (the target's) reach cb_draw before the copy */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) {
        to_general(cb_draw, a->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue cv = { .float32 = { 0, 0, 0, 0 } }; VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb_draw, a->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                       .dstOffset = { 0, (int32_t)((H - s->h) * S), 0 }, .extent = { s->w * S, s->h * S, 1 } };
    vkCmdCopyImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
    const int again = a->hgen && a->addr == out && a->span == span;   /* the same copy as last frame: its bytes' hash still holds */
    a->addr = out; a->w = W; a->h = H; a->fmt = (uint32_t)s->fmt; a->span = span; a->valid = 1;
    a->deferred = 1; a->cw = s->w; a->ch = s->h; a->batch = batch_no;   /* guest bytes made from the image when needed */
    if (again) bytes_changed(out, span, &a->hash, &a->hgen, "copy"); else a->hash = hash_note(out, span, &a->hgen);
    a->checked_list = list_no;
    return 1;
}

/* The outputs of scaled (downscaling) DisplayTransfers: Samus Returns' bloom and light-shaft chains (bloom_scale). Both
   paths note them, the GPU's (pica_vk_transfer_gpu) and the CPU's (pica_vk_display_transfer); only the CPU's did before,
   so the Bloom setting missed a chain that never took the CPU's path (the right eye's glow stayed at full strength with
   Bloom at 0). The most recent BLOOM_OUTS, as the game's buffers can move between areas. */
#define BLOOM_OUTS 16
static uint32_t bloom_out[BLOOM_OUTS]; static int nbloom_out, bloom_next;
static void bloom_out_note(uint32_t out, uint32_t flags) {
    if (!((flags >> 24) & 3)) return;
    for (int k = 0; k < nbloom_out; k++) if (bloom_out[k] == out) return;
    bloom_out[bloom_next] = out; bloom_next = (bloom_next + 1) % BLOOM_OUTS;
    if (nbloom_out < BLOOM_OUTS) nbloom_out++;
}

/* GX DisplayTransfer of such an alias, halved (Samus Returns' bloom and light-shaft chains: 256x512 -> 128x256 -> 64x128
   -> 32x64, tiled RGBA8): a linear blit between the aliases at the internal resolution (guest bytes: alias_writeback).
   1 when done here. */
int pica_vk_transfer_gpu(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    static int off = -1; if (off < 0) off = getenv("PWR_VK_NO_GPUCOPY") != NULL;   /* A/B: the CPU copies as before */
    GL_FWD(pica_gl_transfer_gpu(in, out, in_dim, out_dim, flags));
    if (state != 1 || off) return 0;
    uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = (out_dim & 0xffff) / 2, oh = (out_dim >> 16) / 2;
    /* scale 2x2, both sides tiled (bit 5 with bit 1 clear), RGBA8 to RGBA8, no flip */
    if (((flags >> 24) & 3) != 2 || !((flags >> 5) & 1) || ((flags >> 1) & 1) || (flags & 1) || ((flags >> 8) & 7) || ((flags >> 12) & 7) || ow * 2 != iw || oh * 2 != ih) return 0;
    CopyAlias *src = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].valid && aliases[i].addr == in && aliases[i].w == iw && aliases[i].h == ih && aliases[i].fmt == 0) src = &aliases[i];
    if (!src) return 0;
    if (src->checked_list != list_no) { src->checked_list = list_no; if (bytes_changed(in, src->span, &src->hash, &src->hgen, "copy")) { src->valid = 0; return 0; } }
    for (int i = 0; i < MAX_ALIAS; i++) if (&aliases[i] != src && aliases[i].valid && aliases[i].addr < out + ow * oh * 4 && out < aliases[i].addr + aliases[i].span) aliases[i].valid = 0;
    uint32_t S = (uint32_t)cur_scale;
    CopyAlias *a = NULL;
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (aliases[i].im.img && aliases[i].addr == out && &aliases[i] != src) a = &aliases[i];
    for (int i = 0; i < MAX_ALIAS && !a; i++) if (!aliases[i].im.img) a = &aliases[i];
    for (int k = 0; k < MAX_ALIAS && !a; k++) { CopyAlias *c = &aliases[alias_seq++ % MAX_ALIAS]; if (c != src) a = c; }
    if (!a) return 0;
    int fresh = 0;
    if (!a->im.img || a->w != ow || a->h != oh) {
        if (a->im.img) img_retire(&a->im);
        if (img_create(&a->im, ow * S, oh * S, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(a, 0, sizeof *a); return 0; }
        fresh = 1;
    }
    begin_batch();
    seal();
    barrier_all(cb_draw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (fresh) to_general(cb_draw, a->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)(iw * S), (int)(ih * S), 1 } },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)(ow * S), (int)(oh * S), 1 } } };
    vkCmdBlitImage(cb_draw, src->im.img, VK_IMAGE_LAYOUT_GENERAL, a->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    const int again = a->hgen && a->addr == out && a->span == ow * oh * 4;   /* (as in pica_vk_texture_copy) */
    a->addr = out; a->w = ow; a->h = oh; a->fmt = 0; a->span = ow * oh * 4; a->valid = 1;
    a->deferred = 1; a->cw = ow; a->ch = oh; a->batch = batch_no;
    if (again) bytes_changed(out, a->span, &a->hash, &a->hgen, "copy"); else a->hash = hash_note(out, a->span, &a->hgen);
    a->checked_list = list_no;
    bloom_out_note(out, flags);
    return 1;
}

/* tex_get: the texture is such a copy and its guest bytes are still the copy's */
static VkImageView alias_view(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    if (levels != 1) return VK_NULL_HANDLE;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->valid || a->addr != addr || a->w != w || a->h != h || (int)a->fmt != fmt) continue;
        if (a->checked_list != list_no) { a->checked_list = list_no; if (bytes_changed(addr, a->span, &a->hash, &a->hgen, "copy")) { a->valid = 0; return VK_NULL_HANDLE; } }
        return a->im.view;
    }
    return VK_NULL_HANDLE;
}

/* A texture pack's replacement prepared on a pack worker (msr/textures.cpp), so the GX thread only records its copy:
   its pixels in a staging buffer of its own and its image with the whole mip chain (this cache's view takes the levels
   it needs). On a Steam Deck the GX thread had spent up to 17 ms copying a 4096x4096 PNG into a new buffer and 1-5 ms
   creating its image (2026-11-03). Worker threads: device functions on objects of their own only. */
typedef struct { VkBuffer buf; VkDeviceMemory bmem; VkImage img; VkDeviceMemory imem; uint32_t levels; } Staged;
static void stage_drop(void *p) {
    Staged *st = p; if (!st) return;
    if (st->img) vkDestroyImage(dev, st->img, NULL);
    if (st->imem) vkFreeMemory(dev, st->imem, NULL);
    if (st->buf) vkDestroyBuffer(dev, st->buf, NULL);
    if (st->bmem) vkFreeMemory(dev, st->bmem, NULL);
    free(st);
}
static void *stage_make(const uint8_t *rgba, uint32_t w, uint32_t h) {
    Staged *st = calloc(1, sizeof *st);
    if (!st || !w || !h) { free(st); return NULL; }
    st->levels = 1; while (st->levels < 16 && (w >> st->levels) >= 1 && (h >> st->levels) >= 1) st->levels++;   /* as tex_replace's at most */
    VkDeviceSize n = (VkDeviceSize)w * h * 4; uint8_t *ptr;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    if (vkCreateBuffer(dev, &bi, NULL, &st->buf)) goto fail;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, st->buf, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, &st->bmem) || vkBindBufferMemory(dev, st->buf, st->bmem, 0) || vkMapMemory(dev, st->bmem, 0, n, 0, (void **)&ptr)) goto fail;
    memcpy(ptr, rgba, (size_t)n);
    vkUnmapMemory(dev, st->bmem);
    VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { w, h, 1 }, .mipLevels = st->levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (vkCreateImage(dev, &ci, NULL, &st->img)) goto fail;
    vkGetImageMemoryRequirements(dev, st->img, &mr);
    VkMemoryAllocateInfo ii = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (vkAllocateMemory(dev, &ii, NULL, &st->imem) || vkBindImageMemory(dev, st->img, st->imem, 0)) goto fail;
    return st;
fail:
    stage_drop(st);
    return NULL;
}

/* A texture pack's replacement, once its PNG has loaded (msr/textures.cpp): its own image, level 0 from the PNG
   (rows already in this cache's order) and mipmaps generated down past the game's own levels, by its scale. Prepared by
   a pack worker (above) when it could be; else through up_alloc: a pack's big textures (the interface atlas at
   4096x2048 is 32 MB, some 4096x4096) don't fit the upload ring and get a buffer of their own (through the ring alone
   they never loaded: the game's own texture showed) */
static void tex_replace(Tex *t) {
    const uint8_t *px; uint32_t rw, rh; void *staged = NULL; int prepared = 0;
    BatchSet *bset = &sets[cur_set];
    if (bset->nsbuf == MAX_SBUF) return;   /* this batch has taken enough of them: the next batch */
    /* the face-button icon sheets get the device's icons drawn into their pixels: uploaded here */
    int r = msr_texture_take(t->rep_key, !t->glyph_sheet, &staged, &px, &rw, &rh);
    if (r < 0) { t->rep_key = 0; return; }
    if (r == 0 || !rw || !rh) { stage_drop(staged); return; }
    int extra = 0; while (extra < 6 && (t->w << (extra + 1)) <= rw && (t->h << (extra + 1)) <= rh) extra++;
    uint32_t levels = 1; while ((int)levels < t->levels + extra && (rw >> levels) >= 1 && (rh >> levels) >= 1) levels++;
    VkBuffer ub; VkDeviceSize off = 0;
    if (staged) {
        Staged *st = staged; prepared = 1;
        if (levels > st->levels) levels = st->levels;
        VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = st->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 } };
        VkImageView view;
        if (vkCreateImageView(dev, &vi, NULL, &view)) { stage_drop(st); t->rep_key = 0; return; }
        t->rep = (Img){ st->img, st->imem, view };
        bset->sbuf[bset->nsbuf] = st->buf; bset->smem[bset->nsbuf] = st->bmem; bset->nsbuf++;   /* freed after this batch */
        ub = st->buf;
        free(st);
    } else {
        VkDeviceSize n = (VkDeviceSize)rw * rh * 4;
        uint8_t *dst = up_alloc(n, &ub, &off);
        if (!dst) return;   /* the ring is full (or this batch's own buffers are used up): the next batch */
        if (img_create_mip(&t->rep, rw, rh, levels, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            memset(&t->rep, 0, sizeof t->rep); t->rep_key = 0; return;
        }
        memcpy(dst, px, (size_t)n);
        if (t->glyph_sheet) msr_glyph_patch(t->glyph_sheet, dst, rw, rh);   /* the device's face-button icons, at the pack's size */
    }
    msr_texture_done(t->rep_key);
    to_general(cb_up, t->rep.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { rw, rh, 1 } };
    vkCmdCopyBufferToImage(cb_up, ub, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    for (uint32_t l = 1; l < levels; l++) {
        barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        int32_t sw = (int32_t)(rw >> (l - 1)), sh = (int32_t)(rh >> (l - 1)), dw = (int32_t)(rw >> l), dh = (int32_t)(rh >> l);
        VkImageBlit b = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { sw ? sw : 1, sh ? sh : 1, 1 } },
                          .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { dw ? dw : 1, dh ? dh : 1, 1 } } };
        vkCmdBlitImage(cb_up, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, t->rep.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
    }
    t->rep_extra = extra;
    t->rep_bytes = tex_bytes_of(rw, rh, (int)levels); g_tex_held_bytes += t->rep_bytes; g_tex_packed++;
    g_vk_tex_uploads++;
    static int trace = -1; if (trace < 0) trace = getenv("PWR_TEXPACK_TRACE") != NULL;
    if (trace) fprintf(stderr, "texpack: %08x %ux%u fmt %d levels %d -> %ux%u (%u levels%s) key %016llX\n", t->addr, t->w, t->h, t->fmt, t->levels, rw, rh, levels,
                       prepared ? ", prepared" : "", (unsigned long long)t->rep_key);
}

/* image view for a texture unit's current registers; NULL when the upload ring is full (caller flushes) */
static VkImageView tex_get_(int unit, int *full);
static VkImageView tex_get(int unit, int *full) { uint64_t t0 = prof_ns(); VkImageView v = tex_get_(unit, full); g_prof_tex_ns += prof_ns() - t0; return v; }
static VkImageView tex_get_(int unit, int *full) {
    tex_lod_extra[unit] = 0; tex_packed[unit] = 0; tex_gui[unit] = 0;
    static const int dimr[3] = { 0x082, 0x092, 0x09A }, addrr[3] = { 0x085, 0x095, 0x09D }, fmtr[3] = { 0x08E, 0x096, 0x09E };
    uint32_t dim = R(dimr[unit]);
    uint32_t h = dim & 0x7ff, w = (dim >> 16) & 0x7ff, addr = pa_to_va(R(addrr[unit]) << 3);
    int fmt = (int)(R(fmtr[unit]) & 15);
    if (!w || !h || !addr || fmt > 13) return white.view;
    static const int lodr[3] = { 0x084, 0x094, 0x09C };
    static int nomip = -1; if (nomip < 0) nomip = getenv("PWR_VK_NOMIP") != NULL;   /* A/B switch: level 0 only */
    int levels = nomip ? 1 : (int)(R(lodr[unit]) >> 16 & 15) + 1;   /* max level (highest index) + 1 */
    while (levels > 1 && ((w >> (levels - 1)) < 8 || (h >> (levels - 1)) < 8)) levels--;   /* 8x8 is the smallest swizzle tile */
    uint32_t size = 0; for (int l = 0; l < levels; l++) size += (w >> l) * (h >> l) * (uint32_t)pica_tex_bpp[fmt] / 8;
    static long tdbg = -2; if (tdbg == -2) { const char *e = getenv("PWR_VK_TEXDBG"); tdbg = e ? strtol(e, NULL, 16) : -1; }   /* which path a texture takes */
    if (tdbg == (long)addr) {
        static int nt; if (nt++ < 200) {
            fprintf(stderr, "vk tex %08x %ux%u fmt %d list %u batch %u:", addr, w, h, fmt, list_no, batch_no);
            for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i];
                if (addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
                fprintf(stderr, " [surf %08x %ux%u fmt %d depth %d dirty_batch %u%s]", s->addr, s->w, s->h, s->fmt, s->depth, s->dirty_batch, s == cur_c ? " current" : ""); }
            fputc('\n', stderr); }
    }
    {   /* PWR_TEX_TRACE: each texture (once) sampled by draws into 240x400 or 240x320 targets, with the targets it lies in */
        static int fdbg = -1; if (fdbg < 0) fdbg = getenv("PWR_TEX_TRACE") ? 1 : 0;
        if (fdbg && cur_c) {
            static uint64_t seen[512]; static int nseen; uint64_t k = (uint64_t)addr << 32 ^ (uint64_t)w << 20 ^ (uint64_t)h << 8 ^ (uint64_t)fmt << 4 ^ (uint64_t)cur_c->addr;
            int dup = 0; for (int j = 0; j < nseen; j++) dup |= seen[j] == k;
            if (!dup && nseen < 512) { seen[nseen++] = k;
                fprintf(stderr, "textrace: into %08x %ux%u: tex %08x %ux%u fmt %d levels %d", cur_c->addr, cur_c->w, cur_c->h, addr, w, h, fmt, levels);
                for (int i = 0; i < nsurf; i++) { Surf *s = &surfs[i]; if (addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
                    fprintf(stderr, " [target %08x %ux%u fmt %d depth %d dirty %u/%u]", s->addr, s->w, s->h, s->fmt, s->depth, s->dirty_batch, batch_no); }
                fputc('\n', stderr); }
        }
    }
    for (int i = 0; i < nsurf; i++) {   /* render-to-texture */
        Surf *s = &surfs[i];
        if (s->depth || s->dirty_batch != batch_no || !recording || addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
        /* the whole target in its own format, and not the target being drawn: sample its image (same row order) */
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s != cur_c) { seal_before_draw = 1; return s->im.view; }
        *full = 1; return NULL;   /* otherwise its pixels must reach guest memory first */
    }
    { VkImageView av = alias_view(addr, w, h, fmt, levels); if (av) return av; }   /* a render target copied here, at the internal resolution */
    wb_complete_range(addr, addr + size, NULL);   /* a target drawn in an earlier batch, or a GPU copy put off: its bytes are the texture's */
    Tex *t = NULL;
    for (int i = 0; i < ntex; i++) if (texs[i].addr == addr && texs[i].w == w && texs[i].h == h && texs[i].fmt == fmt && texs[i].levels == levels) { t = &texs[i]; break; }
    int need = 0;
    if (!t) {
        if (ntex == cap_tex) { cap_tex = cap_tex ? cap_tex * 2 : 256; texs = realloc(texs, (size_t)cap_tex * sizeof *texs); }
        t = &texs[ntex++]; memset(t, 0, sizeof *t);
        t->addr = addr; t->w = w; t->h = h; t->fmt = fmt; t->levels = levels;
        img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        t->hash = hash_note(addr, size, &t->hgen); t->checked_list = list_no; need = 1;
        g_tex_held = (unsigned)ntex; g_tex_held_bytes += tex_bytes_of(w, h, levels);
    } else if (t->checked_list != list_no) {
        t->checked_list = list_no;
        if (bytes_changed(addr, size, &t->hash, &t->hgen, "texture")) {
            need = 1;
            if (t->used_batch == batch_no) {   /* already sampled in this batch: the new bytes go to a new image */
                img_retire(&t->im);
                img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
            }
        }
    }
    if (!need && t->glyph_sheet && t->glyph_ver != msr_glyph_version()) {   /* another device's face-button icons: again */
        need = 1;
        if (t->used_batch == batch_no) {
            img_retire(&t->im);
            img_create_mip(&t->im, w, h, (uint32_t)levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            to_general(cb_up, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT);
        }
    }
    if (need) {   /* new bytes: a texture pack may replace them (looked up by their hash, msr/textures.cpp) */
        t->glyph_sheet = msr_glyph_sheet(g_mem + addr, w, h, fmt); t->glyph_ver = msr_glyph_version();
        t->gui = -1;   /* (worked out below, once the interface's atlases are read) */
        static int ptrace = -1; if (ptrace < 0) ptrace = getenv("PWR_TEXPACK_TRACE") != NULL;
        if (ptrace && t->rep.img) fprintf(stderr, "texpack: %08x %ux%u fmt %d changed: its replacement dropped\n", addr, w, h, fmt);
        if (t->rep.img) { img_retire(&t->rep); g_tex_held_bytes -= t->rep_bytes; g_tex_packed--; t->rep_bytes = 0; }
        t->rep_extra = 0;
        t->find_pending = 0;
        t->rep_key = msr_textures_active() ? msr_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending) : 0;
    } else if (t->find_pending)   /* a pack worker works out its hash: asked again (the game's texture shows meanwhile) */
        t->rep_key = msr_texture_find(g_mem + addr, w, h, fmt, t->hash, &t->find_pending);
    if (g_msr_dump_gen && (need || t->dump_gen != g_msr_dump_gen)) {   /* "Dump game textures": offered once (msr/textures.cpp) */
        t->dump_gen = g_msr_dump_gen; msr_texture_dump(g_mem + addr, w, h, fmt, t->hash);
    }
    if (need && tex_upload(t)) { t->checked_list = 0; t->hash = 0; t->hgen = 0; *full = 1; return NULL; }   /* hash 0: re-upload after the flush */
    if (t->rep_key && !t->rep.img) tex_replace(t);
    t->used_batch = t->last_batch = batch_no; t->last_ms = tex_now;
    if (t->gui < 0 && (t->gui = msr_gui_texture(g_mem + addr, w, h, fmt)) > 0) {   /* (the log: once each) */
        static uint32_t told[8]; static int ntold; int seen = 0;
        for (int i = 0; i < ntold; i++) seen |= told[i] == addr;
        if (!seen && ntold < 8) { told[ntold++] = addr; fprintf(stderr, "pica_vk: the interface atlas at %08x, %ux%u format %d (the Sharp interface option sharpens it)\n", addr, w, h, fmt); }
    }
    tex_gui[unit] = t->gui > 0;
    if (t->rep.img) { tex_lod_extra[unit] = t->rep_extra; tex_packed[unit] = 1; return t->rep.view; }
    return t->im.view;
}

/* ---------------- samplers / pipelines ---------------- */
static VkSampler samplers[1 << 16];
void pica_vk_quality(int resolution, int aniso) {
    q_res = resolution < 1 ? 1 : resolution > 10 ? 10 : resolution; q_aniso = aniso < 1 ? 1 : aniso;
#ifdef MSR_OPENGL
    pica_gl_quality(resolution, aniso);
#endif
}
static VkSampler sampler_for(int unit) {
    static const int parr[3] = { 0x083, 0x093, 0x09B };
    uint32_t par = R(parr[unit]);
    static const int lodr[3] = { 0x084, 0x094, 0x09C };
    int ws = (int)((par >> 12) & 3), wt = (int)((par >> 8) & 3), mag = (int)((par >> 1) & 1), min = (int)((par >> 2) & 1), mip = (int)((par >> 24) & 1);
    if (tex_packed[unit] && msr_smooth_packs()) mag = min = 1;   /* #51: a pack's texture smooth where the game asks for sharp pixels */
    else if (tex_gui[unit] && !tex_packed[unit] && msr_sharp_ui()) mag = 0;   /* #106: the interface's texels sharp at the internal resolution */
    static int nomip = -1; if (nomip < 0) nomip = getenv("PWR_VK_NOMIP") != NULL;
    int maxl = nomip ? 0 : (int)(R(lodr[unit]) >> 16 & 15);   /* tex_get clamps the image's level count; maxLod beyond it is harmless */
    maxl += tex_lod_extra[unit]; if (maxl > 15) maxl = 15;   /* a pack's larger texture: its extra levels */
    /* border mode: filtering near the edge mixes in the sampler's border color, so it must be the game's (0x081/0x091/0x099;
       the shadow projected onto the water uses white, and transparent black drew dotted dark lines along the projection's edges).
       Core Vulkan has three fixed border colors: the closest one here; the shader returns the exact color outside [0,1] */
    uint32_t bcol = R(unit == 0 ? 0x081 : unit == 1 ? 0x091 : 0x099);
    int bord = (bcol >> 24) < 128 ? 0 : ((bcol & 255) + (bcol >> 8 & 255) + (bcol >> 16 & 255)) >= 384 ? 2 : 1;
    if (ws != 1 && wt != 1) bord = 0;
    /* anisotropic filtering: only for linearly filtered textures, capped at what the device allows */
    static float max_aniso = -1; if (max_aniso < 0) { VkPhysicalDeviceFeatures df; VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceFeatures(phys, &df);
        vkGetPhysicalDeviceProperties(phys, &dp); max_aniso = df.samplerAnisotropy ? dp.limits.maxSamplerAnisotropy : 1; }
    int an = (min || mag) && q_aniso > 1 && max_aniso > 1 ? (q_aniso >= 16 ? 4 : q_aniso >= 8 ? 3 : q_aniso >= 4 ? 2 : 1) : 0;
    int key = ws | wt << 2 | mag << 4 | min << 5 | mip << 6 | maxl << 7 | bord << 11 | an << 13;
    if (!samplers[key]) {
        static const VkBorderColor bc[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
        static const VkSamplerAddressMode am[4] = { VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                                                    VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT };
        VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .mipmapMode = mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = am[ws], .addressModeV = am[wt], .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT, .maxLod = (float)maxl,
            .borderColor = bc[bord], .anisotropyEnable = an != 0, .maxAnisotropy = an ? fminf((float)(1 << an), max_aniso) : 1.0f };
        vkCreateSampler(dev, &ci, NULL, &samplers[key]);
    }
    return samplers[key];
}

/* vs: VkShaderModule. nd: the fragment shader without its depth write. sc: the fragment shader's specialization constants
   (pica.frag SC_*: [0] on, then the 6 TEV stages' sources, operands, combiners, scales, 0x0E0, 0x104, 0x080, lighting, Z-buffer,
   then 30-37 the lighting setup: pica_int.h pica_sc_light, 0 when lighting is off).
   Built with memset so the padding compares equal. ds: the Vulkan 1.1 mode's depth, stencil and culling state (ds_pack),
   dynamic state with Vulkan 1.3, where it stays 0 (in what was the struct's padding). Up to 2.0.8 sc had 30 entries
   (PKey30: pwr_shaders.bin's keys then, read by seed_load as unlit keys; #37 added the lighting setup). */
#define NSC 38
typedef struct { uint64_t vs; uint32_t blend; uint8_t blend_on, cmask, has_depth, gpu_vs, nd, pad[3]; uint32_t sc[NSC]; uint32_t ds; } PKey;
typedef struct { uint64_t vs; uint32_t blend; uint8_t blend_on, cmask, has_depth, gpu_vs, nd, pad[3]; uint32_t sc[30]; uint32_t ds; } PKey30;
_Static_assert(sizeof(PKey) == 176 && sizeof(PKey30) == 144, "PKey's size is in pwr_shaders.bin");
/* a draw's depth, stencil and culling state (draw_ds) */
typedef struct { VkCullModeFlags cull; VkCompareOp dop, sfn; VkStencilOp sop[3]; uint8_t dt, dw, ste, sref, scmask, swmask; } DsState;   /* sop: fail, depth fail, pass */
/* the part of it a Vulkan 1.1 pipeline holds (the stencil reference and masks stay dynamic): the compare op only with the
   depth test on, the stencil function and ops only with the stencil test on, so that fewer pipelines differ */
static uint32_t ds_pack(const DsState *s) {
    uint32_t d = 1u << 31 | (uint32_t)s->cull | (uint32_t)s->dt << 2 | (uint32_t)s->dw << 3 | (uint32_t)s->ste << 7;
    if (s->dt) d |= (uint32_t)s->dop << 4;
    if (s->ste) d |= (uint32_t)s->sfn << 8 | (uint32_t)s->sop[0] << 11 | (uint32_t)s->sop[1] << 14 | (uint32_t)s->sop[2] << 17;
    return d;
}
/* Pipelines: specialized ones are compiled on a worker thread; until one is ready its draws use the generic pipeline for the same
   fixed-function state (sc all 0: the shader reads its configuration from the uniforms), queued ahead of the others when missing;
   while neither is ready the draw is skipped (an object missing for a few frames instead of the game stopping). Skipping is only
   for screen-sized targets (eyes, screens: redrawn every frame) and ones drawn in each of the last 8 frames (shadows, bloom);
   anything else (the profile list's Mii icon, faces, the signature) may be drawn once and kept, so its draws wait for a
   pipeline compiled on the spot. Compiled pipelines are kept in
   pwr_pipelines.bin, so this mostly happens the first time an effect appears. PWR_VK_SYNC_PIPES=1: compile every pipeline when
   first needed, as before.
   A full table takes no new pipeline: a new effect draws with its generic one from then on. pwr_shaders.bin (below) keeps the
   SEED_KEEP most recently used, a quarter of the table, so that a run starts with room (#62: it kept every one, with 4096
   places; once 4096 had been saved, each run started full and every effect not seen before stayed on its generic pipeline). */
typedef struct { PKey k; VkPipeline p; atomic_int ready; VkPipeline sp; uint64_t used; } Pipe;   /* sp: compiled on the spot while p is still queued; used: use_clock at its last lookup (0: not in this run) */
#define MAX_PIPES 16384
#define SEED_KEEP 4096
static Pipe pipes[MAX_PIPES]; static int npipes; static uint64_t use_clock;
static int pipe_hash[2 * MAX_PIPES];   /* open addressing: index + 1 into pipes, 0 = empty */
static VkPipelineCache pcache; static atomic_int pcache_dirty; static double pcache_saved;   /* pwr_pipelines.bin in the working directory */
#define PQ_N (MAX_PIPES + 1)   /* (a ring of N holds N - 1: every pipe can be queued at once) */
static int pq[PQ_N], pq_head, pq_tail; static pthread_mutex_t pq_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t pq_cond = PTHREAD_COND_INITIALIZER;
static atomic_int pipes_pending;
int pica_vk_npipes(void) { GL_FWD(pica_gl_programs()); return npipes; }
static uint32_t pkey_hash(const PKey *k) { const uint8_t *b = (const uint8_t *)k; uint32_t h = 2166136261u; for (size_t i = 0; i < sizeof *k; i++) h = (h ^ b[i]) * 16777619u; return h; }
static VkBlendFactor bf(uint32_t f) {
    static const VkBlendFactor t[15] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE };
    return f < 15 ? t[f] : VK_BLEND_FACTOR_ONE;
}
static VkBlendOp bop(uint32_t e) {
    static const VkBlendOp t[5] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
    return e < 5 ? t[e] : VK_BLEND_OP_ADD;
}
static VkPipeline make_pipeline(const PKey *kp) {
    PKey k = *kp;
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = (VkShaderModule)(uintptr_t)k.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k.nd ? fs_nd_mod : fs_mod, .pName = "main" } };
    VkSpecializationMapEntry me[NSC]; for (uint32_t i = 0; i < NSC; i++) me[i] = (VkSpecializationMapEntry){ i, i * 4, 4 };
    VkSpecializationInfo spi = { NSC, me, sizeof k.sc, k.sc };
    st[1].pSpecializationInfo = &spi;
    VkVertexInputBindingDescription vb = { 0, sizeof(Vtx), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[6] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, pos) }, { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, col) },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, uv) }, { 3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vtx, uv[2]) },
        { 4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vtx, quat) }, { 5, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vtx, view) } };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = k.gpu_vs ? 0 : 1, .pVertexBindingDescriptions = &vb, .vertexAttributeDescriptionCount = k.gpu_vs ? 0 : 6, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba = { .blendEnable = k.blend_on,
        .srcColorBlendFactor = bf(k.blend >> 16 & 15), .dstColorBlendFactor = bf(k.blend >> 20 & 15), .colorBlendOp = bop(k.blend & 7),
        .srcAlphaBlendFactor = bf(k.blend >> 24 & 15), .dstAlphaBlendFactor = bf(k.blend >> 28 & 15), .alphaBlendOp = bop(k.blend >> 8 & 7),
        .colorWriteMask = k.cmask };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = sizeof dyn / sizeof *dyn, .pDynamicStates = dyn };
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf,
        .depthAttachmentFormat = k.has_depth ? depth_format : VK_FORMAT_UNDEFINED, .stencilAttachmentFormat = k.has_depth && has_stencil ? depth_format : VK_FORMAT_UNDEFINED };
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = playout };
    /* the depth, stencil and culling state from the key (static_ds: the Vulkan 1.1 mode, ARM's driver); the 1.1 mode's
       pipelines are for a render pass of these formats */
    static const VkDynamicState dyn11[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    if (static_ds) {
        uint32_t d = k.ds;
        rs.cullMode = d & 3; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        ds.depthTestEnable = d >> 2 & 1; ds.depthWriteEnable = d >> 3 & 1; ds.depthCompareOp = (VkCompareOp)(d >> 4 & 7);
        ds.stencilTestEnable = d >> 7 & 1;
        ds.front = ds.back = (VkStencilOpState){ .failOp = (VkStencilOp)(d >> 11 & 7), .passOp = (VkStencilOp)(d >> 17 & 7),
                                                 .depthFailOp = (VkStencilOp)(d >> 14 & 7), .compareOp = (VkCompareOp)(d >> 8 & 7) };
        dy.dynamicStateCount = sizeof dyn11 / sizeof *dyn11; dy.pDynamicStates = dyn11;
    }
    if (g_vk_rp) {
        ci.pNext = NULL;
        ci.renderPass = vk_rp_get(cf, VK_IMAGE_LAYOUT_GENERAL, VK_ATTACHMENT_LOAD_OP_LOAD, k.has_depth ? depth_format : VK_FORMAT_UNDEFINED, has_stencil,
                                  VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
    }
    VkPipeline p = VK_NULL_HANDLE; double t0 = now_ms();
    if (vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &p)) fprintf(stderr, "pica_vk: pipeline creation failed\n");
    static int ptrace = -1; if (ptrace < 0) ptrace = getenv("PWR_VK_PIPE_TRACE") != NULL;   /* each new pipeline's key, to spot keys that change every frame */
    if (ptrace) { fprintf(stderr, "vk: pipeline (%.0f ms) vs %llx blend %x/%u cmask %x depth %u nd %u sc", now_ms() - t0, (unsigned long long)k.vs, k.blend, k.blend_on, k.cmask, k.has_depth, k.nd);
                  for (int i = 0; i < NSC; i++) fprintf(stderr, " %x", k.sc[i]); fputc('\n', stderr); }
    atomic_store(&pcache_dirty, 1);
    return p;
}

static void *pipe_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&pq_lock);
        while (pq_head == pq_tail) pthread_cond_wait(&pq_cond, &pq_lock);
        int i = pq[pq_head]; pq_head = (pq_head + 1) % PQ_N;
        pthread_mutex_unlock(&pq_lock);
        pipes[i].p = make_pipeline(&pipes[i].k);
        atomic_store_explicit(&pipes[i].ready, 1, memory_order_release);
        atomic_fetch_sub(&pipes_pending, 1);
    }
    return NULL;
}

/* ---------------- the shader seed: shaders built at boot ----------------
   pwr_shaders.bin (beside pwr_pipelines.bin) lists every generated vertex shader (its key and SPIR-V) and every pipeline
   (its key, the vertex shader named by kind and key) the game has used. At start-up they are all built again (four
   threads, the pipeline cache making most of them quick), so an effect seen before no longer waits for its shaders the
   first time it appears in a session. The pipelines are written most recently used first, at most SEED_KEEP of them;
   the ones this run did not use keep their order from the file, so an effect no longer seen (or a key an older build
   made) falls off the end in time. The file names the vertex shader generator that wrote it (seed_stamp); another
   generator's is dropped and written again. pica_vk_preload(0) (--preload-shaders=off, the launcher's "Preload shaders") or
   PWR_NO_PRELOAD=1 leaves this out, and the file is left as it is. */
static int preload_on = 1; static atomic_int seed_dirty;
void pica_vk_preload(int on) {
    preload_on = on;
#ifdef MSR_OPENGL
    pica_gl_preload(on);   /* (its program cache too) */
#endif
}
void pica_vk_seed_dirty(void) { atomic_store(&seed_dirty, 1); }
int pica_vsgen_lookup(VkShaderModule mod, uint64_t *key);
int pica_vsgen_count(void);
int pica_vsgen_get(int i, uint64_t *key, const uint32_t **spv, size_t *size);
VkShaderModule pica_vsgen_preload(VkDevice dev, uint64_t key, const uint32_t *spv, size_t size);
const char *pica_vsgen_build(void);
#define SEED_MAGIC "MSRSHD01"
/* the vertex shader generator's source: its saved SPIR-V must come from the same generator. Pipeline keys from another
   build of this file are harmless (make_pipeline builds a key with today's code; an outdated one is just never used),
   so a rebuild no longer drops the file (it did until 2026-11-02, and every effect then compiled again in play). */
static void seed_stamp(char out[64]) { memset(out, 0, 64); snprintf(out, 64, "%s%s", pica_vsgen_build(), g_vk_rp ? " vk11" : static_ds ? " ds" : ""); }   /* (the 1.1 mode: its own SPIR-V and keys; static_ds: its own keys) */

typedef struct { uint32_t kind; uint64_t vkey; PKey k; uint64_t used; uint32_t idx; } SeedPipe;   /* (used, idx: for the order; not written) */
static int seed_cmp(const void *a, const void *b) {
    const SeedPipe *x = a, *y = b;
    if (x->used != y->used) return x->used > y->used ? -1 : 1;   /* the most recently used first */
    return x->idx < y->idx ? -1 : x->idx > y->idx;   /* the rest (unused in this run) in the file's order */
}
static void seed_save(SeedPipe *sp, uint32_t np) {
    qsort(sp, np, sizeof *sp, seed_cmp);
    if (np > SEED_KEEP) np = SEED_KEEP;
    FILE *f = fopen("pwr_shaders.bin.tmp", "wb");
    if (!f) return;
    uint32_t pk = sizeof(PKey), nvs = 0; char stamp[64]; seed_stamp(stamp);
    int nc = pica_vsgen_count();
    for (int i = 0; i < nc; i++) { uint64_t k; const uint32_t *s; size_t n; nvs += (uint32_t)pica_vsgen_get(i, &k, &s, &n); }
    fwrite(SEED_MAGIC, 1, 8, f); fwrite(stamp, 1, 64, f); fwrite(&pk, 4, 1, f); fwrite(&nvs, 4, 1, f); fwrite(&np, 4, 1, f);
    uint32_t written = 0;
    for (int i = 0; i < nc && written < nvs; i++) {
        uint64_t k; const uint32_t *s; size_t n;
        if (!pica_vsgen_get(i, &k, &s, &n)) continue;
        uint32_t n32 = (uint32_t)n; fwrite(&k, 8, 1, f); fwrite(&n32, 4, 1, f); fwrite(s, 1, n, f); written++;
    }
    for (uint32_t i = 0; i < np; i++) { fwrite(&sp[i].kind, 4, 1, f); fwrite(&sp[i].vkey, 8, 1, f); fwrite(&sp[i].k, sizeof sp[i].k, 1, f); }
    int ok = !ferror(f) && written == nvs; fclose(f);
    extern int rt_replace_file(const char *tmp, const char *dst);
    if (ok) rt_replace_file("pwr_shaders.bin.tmp", "pwr_shaders.bin"); else remove("pwr_shaders.bin.tmp");
}
/* the pipeline keys worth saving, taken on the GX thread (pipes[] is its); the saver thread writes them */
static SeedPipe *seed_snapshot(uint32_t *np) {
    SeedPipe *sp = malloc((size_t)(npipes ? npipes : 1) * sizeof *sp); uint32_t n = 0;
    if (!sp) { *np = 0; return NULL; }
    for (int i = 0; i < npipes; i++) {
        if (!atomic_load(&pipes[i].ready) || !pipes[i].p) continue;
        PKey k = pipes[i].k; uint32_t kind = 0; uint64_t vkey = 0;
        VkShaderModule m = (VkShaderModule)(uintptr_t)k.vs;
        if (m == vs_mod) kind = 0; else if (m == vsi_mod) kind = 1; else if (pica_vsgen_lookup(m, &vkey)) kind = 2; else continue;
        k.vs = 0; sp[n].kind = kind; sp[n].vkey = vkey; sp[n].k = k; sp[n].used = pipes[i].used; sp[n].idx = (uint32_t)i; n++;
    }
    *np = n; return sp;
}
/* pwr_pipelines.bin: the driver's pipeline cache (VkPipelineCache is internally synchronized: read while pipelines are
   being made) */
static void pcache_save(void) {
    size_t n = 0;
    if (vkGetPipelineCacheData(dev, pcache, &n, NULL) || !n) return;
    void *data = malloc(n); FILE *f;
    if (data && !vkGetPipelineCacheData(dev, pcache, &n, data) && (f = fopen("pwr_pipelines.bin.tmp", "wb"))) {
        int ok = fwrite(data, 1, n, f) == n; fclose(f);
        extern int rt_replace_file(const char *tmp, const char *dst);
        if (ok) rt_replace_file("pwr_pipelines.bin.tmp", "pwr_pipelines.bin"); else remove("pwr_pipelines.bin.tmp");
    }
    free(data);
}
/* The saves run on a thread of their own: on the GX thread they took 30-100 ms (about 21 MB serialized and written) every
   5 s while new pipelines kept appearing, a frame of that length each time (firing in combat). */
static pthread_mutex_t sv_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t sv_cond = PTHREAD_COND_INITIALIZER;
static int sv_busy, sv_pcache; static SeedPipe *sv_seed; static uint32_t sv_np;
static void *saver(void *arg) {
    (void)arg;
    k_background_thread();
    for (;;) {
        pthread_mutex_lock(&sv_lock);
        while (!sv_busy) pthread_cond_wait(&sv_cond, &sv_lock);
        SeedPipe *sp = sv_seed; uint32_t np = sv_np; int pc = sv_pcache; sv_seed = NULL; sv_pcache = 0;
        pthread_mutex_unlock(&sv_lock);
        double t0 = now_ms();
        if (sp) { seed_save(sp, np); free(sp); }
        double t1 = now_ms();
        if (pc) pcache_save();
        if (getenv("PWR_HITCH")) fprintf(stderr, "saver: shader seed %.1f ms, pipeline cache %.1f ms (at %.0f ms)\n", t1 - t0, now_ms() - t1, t0);
        pthread_mutex_lock(&sv_lock); sv_busy = 0; pthread_cond_broadcast(&sv_cond); pthread_mutex_unlock(&sv_lock);
    }
    return NULL;
}
/* hand the saves to the saver (0: it is still busy with the last ones; try again later) */
static int saves_start(int seed, int pc) {
    static int started;
    pthread_mutex_lock(&sv_lock);
    if (sv_busy) { pthread_mutex_unlock(&sv_lock); return 0; }
    if (!started) { pthread_t th; if (pthread_create(&th, NULL, saver, NULL)) { pthread_mutex_unlock(&sv_lock); return 0; } pthread_detach(th); started = 1; }
    if (seed) sv_seed = seed_snapshot(&sv_np);
    sv_pcache = pc; sv_busy = 1; pthread_cond_broadcast(&sv_cond);
    pthread_mutex_unlock(&sv_lock);
    return 1;
}
/* at exit: the last saves land before the process ends */
void pica_vk_saves_wait(void) {
    GL_FWD_VOID(pica_gl_saves_wait());
    pthread_mutex_lock(&sv_lock);
    while (sv_busy) pthread_cond_wait(&sv_cond, &sv_lock);
    pthread_mutex_unlock(&sv_lock);
}

static int *preload_idx; static int preload_n; static atomic_int preload_next;   /* the pipes registered by seed_load */
static void *preload_worker(void *arg) {
    (void)arg;
    for (int i; (i = atomic_fetch_add(&preload_next, 1)) < preload_n;) {
        Pipe *e = &pipes[preload_idx[i]];
        e->p = make_pipeline(&e->k);
        atomic_store_explicit(&e->ready, 1, memory_order_release);
    }
    return NULL;
}

static void seed_load(void) {
    FILE *f = fopen("pwr_shaders.bin", "rb");
    if (!f) return;
    double t0 = now_ms();
    char magic[8], stamp[64], want[64]; uint32_t pk = 0, nvs = 0, np = 0; seed_stamp(want);
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, SEED_MAGIC, 8) || fread(stamp, 1, 64, f) != 64 || memcmp(stamp, want, 64)) {
        fprintf(stderr, "pica_vk: pwr_shaders.bin is from another build: shaders are built when needed and saved again\n");
        fclose(f); return;
    }
    if (fread(&pk, 4, 1, f) != 1 || (pk != sizeof(PKey) && pk != sizeof(PKey30)) ||
        fread(&nvs, 4, 1, f) != 1 || fread(&np, 4, 1, f) != 1 || nvs > 65536 || np > MAX_PIPES) { fclose(f); return; }
    uint32_t vs_ok = 0;
    for (uint32_t i = 0; i < nvs; i++) {
        uint64_t k; uint32_t n;
        if (fread(&k, 8, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || n > (1u << 24)) { fclose(f); return; }
        uint32_t *s = malloc(n ? n : 4);
        if (!s || fread(s, 1, n, f) != n) { free(s); fclose(f); return; }
        vs_ok += pica_vsgen_preload(dev, k, s, n) != VK_NULL_HANDLE;
        free(s);
    }
    preload_idx = calloc(np ? np : 1, sizeof *preload_idx); preload_n = 0;
    for (uint32_t i = 0; i < np; i++) {
        uint32_t kind; uint64_t vkey; PKey k;
        if (fread(&kind, 4, 1, f) != 1 || fread(&vkey, 8, 1, f) != 1) break;
        if (pk == sizeof(PKey30)) {   /* 2.0.8's keys: the same without the lighting setup, so only the unlit ones still fit */
            PKey30 o;
            if (fread(&o, sizeof o, 1, f) != 1) break;
            if (o.sc[28]) continue;
            memset(&k, 0, sizeof k);
            k.vs = o.vs; k.blend = o.blend; k.blend_on = o.blend_on; k.cmask = o.cmask; k.has_depth = o.has_depth; k.gpu_vs = o.gpu_vs; k.nd = o.nd;
            memcpy(k.sc, o.sc, sizeof o.sc); k.ds = o.ds;
        } else if (fread(&k, sizeof k, 1, f) != 1) break;
        if (!light_spec && k.sc[28] && k.sc[32] < 0x80000000u) continue;   /* (a lighting setup built in: not here) */
        VkShaderModule m = kind == 0 ? vs_mod : kind == 1 ? vsi_mod : pica_vsgen_preload(dev, vkey, NULL, 0);
        if (!m) continue;
        k.vs = (uint64_t)(uintptr_t)m;
        /* registered as pipe_get would (not yet ready), then built by the threads below */
        uint32_t hs = pkey_hash(&k) & (2 * MAX_PIPES - 1), j; int dup = 0;
        for (j = hs; pipe_hash[j]; j = (j + 1) & (2 * MAX_PIPES - 1)) if (!memcmp(&pipes[pipe_hash[j] - 1].k, &k, sizeof k)) { dup = 1; break; }
        if (dup || npipes >= MAX_PIPES) continue;
        Pipe *e = &pipes[npipes]; e->k = k; e->p = e->sp = VK_NULL_HANDLE; e->used = 0; atomic_store(&e->ready, 0);
        pipe_hash[j] = ++npipes;
        preload_idx[preload_n++] = (int)(e - pipes);
    }
    fclose(f);
    pthread_t th[4]; int nt = preload_n > 64 ? 4 : preload_n > 0 ? 1 : 0;
    atomic_store(&preload_next, 0);
    for (int i = 0; i < nt; i++) pthread_create(&th[i], NULL, preload_worker, NULL);
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
    free(preload_idx); preload_idx = NULL;
    fprintf(stderr, "pica_vk: preloaded %u vertex shaders and %d pipelines in %.0f ms\n", vs_ok, preload_n, now_ms() - t0);
}

/* The threads that compile pipelines in play: three; on a Mac the performance cores less two, 3 to 8. A draw whose pipeline
   is still compiling uses its generic one, which Apple's GPUs run about 13 times as long as a specialized pipeline
   (pica.frag GENERIC_SELECTS), and a compile that Metal has not cached takes 30 ms or more, a fifth of them 200-480 ms. On
   an M3 Max at 7x from empty caches (Metal's too, 2026-11-18), the frames' time over 8.3 ms through start-up and a quick
   load: 1.59 s with three, 1.23 s with six, 1.14 s with eight; frames over 50 ms 9-12, then 4-8. The game's threads stay
   ahead of them (k_game_thread). PWR_VK_PIPE_THREADS=<n> sets the number (A/B). */
static int pipe_threads(void) {
    const char *e = getenv("PWR_VK_PIPE_THREADS");
    if (e && atoi(e) > 0) return atoi(e) > 16 ? 16 : atoi(e);
#ifdef __APPLE__
    int p = 0; size_t n = sizeof p;
    if (sysctlbyname("hw.perflevel0.physicalcpu", &p, &n, NULL, 0) || p <= 0) p = k_cpu_threads() / 2;
    return p - 2 < 3 ? 3 : p - 2 > 8 ? 8 : p - 2;
#else
    return 3;   /* (a new area or effect brings dozens) */
#endif
}

/* the pipe for k, created now (sync) or queued for the worker (urgent: ahead of the others); NULL when the table is full */
static Pipe *pipe_get(const PKey *k, int sync, int urgent) {
    uint32_t hs = pkey_hash(k) & (2 * MAX_PIPES - 1), j;
    for (j = hs; pipe_hash[j]; j = (j + 1) & (2 * MAX_PIPES - 1))
        if (!memcmp(&pipes[pipe_hash[j] - 1].k, k, sizeof *k)) { Pipe *e = &pipes[pipe_hash[j] - 1]; e->used = ++use_clock; return e; }
    if (npipes >= MAX_PIPES) {
        static int told; if (!told) { told = 1; fprintf(stderr, "pica_vk: the pipeline table is full (%d): new effects draw with their generic pipeline\n", MAX_PIPES); }
        return NULL;
    }
    Pipe *e = &pipes[npipes]; e->k = *k; e->p = e->sp = VK_NULL_HANDLE; e->used = ++use_clock; atomic_store(&e->ready, 0);
    pipe_hash[j] = ++npipes;
    atomic_store(&seed_dirty, 1);
    if (sync) {
        double t0 = now_ms(); e->p = make_pipeline(k); bs.pipe_ms += now_ms() - t0; bs.pipes++;
        atomic_store_explicit(&e->ready, 1, memory_order_release);
        if (getenv("PWR_VK_PIPE_TRACE")) fprintf(stderr, "vk: pipeline compiled on the spot for target %08x\n", cur_c ? cur_c->addr : 0);
    } else {
        static pthread_t th; static int started;
        if (!started) {
            started = 1; const int nt = pipe_threads();
            for (int t = 0; t < nt; t++) if (!pthread_create(&th, NULL, pipe_worker, NULL)) pthread_detach(th);
            fprintf(stderr, "pica_vk: %d pipeline compile threads\n", nt);
        }
        atomic_fetch_add(&pipes_pending, 1);
        pthread_mutex_lock(&pq_lock);
        if (urgent) { pq_head = (pq_head + PQ_N - 1) % PQ_N; pq[pq_head] = (int)(e - pipes); }
        else { pq[pq_tail] = (int)(e - pipes); pq_tail = (pq_tail + 1) % PQ_N; }
        pthread_cond_signal(&pq_cond); pthread_mutex_unlock(&pq_lock);
    }
    return e;
}

/* must: the draw cannot be skipped */
static VkPipeline pipeline_for(PKey k, int must) {
    static int sync_all = -1; if (sync_all < 0) sync_all = getenv("PWR_VK_SYNC_PIPES") != NULL;
    Pipe *e = pipe_get(&k, sync_all || must, 0);
    if (e && atomic_load_explicit(&e->ready, memory_order_acquire)) return e->p;
    if (e && must) {
        if (!e->sp) {
            double t0 = now_ms(); GX_WAIT("compiling a pipeline it needs at once", e->sp = make_pipeline(&k)); bs.pipe_ms += now_ms() - t0; bs.pipes++;
            if (getenv("PWR_VK_PIPE_TRACE")) fprintf(stderr, "vk: pipeline compiled on the spot for target %08x\n", cur_c ? cur_c->addr : 0);
        }
        return e->sp;
    }
    if (k.sc[0] == 0) return VK_NULL_HANDLE;   /* a generic pipeline that is still compiling */
    PKey g = k; memset(g.sc, 0, sizeof g.sc);   /* not ready yet: the generic pipeline for the same fixed-function state */
    Pipe *f = pipe_get(&g, 0, 1);
    return f && atomic_load_explicit(&f->ready, memory_order_acquire) ? f->p : VK_NULL_HANDLE;   /* neither: the draw is skipped */
}

/* ---------------- init ---------------- */
static int init(void) {
    if (video_vk(&phys, &dev, &queue, &qfam)) return -1;
    {   /* the phones' drivers' ways (static_ds, no_interp), before the saved pipelines' keys are read */
        const char *e = getenv("PWR_VK_STATIC_DS");
        /* RADV from Mesa 26.3 on: a draw with the depth state as dynamic state crashed inside the driver
           (#86, #91, #92, 2026-11: SIGSEGV in vkCmdDrawIndexed at the first 3D draw, on Renoir, an RX 6700 XT and an
           RX 7700S, all Mesa 26.3.1; 26.2 is fine; other projects saw the same and got by with the state in the
           pipelines). PWR_VK_STATIC_DS=0 or 1 decides on any driver. */
        const int radv_263 = g_vk_driver_id == VK_DRIVER_ID_MESA_RADV && g_vk_driver_version >= VK_MAKE_VERSION(26, 3, 0);
        static_ds = g_vk_rp || (e ? atoi(e) != 0 : g_vk_driver_id == VK_DRIVER_ID_ARM_PROPRIETARY || radv_263);
        if (radv_263 && !e && !g_vk_rp)
            fprintf(stderr, "pica_vk: RADV %u.%u: the depth and stencil state in the pipelines (its dynamic state crashed in 26.3)\n",
                    g_vk_driver_version >> 22, (g_vk_driver_version >> 12) & 0x3ff);
#ifdef __ANDROID__
        no_interp = 1;
#endif
        if ((e = getenv("PWR_VK_GPU_INTERP"))) no_interp = !atoi(e);
        if (static_ds && !g_vk_rp) fprintf(stderr, "pica_vk: depth and stencil state in the pipelines (not dynamic state)\n");
        if (no_interp) fprintf(stderr, "pica_vk: vertex shaders not yet translated run on the CPU (no GPU interpreter)\n");
    }
    {   /* the depth format (depth_format, above). PWR_VK_NO_D32S8=1: as a GPU without D32S8 (Adreno 6xx's, #53), on any
           GPU; PWR_VK_DEPTH=d32s8, d24s8 or d32: that format if the GPU has it (A/B) */
        const char *force = getenv("PWR_VK_DEPTH");
        static const struct { VkFormat f; const char *name; int stencil, d24; } fmts[] = {
            { VK_FORMAT_D32_SFLOAT_S8_UINT, "d32s8", 1, 0 }, { VK_FORMAT_D24_UNORM_S8_UINT, "d24s8", 1, 1 }, { VK_FORMAT_D32_SFLOAT, "d32", 0, 0 } };
        depth_format = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 3 && depth_format == VK_FORMAT_UNDEFINED; i++) {
            if (force && *force && strcmp(force, fmts[i].name)) continue;
            if (i == 0 && getenv("PWR_VK_NO_D32S8")) continue;
            /* (the uploads and write-backs copy it too; asked of the new D24S8 only, the others' check is as in 2.0.8) */
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | (fmts[i].d24 ? VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT : 0);
            VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(phys, fmts[i].f, &fp);
            if ((fp.optimalTilingFeatures & need) != need) continue;
            depth_format = fmts[i].f; has_stencil = fmts[i].stencil; depth_d24 = fmts[i].d24;
        }
        if (depth_format == VK_FORMAT_UNDEFINED) { fprintf(stderr, "pica_vk: no depth format for the targets%s\n", force ? " (PWR_VK_DEPTH)" : ""); return -1; }
        if (depth_format == VK_FORMAT_D24_UNORM_S8_UINT) fprintf(stderr, "pica_vk: depth targets in D24_UNORM_S8_UINT%s\n", force ? " (PWR_VK_DEPTH)" : " (no D32_SFLOAT_S8_UINT)");
        if (!has_stencil) fprintf(stderr, "pica_vk: depth targets in D32_SFLOAT: stencil test unavailable\n");
    }
    ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    { VkFormatProperties dp; vkGetPhysicalDeviceFormatProperties(phys, depth_format, &dp);
      depth_blit = (dp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) == (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
      if (getenv("PWR_VK_NO_DEPTH_BLIT")) depth_blit = 0; }   /* PWR_VK_NO_DEPTH_BLIT=1: as a GPU that can't (phones'), on any GPU */
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    if (vkCreateCommandPool(dev, &pci, NULL, &cpool)) return -1;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 * MAX_PARTS };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (int k = 0; k < NSETS; k++) if (vkAllocateCommandBuffers(dev, &cai, &sets[k].cb[0][0]) || vkCreateFence(dev, &fi, NULL, &sets[k].fence)) return -1;
    memcpy(cb_part, sets[0].cb, sizeof cb_part); fence = sets[0].fence; cur_set = 0;
    cb_up = cb_part[0][0]; cb_draw = cb_part[0][1];
    if (vkCreateFence(dev, &fi, NULL, &mat_fence)) return -1;
    for (int k = 0; k < NSCAN_CB; k++) if (vkCreateFence(dev, &fi, NULL, &scan_fences[k])) return -1;
    done_init();
    VkCommandBufferAllocateInfo sai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(dev, &sai, &cb_mat)) return -1;
    for (int k = 0; k < NSCAN_CB; k++) if (vkAllocateCommandBuffers(dev, &sai, &cb_scans[k])) return -1;
    VkDescriptorSetLayoutBinding b[8] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = vk_push_layout_flags(), .bindingCount = 8, .pBindings = b };
    if (vkCreateDescriptorSetLayout(dev, &dci, NULL, &dsl)) return -1;
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    if (vkCreatePipelineLayout(dev, &lci, NULL, &playout)) return -1;
    vk_push_layout(playout, dsl);
    const int v11 = g_vk_rp;   /* the Vulkan 1.1 mode's SPIR-V */
    VkShaderModuleCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = v11 ? sizeof vert_spv11 : sizeof vert_spv, .pCode = v11 ? vert_spv11 : vert_spv };
    if (vkCreateShaderModule(dev, &sci, NULL, &vs_mod)) return -1;
    sci.codeSize = v11 ? sizeof vs_spv11 : sizeof vs_spv; sci.pCode = v11 ? vs_spv11 : vs_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &vsi_mod)) return -1;
    sci.codeSize = v11 ? sizeof frag_spv11 : sizeof frag_spv; sci.pCode = v11 ? frag_spv11 : frag_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &fs_mod)) return -1;
    sci.codeSize = v11 ? sizeof frag_nd_spv11 : sizeof frag_nd_spv; sci.pCode = v11 ? frag_nd_spv11 : frag_nd_spv;
    if (vkCreateShaderModule(dev, &sci, NULL, &fs_nd_mod)) return -1;
    {
        static const char *const dbg_names[] = { "", "scissor", "nodraw", "half", "simplefs", "nolight", "notex", "nofragdepth" };
        const char *e = getenv("PWR_VK_DBG");
        for (int i = 1; e && i < (int)(sizeof dbg_names / sizeof *dbg_names); i++) if (!strcmp(e, dbg_names[i])) vk_dbg = i;
        if (vk_dbg) fprintf(stderr, "pica_vk: PWR_VK_DBG=%s: a GPU cost test, the picture is wrong\n", dbg_names[vk_dbg]);
        if (vk_dbg == DBG_SIMPLEFS) {
            VkShaderModule m;
            sci.codeSize = sizeof frag_simple_spv; sci.pCode = frag_simple_spv;
            if (!vkCreateShaderModule(dev, &sci, NULL, &m)) fs_mod = fs_nd_mod = m;
        }
    }
    {   /* the lighting setup per material (#37), not with Qualcomm's own Adreno driver: in 2.0.9 an Adreno 830's shader
           compiler crashed building it (#37, #58: SIGSEGV in libllvm-qgl.so inside vkCreateGraphicsPipelines at the first
           lit draw, after a "pipeline creation failed"); there lighting reads the registers, as 2.0.8 did. Mesa's Turnip on
           the same GPUs (a GPU driver the player installed: vk_load.c) has a compiler of its own. PWR_VK_LIGHT_SPEC=0|1
           chooses. */
        const char *e = getenv("PWR_VK_LIGHT_SPEC");
        light_spec = e ? atoi(e) != 0 : g_vk_driver_id != VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
        if (!light_spec)
            fprintf(stderr, "pica_vk: lighting read from the registers, not built into each material's shader%s\n",
                    e ? " (PWR_VK_LIGHT_SPEC=0)" : " (Qualcomm's Adreno driver; PWR_VK_LIGHT_SPEC=1 builds it in)");
    }
    {   /* pipelines compiled in earlier runs (the driver checks that the data fits this GPU and driver) */
        size_t n = 0; void *data = NULL; FILE *f = fopen("pwr_pipelines.bin", "rb");
        if (f) { fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET); if (sz > 0 && (data = malloc((size_t)sz)) && fread(data, 1, (size_t)sz, f) == (size_t)sz) n = (size_t)sz; fclose(f); }
        if (n) {   /* another GPU's or driver's (Android: a GPU driver the player switched to, vk_load.c, on the same GPU):
                      not given to this one, whose check of it is then not relied on. The header: size, version, vendor,
                      device (32-bit, least significant byte first), then the cache's UUID. */
            VkPhysicalDeviceProperties dp; vkGetPhysicalDeviceProperties(phys, &dp);
            const uint8_t *h = data; uint32_t hv[4] = { 0 };
            if (n >= 32) for (int i = 0; i < 4; i++) hv[i] = (uint32_t)h[4 * i] | (uint32_t)h[4 * i + 1] << 8 | (uint32_t)h[4 * i + 2] << 16 | (uint32_t)h[4 * i + 3] << 24;
            if (n < 32 || hv[0] < 32 || hv[2] != dp.vendorID || hv[3] != dp.deviceID || memcmp(h + 16, dp.pipelineCacheUUID, VK_UUID_SIZE)) {
                fprintf(stderr, "pica_vk: pwr_pipelines.bin is another GPU's or driver's: its pipelines are compiled again\n");
                n = 0;
            }
        }
        VkPipelineCacheCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = n, .pInitialData = n ? data : NULL };
        if (vkCreatePipelineCache(dev, &pci, NULL, &pcache)) { pci.initialDataSize = 0; pci.pInitialData = NULL; vkCreatePipelineCache(dev, &pci, NULL, &pcache); }
        free(data);
    }
    for (int k = NSETS - 1; k >= 0; k--) {   /* each set's rings (set 0's left current) */
        /* sizes for one batch (a full ring ends it early; a draw must fit an empty one, or it is dropped); a big upload
           gets its own buffer (up_alloc); downloads are at 1x, except a depth target's when its format cannot be blitted
           (dl_size). The twelve sets' rings are host-visible memory, which integrated graphics take from the computer's
           RAM (#70: a laptop with 3.7 GB): about 43 MB a set at 2x until 2.1.0 (500 MB in all), now 32 MB. Measured
           (2026-11-18, the title, two saves in play and the pause map, at 2x) as the most a batch used / the largest single
           allocation: indices 342 / 54 KB (at most 768 KB: 3 x 65536 a draw), uniforms 896 / 2.3 KB, light tables 294 /
           24.5 KB, attributes 1.4 MB / 432 KB, programs 297 / 16.9 KB; each ring keeps at least 2.3x the batch's. Vertices
           (the CPU-shaded draws: shaders not yet translated, Android's interpreter) and downloads are as they were;
           uploads filled their 8 MB while loading. */
        if (ring_init(&vbuf, 4u << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0) || ring_init(&ibuf, 1u << 20, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, 0) ||
            ring_init(&ubuf, 2u << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0) || ring_init(&lbuf, 1u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0) ||
            ring_init(&upbuf, 8u << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0) || ring_init(&dlbuf, dl_size(cur_scale), VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1) ||
            ring_init(&abuf, 4u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0) || ring_init(&pbuf, 1u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0)) return -1;
        for (int r = 0; r < 8; r++) sets[k].rings[r] = *set_ring_ptr[r];
    }
    gpu_vs = getenv("PWR_VK_CPU_VS") == NULL;
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(phys, &pp); ts_period = pp.limits.timestampPeriod;
    VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 + 2 * PQ_MAX };
    /* the GPU's time per batch, always (main.c's 2 s load line): two timestamps a batch, and two for each of its first
       PQ_MAX passes, read once its fence is waited for */
    for (int k = 0; k < NSETS; k++) if (!pp.limits.timestampComputeAndGraphics || vkCreateQueryPool(dev, &qi, NULL, &sets[k].qp)) sets[k].qp = VK_NULL_HANDLE;
    /* 1x1 white texture for disabled units */
    begin_batch();
    img_create(&white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    to_general(cb_up, white.img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkDeviceSize off = ring_alloc(&upbuf, 4, 4); memset(upbuf.ptr + off, 255, 4);
    VkBufferImageCopy cp = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 1, 1, 1 } };
    vkCmdCopyBufferToImage(cb_up, upbuf.buf, white.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    pica_vk_flush();
    msr_textures_set_stager(stage_make, stage_drop);   /* texture packs: uploads prepared on their workers */
    if (preload_on && !getenv("PWR_NO_PRELOAD")) seed_load();
    fprintf(stderr, "pica_vk: hardware renderer on%s\n", g_vk_rp ? " (Vulkan 1.1: render passes, depth and stencil state in the pipelines)" : "");
    return 0;
}

int pica_vk_gpu_vs(void) { GL_FWD(pica_gl_gpu_vs()); return gpu_vs; }

int pica_vk_enabled(void) {
    if (state < 0) {
        const char *e = getenv("PWR_RENDERER");
        vtrace = getenv("PWR_VK_TRACE") != NULL;
#ifdef MSR_OPENGL
        if (video_gl()) {   /* presenting with OpenGL: its renderer (pica_gl.c), else the software one */
            state = 0;
            if (!(e && !strcmp(e, "sw")) && pica_gl_init()) fprintf(stderr, "pica_gl: unavailable, using the software renderer\n");
            return pica_gl_on();
        }
#endif
        state = (e && !strcmp(e, "sw")) ? 0 : init() ? 0 : 1;
        if (!state && !(e && !strcmp(e, "sw"))) fprintf(stderr, "pica_vk: unavailable, using the software renderer\n");
    }
    GL_FWD(1);
    return state;
}

/* ---------------- passes ---------------- */
/* ---------------- deferred draws ---------------- */
typedef struct {
    Surf *c, *d; VkPipeline p; VkViewport vp; VkRect2D sc; float bc[4]; VkCullModeFlags cull; VkCompareOp dop;
    uint8_t dt, dw, gpu, ste, sref, scmask, swmask; VkCompareOp sfn; VkStencilOp sop[3];   /* sop: fail, depth fail, pass */
    VkDescriptorBufferInfo b[5]; VkDescriptorImageInfo ii[3]; VkDeviceSize voff, ioff; uint32_t nidx;
} DrawRec;
static DrawRec *recs; static uint32_t nrec, caprec, seg = 1;

static void replay(const DrawRec *r, VkPipeline *bound) {
    static unsigned dn; const int dbg = vk_dbg;   /* (GPU-cost tests: vk_dbg, above) */
    if (dbg == DBG_HALF && (dn++ & 1)) return;
    VkRect2D one = { { 0, 0 }, { 1, 1 } };
    if (r->p != *bound) { vkCmdBindPipeline(cb_draw, VK_PIPELINE_BIND_POINT_GRAPHICS, r->p); *bound = r->p; }
    /* dynamic state: only what changed since the previous draw of this command buffer (st_valid is cleared when a command buffer begins) */
    static VkViewport lvp; static VkRect2D lsc; static float lbc[4]; static VkCullModeFlags lcull; static VkCompareOp ldop; static uint8_t ldt, ldw;
    if (!st_valid || memcmp(&lvp, &r->vp, sizeof lvp)) { vkCmdSetViewport(cb_draw, 0, 1, &r->vp); lvp = r->vp; }
    if (!st_valid || memcmp(&lsc, &r->sc, sizeof lsc)) { vkCmdSetScissor(cb_draw, 0, 1, dbg == DBG_SCISSOR ? &one : &r->sc); lsc = r->sc; }
    if (!st_valid || memcmp(lbc, r->bc, sizeof lbc)) { vkCmdSetBlendConstants(cb_draw, r->bc); memcpy(lbc, r->bc, sizeof lbc); }
    static uint8_t lste, lsref, lscm, lswm; static VkCompareOp lsfn; static VkStencilOp lsop[3];
    if (!static_ds) {   /* (static_ds: in the pipeline) */
        if (!st_valid) vkCmdSetFrontFace(cb_draw, VK_FRONT_FACE_COUNTER_CLOCKWISE);
        if (!st_valid || lcull != r->cull) { vkCmdSetCullMode(cb_draw, r->cull); lcull = r->cull; }
        if (!st_valid || ldt != r->dt) { vkCmdSetDepthTestEnable(cb_draw, r->dt); ldt = r->dt; }
        if (!st_valid || ldw != r->dw) { vkCmdSetDepthWriteEnable(cb_draw, r->dw); ldw = r->dw; }
        if (!st_valid || ldop != r->dop) { vkCmdSetDepthCompareOp(cb_draw, r->dop); ldop = r->dop; }
        if (!st_valid || lste != r->ste) { vkCmdSetStencilTestEnable(cb_draw, r->ste); lste = r->ste; }
    }
    if (r->ste || !st_valid) {
        if (!static_ds && (!st_valid || lsfn != r->sfn || memcmp(lsop, r->sop, sizeof lsop))) {
            vkCmdSetStencilOp(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->sop[0], r->sop[2], r->sop[1], r->sfn); lsfn = r->sfn; memcpy(lsop, r->sop, sizeof lsop); }
        if (!st_valid || lsref != r->sref) { vkCmdSetStencilReference(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->sref); lsref = r->sref; }
        if (!st_valid || lscm != r->scmask) { vkCmdSetStencilCompareMask(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->scmask); lscm = r->scmask; }
        if (!st_valid || lswm != r->swmask) { vkCmdSetStencilWriteMask(cb_draw, VK_STENCIL_FACE_FRONT_AND_BACK, r->swmask); lswm = r->swmask; }
    }
    st_valid = 1;
    VkWriteDescriptorSet w[8];
    static const uint32_t bind[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    static const VkDescriptorType ty[8] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    for (int i = 0; i < 8; i++) {
        w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = bind[i], .descriptorCount = 1, .descriptorType = ty[i] };
        if (i < 2) w[i].pBufferInfo = &r->b[i]; else if (i < 5) w[i].pImageInfo = &r->ii[i - 2]; else w[i].pBufferInfo = &r->b[i - 3];
    }
    vk_push(&sets[cur_set].push, cb_draw, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, r->gpu ? 8 : 5, w);
    if (!r->gpu) vkCmdBindVertexBuffers(cb_draw, 0, 1, &vbuf.buf, &r->voff);
    vkCmdBindIndexBuffer(cb_draw, ibuf.buf, r->ioff, VK_INDEX_TYPE_UINT32);
    if (dbg != DBG_NODRAW) vkCmdDrawIndexed(cb_draw, r->nidx, 1, 0, 0, 0);
}

/* A pass whose draws neither test nor write depth or stencil (the game's full-screen effects: four in five passes, with
   the scene's depth buffer still set) keeps the depth attachment its pipelines were made for, but on a tiled GPU
   (phones) loading and storing it costs a full read and write of the image for nothing: there it is neither loaded nor
   stored (LOAD_OP_NONE and STORE_OP_NONE: its contents stay as they are), where the device has them (VK_KHR/EXT_load_store_op_none). Each pass is timed by its kind (g_vk_gpu_depth_us, g_vk_gpu_flat_us). */
static int pass_q = -1;   /* the open pass's timestamp pair, or -1 */
static void begin_rendering(Surf *c, Surf *d, int depth_used) {
    /* an earlier pass may have written these attachments, or a target this pass samples */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
    VkRenderingAttachmentInfo ca = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = c->im.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingAttachmentInfo da = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = d ? d->im.view : VK_NULL_HANDLE,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    static int keep_depth = -1; if (keep_depth < 0) keep_depth = getenv("PWR_VK_DEPTH_LOADSTORE") != NULL;   /* A/B: as before */
    if (!depth_used) g_vk_passes_flat++;
    if (d && !depth_used) {
        if (g_vk_attachment_none && !keep_depth) {
            da.loadOp = (VkAttachmentLoadOp)1000400000;     /* VK_ATTACHMENT_LOAD_OP_NONE (KHR, EXT) */
            da.storeOp = (VkAttachmentStoreOp)1000301000;   /* VK_ATTACHMENT_STORE_OP_NONE */
        }
    }
    BatchSet *bt = &sets[cur_set];
    pass_q = -1;
    if (bt->qp && bt->npq < PQ_MAX) {
        pass_q = bt->npq++; bt->pq_depth[pass_q] = (uint8_t)depth_used;
        vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, bt->qp, 2 + 2 * (uint32_t)pass_q);
    }
    VkExtent2D size = { c->w * (uint32_t)cur_scale, c->h * (uint32_t)cur_scale };
    if (g_vk_rp) {   /* the Vulkan 1.1 mode: a render pass with the same attachments and ops (vk_rp.c) */
        VkRenderPass rp = vk_rp_get(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, ca.loadOp, d ? depth_format : VK_FORMAT_UNDEFINED, has_stencil, da.loadOp, da.storeOp);
        vk_rp_begin(cb_draw, rp, c->im.view, d ? d->im.view : VK_NULL_HANDLE, size, NULL);
    } else {
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, size }, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = d ? &da : NULL, .pStencilAttachment = d && has_stencil ? &da : NULL };
        vkCmdBeginRendering(cb_draw, &ri);
    }
    g_vk_passes++;
    vk_mark(cb_draw, VKM_PASS, (uint32_t)g_vk_passes);
    if (g_vk_checkpoint) vk_diag_pass((uint32_t)g_vk_passes & 0xFFFFFFu, c->addr, c->w, c->h, c->fmt, d ? d->addr : 0, cur_scale);
    { extern void k_ev(int, uint32_t, uint32_t); k_ev(0x13, c->addr, c->w << 16 | c->h); }
    if (vtrace) fprintf(stderr, "vk: pass %08x %ux%u fmt%d depth %08x\n", c->addr, c->w, c->h, c->fmt, d ? d->addr : 0);
}

static void end_rendering(void) {
    if (g_vk_rp) vkCmdEndRenderPass(cb_draw); else vkCmdEndRendering(cb_draw);
    if (pass_q >= 0) vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sets[cur_set].qp, 3 + 2 * (uint32_t)pass_q);
    pass_q = -1;
}
/* whether any draw of the pass starting at recs[j] (color c, depth d: the draws of c from j on, until one with another
   depth) tests or writes depth or stencil */
static int run_uses_depth(const uint8_t *done, uint32_t j, const Surf *c, const Surf *d) {
    if (!d) return 0;
    for (uint32_t k = j; k < nrec; k++) {
        if (recs[k].c != c || done[k]) continue;
        if (recs[k].d != d) break;
        if (recs[k].dt | recs[k].dw | recs[k].ste) return 1;
    }
    return 0;
}
/* emit the open segment's draws grouped by color target (first-use order), one pass per (color, depth) run */
static void seal(void) {
    static uint8_t *done; static uint32_t cap_done;
    if (!nrec) return;
    if (cap_done < nrec) { cap_done = caprec; done = realloc(done, cap_done); }
    memset(done, 0, nrec);
    VkPipeline bound = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < nrec; i++) {
        if (done[i]) continue;
        Surf *c = recs[i].c, *d = NULL; int open = 0;
        for (uint32_t j = i; j < nrec; j++) {
            if (done[j] || recs[j].c != c) continue;
            if (!open || recs[j].d != d) {
                if (open) end_rendering();
                d = recs[j].d; begin_rendering(c, d, run_uses_depth(done, j, c, d)); open = 1; bound = VK_NULL_HANDLE;
            }
            replay(&recs[j], &bound); done[j] = 1;
        }
        if (open) end_rendering();
    }
    nrec = 0; seg++;
}

/* uploads recorded in cb_up must be visible to every later use */
static void end_uploads(void) {
    barrier_all(cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
}

/* Submit the draws recorded so far without waiting and go on recording the same batch in the next part's command
   buffers, so the GPU works while the CPU prepares the rest of the command list (a frame's list took ~12 ms of CPU
   and ~8 ms of GPU one after the other, more than a 60 Hz frame). Ring space is not reused within a batch, and the
   next part starts with a full barrier, so it runs after this one (uploads included). The batch's fence and
   write-backs stay at its end (pica_vk_flush). PWR_VK_KICK=<draws> per part (default 200, 0 = one part per batch).
   The part goes at a pass boundary: once `every` draws are recorded (kick_due), at the next point where the open
   segment is sealed anyway (a draw sampling a target drawn in it, two color targets sharing a depth buffer:
   kick_at_boundary, pica_vk_draw_); only after 4x `every` without one, where it is. Sealed in the middle of a target's
   draws, its pass ended there and the next part's draws began another: on a phone's tiled GPU the whole target (color
   and depth) stored and loaded once more (#37; 2 more passes a frame in gameplay, 13 for 11). Not where the draws move
   to another color target either: a segment interleaves the scene's two targets, each one pass when sealed. Azahar
   submits after a pass ends (vk_render_manager.cpp). */
static uint32_t kick_draws; static int kick_due;
static void kick_submit(void);
static void kick(void) {
    static int every = -1; if (every < 0) { const char *e = getenv("PWR_VK_KICK"); every = e ? atoi(e) : 200; }
    if (!every || !recording || ++kick_draws < (uint32_t)every || part + 1 >= MAX_PARTS) return;
    if (kick_draws < 4u * (uint32_t)every) { kick_due = 1; return; }
    kick_submit();
}
static void kick_at_boundary(void) { if (kick_due && recording && part + 1 < MAX_PARTS) kick_submit(); }
static void kick_submit(void) {
    kick_draws = 0; kick_due = 0;
    seal();
    end_uploads();
    vk_mark(cb_draw, VKM_BATCH_END, batch_no);
    vkEndCommandBuffer(cb_up); vkEndCommandBuffer(cb_draw);
    VkCommandBuffer cbs[2] = { cb_up, cb_draw };
    VkResult r = video_queue_submit(2, cbs, VK_NULL_HANDLE);
    if (r) fprintf(stderr, "pica_vk: submit failed (%d)\n", r);
    part++; cb_up = cb_part[part][0]; cb_draw = cb_part[part][1];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_up, 0); vkBeginCommandBuffer(cb_up, &bi);
    vkResetCommandBuffer(cb_draw, 0); vkBeginCommandBuffer(cb_draw, &bi);
    vk_mark(cb_up, VKM_UPLOAD, batch_no); vk_mark(cb_draw, VKM_BATCH, batch_no);
    barrier_all(cb_up, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    st_valid = 0;
}

static void pica_vk_flush_(void);
void pica_vk_flush(void) { GL_FWD_VOID(pica_gl_flush()); uint64_t t0 = prof_ns(); pica_vk_flush_(); g_prof_flush_ns += prof_ns() - t0; }
static void pica_vk_flush_(void) {
    if (!recording) return;
    kick_draws = 0; kick_due = 0;
    seal();
    barrier_all(cb_draw, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    int depth_wb = 0;
    for (int i = 0; i < nsurf; i++) depth_wb |= surfs[i].depth && surfs[i].read_back && !surfs[i].sub && surfs[i].dirty_batch == batch_no;
    if (depth_wb) barrier_all(cb_draw, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        s->dl_off = UINT64_MAX;
        if (s->dirty_batch != batch_no) continue;
        if (s->depth) {   /* depth (and stencil): from a 1x copy (nearest) when the format blits, else at the internal resolution */
            if (!s->read_back || s->sub) continue;
            VkImage from = s->im.img; uint32_t ds = (uint32_t)cur_scale;
            if (cur_scale > 1 && depth_blit) {
                if (!s->down.img && !img_create(&s->down, s->w, s->h, depth_format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ds_aspect))
                    to_general(cb_draw, s->down.img, ds_aspect);
                if (s->down.img) {
                    int S = cur_scale;
                    VkImageBlit b = { .srcSubresource = { ds_aspect, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)s->w * S, (int)s->h * S, 1 } },
                                      .dstSubresource = { ds_aspect, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)s->w, (int)s->h, 1 } } };
                    vkCmdBlitImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, s->down.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
                    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    from = s->down.img; ds = 1;
                }
            }
            VkDeviceSize W = (VkDeviceSize)s->w * ds, H = (VkDeviceSize)s->h * ds;
            s->dl_off = ring_alloc(&dlbuf, W * H * 5, 16); s->dl_len = W * H * 5;
            if (s->dl_off == UINT64_MAX) { fprintf(stderr, "pica_vk: download ring full, depth %08x not written back\n", s->addr); continue; }
            s->wb_scale = (int)ds;
            VkBufferImageCopy dc = { .bufferOffset = s->dl_off, .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)W, (uint32_t)H, 1 } };
            vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &dc);
            if (has_stencil) {
                VkBufferImageCopy sc = { .bufferOffset = s->dl_off + W * H * 4, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)W, (uint32_t)H, 1 } };
                vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &sc);
            }
            continue;
        }
        s->dl_off = ring_alloc(&dlbuf, (VkDeviceSize)s->w * s->h * 4, 16); s->dl_len = (VkDeviceSize)s->w * s->h * 4;
        if (s->dl_off == UINT64_MAX) { fprintf(stderr, "pica_vk: download ring full, target %08x not written back\n", s->addr); continue; }
        VkImage from = s->im.img;
        if (cur_scale > 1 && s->down.img) {   /* higher internal resolution: filter down to the guest size first */
            int S = cur_scale;
            VkImageBlit b = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)s->w * S, (int)s->h * S, 1 } },
                              .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int)s->w, (int)s->h, 1 } } };
            vkCmdBlitImage(cb_draw, s->im.img, VK_IMAGE_LAYOUT_GENERAL, s->down.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
            barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            from = s->down.img;
        }
        VkBufferImageCopy cp = { .bufferOffset = s->dl_off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { s->w, s->h, 1 } };
        vkCmdCopyImageToBuffer(cb_draw, from, VK_IMAGE_LAYOUT_GENERAL, dlbuf.buf, 1, &cp);
    }
    done_write(cb_draw, cur_set, batch_no);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    end_uploads();
    if (sets[cur_set].qp) vkCmdWriteTimestamp(cb_draw, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sets[cur_set].qp, 1);
    vk_mark(cb_draw, VKM_BATCH_END, batch_no);
    vkEndCommandBuffer(cb_up); vkEndCommandBuffer(cb_draw);
    VkCommandBuffer cbs[2] = { cb_up, cb_draw };
    g_vk_batches++;
    VkResult r = video_queue_submit(2, cbs, fence);
    if (r) fprintf(stderr, "pica_vk: submit failed (%d)\n", r);
    else sets[cur_set].in_flight = 1;
    recording = 0; list_no++;
    /* the downloads land in guest memory when something reads there (wb_complete), PWR_VK_SYNC=1: now, as before */
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (r || s->dl_off == UINT64_MAX) continue;
        s->wb_pending = 1; s->wb_set = cur_set; s->wb_ptr = dlbuf.ptr + s->dl_off;   /* an older pending download is out of date */
        s->wb_mem = dlbuf.mem; s->wb_off = s->dl_off; s->wb_len = s->dl_len; s->wb_map = dlbuf.size; s->wb_nc = dlbuf.noncoherent; s->wb_uc = dlbuf.uncached;
    }
    static int sync = -1; if (sync < 0) sync = getenv("PWR_VK_SYNC") != NULL;
    if (sync) for (int i = 0; i < nsurf; i++) wb_complete(&surfs[i]);
    {   /* a list that took 50 ms or more from its first draw to here: where the time went (at most 100 reports) */
        double end = now_ms(), total = end - bs.t0; static int nslow;
        if (total >= 50.0 && nslow++ < 100)
            fprintf(stderr, "pica_vk: slow list %.0f ms: new pipelines %u (%.0f ms), vertex shaders %u (%.0f ms), texture uploads %u (%.0f ms), target uploads %u (%.0f ms), "
                    "draws %llu, passes %llu\n", total, bs.pipes, bs.pipe_ms, bs.vss, bs.vs_ms, bs.texs, bs.tex_ms,
                    bs.surfs, bs.surf_ms, g_vk_draws - bs.draws0, g_vk_passes - bs.passes0);
    }
    set_next();
    cur_c = cur_d = NULL;
    if (atomic_load(&pcache_dirty) || atomic_load(&seed_dirty)) {   /* new pipelines: keep them for the next run, at most every 5 s */
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
        if (now - pcache_saved >= 5.0) {
            int seed = atomic_load(&seed_dirty) && preload_on && !getenv("PWR_NO_PRELOAD");
            if (saves_start(seed, 1)) { pcache_saved = now; atomic_store(&pcache_dirty, 0); if (seed) atomic_store(&seed_dirty, 0); }
        }
    }
}

/* internal resolution changed (between batches): drop every target; each is re-created at the new size and re-uploaded
   from guest memory on its next use (color targets are written back after every batch, depth/stencil start over) */
static void scanouts_drop(void);
static void rescale(void) {
    sets_idle();
    for (int i = 0; i < nsurf; i++) { img_retire(&surfs[i].im); if (surfs[i].down.img) img_retire(&surfs[i].down); }
    sets_idle();
    nsurf = 0; cur_c = cur_d = NULL;
    scanouts_drop();
    aliases_drop();
    cur_scale = q_res;
    /* the download rings for this resolution (dl_size): every set is idle and its write-backs have landed */
    const VkDeviceSize want = dl_size(cur_scale);
    for (int k = 0; k < 8; k++) sets[cur_set].rings[k] = *set_ring_ptr[k];   /* (the current set's rings, as set_next keeps them) */
    int remade = 0;
    for (int k = 0; k < NSETS; k++) {
        Ring *r = &sets[k].rings[5], n;
        if (r->size == want) continue;
        if (ring_init(&n, want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) { ring_free(&n); continue; }   /* (the old one stays) */
        ring_free(r); *r = n; remade++;
    }
    dlbuf = sets[cur_set].rings[5];
    fprintf(stderr, "pica_vk: 3D resolution %dx", cur_scale);
    if (remade) fprintf(stderr, " (download rings %u MB each%s)", (unsigned)(want >> 20), depth_blit ? "" : ": depth written back at the internal resolution");
    fprintf(stderr, "\n");
}

/* a save state was loaded: every render target and copy is made again from guest memory at its next use (textures are
   checked against guest memory anyway) */
void pica_vk_state_reset(void) {
    GL_FWD_VOID(pica_gl_state_reset());
    if (state != 1) return;
    sets_idle();   /* (gsp_quiesce wrote everything back before the state was saved; a loaded state's targets come from guest memory) */
    for (int i = 0; i < nsurf; i++) { surfs[i].wb_pending = 0; img_retire(&surfs[i].im); if (surfs[i].down.img) img_retire(&surfs[i].down); }
    sets_idle();
    nsurf = 0; cur_c = cur_d = NULL;
    scanouts_drop();
    aliases_drop();
    for (int i = 0; i < ntex; i++) texs[i].checked_list = 0;
    rt_mem_written_all();   /* every cached texture's bytes are checked again */
    list_no++;
}

/* ---------------- scan-out at the internal resolution ----------------
 * The game copies its display targets into the LCD framebuffers with DisplayTransfer (gsp.c). The transfer copies the
 * target's image into an image kept for that framebuffer address (at any internal resolution, 1x included: the CPU copy
 * would wait for the target's bytes), and video.c presents that image instead of the framebuffer bytes as long as no
 * other GX operation wrote the framebuffer since. The copy has its own small submission after the batch that drew the
 * target; video.c's submission comes later on the same queue. */
/* The bottom screen's pixels for Samus Returns' compositor (it classifies them every frame: video.c bot_px), read back from
   its scan-out copy at 1x without waiting: until 2026-11-02 the bottom screen's CPU copy in guest memory gave them, and it
   waited for the GPU to finish the bottom screen (up to 2.7 ms: a frame missed at 144 FPS) */
static Img rb_img; static Ring rb_buf[NSCAN_CB]; static uint32_t rb_addr[NSCAN_CB]; static int rb_pending[NSCAN_CB];
static uint8_t rb_last[2][240 * 320 * 4]; static uint32_t rb_last_addr[2]; static unsigned rb_last_seq[2], rb_seq;
static void rb_harvest(int sc) {   /* a slot's read-back finished (its fence signaled): kept by framebuffer address (two) */
    if (!rb_pending[sc]) return;
    rb_pending[sc] = 0;
    int k = rb_last_addr[0] == rb_addr[sc] ? 0 : rb_last_addr[1] == rb_addr[sc] ? 1 : rb_last_seq[0] <= rb_last_seq[1] ? 0 : 1;
    memcpy(rb_last[k], rb_buf[sc].ptr, sizeof rb_last[k]); rb_last_addr[k] = rb_addr[sc]; rb_last_seq[k] = ++rb_seq;
}
#define MAX_SCAN 8
static struct { uint32_t addr, end, w, h; int valid; Img im; } scans[MAX_SCAN];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static void scanouts_drop(void) {   /* rescale; video.c may have submitted a use of these after the queue went idle: wait again under the lock */
    pthread_mutex_lock(&scan_lock);
    video_queue_lock(); GX_WAIT("waiting for the GPU to go idle", vk_wait_queue(queue)); video_queue_unlock();
    for (int i = 0; i < MAX_SCAN; i++) { if (scans[i].im.img) { vkDestroyImageView(dev, scans[i].im.view, NULL); vkDestroyImage(dev, scans[i].im.img, NULL); vkFreeMemory(dev, scans[i].im.mem, NULL); } memset(&scans[i], 0, sizeof scans[i]); }
    pthread_mutex_unlock(&scan_lock);
}
void pica_vk_gx_reads(uint32_t start, uint32_t end) {   /* a GX operation reads guest bytes in [start, end) */
    GL_FWD_VOID(pica_gl_gx_reads(start, end));
    if (state != 1) return;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (!s->depth || s->read_back || start >= s->addr + surf_size(s) || s->addr >= end) continue;
        s->read_back = 1;
        if (vtrace) fprintf(stderr, "vk: depth %08x %ux%u is read by the game: written back from now on\n", s->addr, s->w, s->h);
    }
}
void pica_vk_scanout_invalidate(uint32_t start, uint32_t end) {   /* a GX operation wrote guest bytes in [start, end) */
    GL_FWD_VOID(pica_gl_scanout_invalidate(start, end));
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && start < scans[i].end && scans[i].addr < end) scans[i].valid = 0;
    pthread_mutex_unlock(&scan_lock);
}
int pica_vk_display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    GL_FWD(pica_gl_display_transfer(in, out, in_dim, out_dim, flags));
    msr_bottom_frame();   /* a frame was finished: the next bottom-screen draw starts one */
    bloom_out_note(out, flags);
    uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = out_dim & 0xffff, oh = out_dim >> 16;
    static const uint32_t obpp[8] = { 4, 3, 2, 2, 2, 4, 4, 4 };
    /* exactly the bytes written: the game's two framebuffers sit back to back, and a larger range (4 bytes per RGB8 pixel
       before) invalidated the one on screen, which then showed at guest resolution for a frame (a visible pop at 2x/3x) */
    pica_vk_scanout_invalidate(out, out + ow * oh * obpp[(flags >> 12) & 7]);
    if (state != 1) return 0;
    /* the per-frame scan-out copies only: tiled RGBA8 -> linear RGB8, no flip/scale (see gsp.c display_transfer), the whole
       target or its first oh memory lines (the bottom screen's: 320 of 400) */
    /* RGB8 (Samus Returns), or RGB565 for a whole target (Super Mario 3D Land's top screen: until 2026-12-05 it came
       from the CPU's copy at 1x at every internal resolution; its bottom screen, a part of its target, stays that) */
    const uint32_t ofmt = (flags >> 12) & 7;
    if (((flags >> 8) & 7) != 0 || (ofmt != 1 && !(ofmt == 2 && oh == ih)) || (flags & 0x0300000Bu) || iw != ow || !oh || oh > ih) return 0;
    /* the target drawn last at that address that holds those lines: Samus Returns draws its bottom screen as a 240x320
       target at the address of its 240x400 scene (already shown on the top screen) and copies the first 320 of 400 lines.
       Memory line y is image row h - 1 - y (fb_off): the lines are the image's last oh rows. Until 2026-11-02 the bottom
       screen came from guest memory at 1x: its HUD pieces (minimap, icons, counters) were blurry, texture packs too. */
    Surf *src = NULL;
    for (int i = 0; i < nsurf; i++) {
        Surf *c = &surfs[i];
        if (c->depth || c->addr != in || c->w != iw || c->fmt != 0 || !c->synced || c->h < oh || c->h > ih) continue;
        if (!src || c->use_seq > src->use_seq) src = c;
    }
    if (!src) return 0;
    if (recording) pica_vk_flush();   /* the copy's own submission comes after the target's draws */
    pthread_mutex_lock(&scan_lock);
    int k = -1;
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].addr == out && scans[i].w == ow && scans[i].h == oh) { k = i; break; }
    for (int i = 0; k < 0 && i < MAX_SCAN; i++) if (!scans[i].im.img) k = i;
    if (k < 0) { pthread_mutex_unlock(&scan_lock); return 0; }
    uint32_t W = ow * (uint32_t)cur_scale, H = oh * (uint32_t)cur_scale;
    if (!scans[k].im.img) {
        if (img_create(&scans[k].im, W, H, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))   /* (the bottom screen's read-back blits from it) */ { memset(&scans[k], 0, sizeof scans[k]); pthread_mutex_unlock(&scan_lock); return 0; }
        scans[k].addr = out; scans[k].w = ow; scans[k].h = oh; scans[k].end = out + ow * oh * obpp[ofmt];
    }
    int sc = scan_next; scan_next = (scan_next + 1) % NSCAN_CB;
    VkCommandBuffer cb_scan = cb_scans[sc]; VkFence scan_fence = scan_fences[sc];   /* (its last use: two frames ago) */
    if (scan_used[sc]) { GX_WAIT("waiting for the GPU to finish a screen read-back", gx_fence_wait(&scan_fence)); rb_harvest(sc); vkResetFences(dev, 1, &scan_fence); scan_used[sc] = 0; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(cb_scan, 0); vkBeginCommandBuffer(cb_scan, &bi);
    { static uint32_t scans; vk_mark(cb_scan, VKM_SCAN, ++scans); }
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,   /* fully overwritten */
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = scans[k].im.img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cb_scan, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);   /* after earlier reads of it (video.c) */
    VkImageCopy ic = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { 0, (int32_t)((src->h - oh) * (uint32_t)cur_scale), 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { W, H, 1 } };
    vkCmdCopyImage(cb_scan, src->im.img, VK_IMAGE_LAYOUT_GENERAL, scans[k].im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    rb_pending[sc] = 0;
    if (oh < ih && ow == 240 && oh == 320) {   /* the bottom screen: also filtered to 1x and read back (pica_vk_bottom_pixels) */
        int ok = rb_img.img != VK_NULL_HANDLE;
        if (!ok && !img_create(&rb_img, 240, 320, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            to_general(cb_scan, rb_img.img, VK_IMAGE_ASPECT_COLOR_BIT); ok = 1;
        }
        if (ok && !rb_buf[sc].buf && ring_init(&rb_buf[sc], 240 * 320 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) ok = 0;
        if (ok) {
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int)W, (int)H, 1 } },
                               .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { 240, 320, 1 } } };
            vkCmdBlitImage(cb_scan, scans[k].im.img, VK_IMAGE_LAYOUT_GENERAL, rb_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy cp = { .bufferOffset = 0, .bufferRowLength = 240, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 240, 320, 1 } };
            vkCmdCopyImageToBuffer(cb_scan, rb_img.img, VK_IMAGE_LAYOUT_GENERAL, rb_buf[sc].buf, 1, &cp);
            done_write(cb_scan, NSETS + sc, ++scan_done_seq);
            barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
            rb_pending[sc] = 1; rb_addr[sc] = out;
        }
    }
    barrier_all(cb_scan, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    vkEndCommandBuffer(cb_scan);
    VkResult r = video_queue_submit(1, &cb_scan, scan_fence);
    scan_used[sc] = r == VK_SUCCESS;
    if (r) rb_pending[sc] = 0;
    scans[k].valid = r == VK_SUCCESS;
    pthread_mutex_unlock(&scan_lock);
    return r == VK_SUCCESS;
}
/* video.c, between pica_vk_scan_lock(1) and (0) (held until its submission, so a rescale cannot free the image first):
   the image for an LCD framebuffer address, stored like the framebuffer (w = 240 lines, h = screen width), layout GENERAL */
void pica_vk_scan_lock(int on) { if (on) pthread_mutex_lock(&scan_lock); else pthread_mutex_unlock(&scan_lock); }
/* video.c (main thread): the bottom screen's pixels as decode_screen makes them from guest memory (320 x 240 RGBA, screen
   x across, y down), from the newest finished read-back of the framebuffer at addr, else of the other one (a frame older);
   0 when there is none (then guest memory has them: the CPU copy ran) */
int pica_vk_bottom_pixels(uint32_t addr, uint8_t *out) {
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < NSCAN_CB; i++) if (scan_used[i] && rb_pending[i] && done_reached(NSETS + i) && vkGetFenceStatus(dev, scan_fences[i]) == VK_SUCCESS) rb_harvest(i);
    int k = rb_last_addr[0] == addr && rb_last_seq[0] ? 0 : rb_last_addr[1] == addr && rb_last_seq[1] ? 1 : -1;
    if (k < 0) k = rb_last_seq[0] > rb_last_seq[1] ? 0 : rb_last_seq[1] ? 1 : -1;
    if (k >= 0 && rb_last_seq[k]) {
        const uint8_t *b = rb_last[k];   /* image row r = memory line 319 - r, column c = pixel c: screen (x, y) = (row 319 - x, column 239 - y) */
        for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
            const uint8_t *p = b + ((size_t)(319 - x) * 240 + (size_t)(239 - y)) * 4; uint8_t *d = out + ((size_t)y * 320 + (size_t)x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    pthread_mutex_unlock(&scan_lock);
    return k >= 0;
}
int pica_vk_scanout(uint32_t addr, VkImageView *view, uint32_t *w, uint32_t *h) {
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && scans[i].addr == addr) { *view = scans[i].im.view; *w = scans[i].w * (uint32_t)cur_scale; *h = scans[i].h * (uint32_t)cur_scale; return 1; }
    return 0;
}

/* guest bytes -> image when they changed since this target was last seen, or a pending MemoryFill clear (in cb_up) */
static void surf_sync(Surf *t) {
    if (t->checked_list == list_no) return;   /* guest bytes only change between command lists (or by our own write-back) */
    t->checked_list = list_no;
    wb_complete_range(t->addr, t->addr + surf_size(t), t);   /* another target's (same bytes, another size) still on its way */
    if (t->fill_lazy && (hash_check() || rt_mem_written_since(t->addr, t->addr + surf_size(t), t->hgen))) surf_fill_hash(t);
    if (!t->synced || bytes_changed(t->addr, surf_size(t), &t->hash, &t->hgen, "target")) { surf_upload(t); t->pending_clear = 0; }
    if (t->pending_clear) {
        t->pending_clear = 0;
        if (t->depth) {
            VkClearDepthStencilValue dv; memcpy(&dv.depth, t->clear_px, 4); dv.stencil = t->clear_st;
            VkImageSubresourceRange rg = { ds_aspect, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(cb_up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &rg);
        } else {
            VkClearColorValue cv = { .float32 = { t->clear_px[0] / 255.f, t->clear_px[1] / 255.f, t->clear_px[2] / 255.f, t->clear_px[3] / 255.f } };
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cb_up, t->im.img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        }
    }
}

/* A depth buffer that lies inside a larger depth target: the game measures how much of the sun is visible by pointing an
   8x8 depth buffer at the sun's tile of the scene's depth buffer and drawing a quad with a depth test. Depth targets are
   never written back to guest memory, so the window's pixels are copied from the larger target's image (the most recently
   bound one containing it), after the draws recorded so far. Returns the window surface, or NULL when there is no such
   target or the window is not made of whole tiles. Depth written through the window is not copied back. */
static uint32_t use_seq;
static Surf *depth_window(uint32_t daddr, uint32_t w, uint32_t h, int dfmt) {
    static const uint32_t db[4] = { 2, 3, 3, 4 };
    uint32_t bpp = db[dfmt & 3], tile = 64 * bpp, size = w * h * bpp;
    if ((w & 7) || (h & 7)) return NULL;
    Surf *P = NULL, *W = NULL;
    for (int pass = 0; pass < 2; pass++) {
        P = NULL;
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i];
            if (!s->depth || s->sub || s->fmt != dfmt || (s->w <= w && s->h <= h) || daddr <= s->addr || daddr + size > s->addr + surf_size(s)) continue;
            if ((daddr - s->addr) % tile || (s->w & 7)) continue;
            if (!P || s->use_seq > P->use_seq) P = s;
        }
        if (!P || W) break;
        /* one window surface per size, moved to each new address (the sun's tile changes as it moves); creating it can
           evict a surface, so P is looked up again */
        for (int i = 0; i < nsurf && !W; i++) if (surfs[i].sub && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == dfmt) W = &surfs[i];
        if (W) break;
        W = surf_get(daddr, w, h, dfmt, 1); if (!W) return NULL;
        W->sub = 1;
    }
    if (!P) return NULL;
    W->addr = daddr; W->checked_list = list_no; W->synced = 1; W->pending_clear = 0;
    surf_sync(P);   /* P's own pending clear or guest upload goes first (cb_up) */
    seal();         /* the draws recorded so far (P's included) reach cb_draw before the copy */
    barrier_all(cb_draw, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy rg[64]; uint32_t n = 0, S = (uint32_t)cur_scale, tw = w / 8, ptw = P->w / 8, t0 = (daddr - P->addr) / tile;
    for (uint32_t k = 0; k < h / 8; k++) for (uint32_t j = 0; j < tw;) {   /* tile row k of the window, split where it wraps in P */
        uint32_t T = t0 + k * tw + j, col = T % ptw, row = T / ptw, run = tw - j < ptw - col ? tw - j : ptw - col;
        if (n == 64) break;
        rg[n++] = (VkImageCopy){ .srcSubresource = { ds_aspect, 0, 0, 1 }, .srcOffset = { (int)(col * 8 * S), (int)((P->h - 8 * (row + 1)) * S), 0 },
                                 .dstSubresource = { ds_aspect, 0, 0, 1 }, .dstOffset = { (int)(j * 8 * S), (int)((h - 8 * (k + 1)) * S), 0 },
                                 .extent = { run * 8 * S, 8 * S, 1 } };
        j += run;
    }
    vkCmdCopyImage(cb_draw, P->im.img, VK_IMAGE_LAYOUT_GENERAL, W->im.img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    barrier_all(cb_draw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return W;
}

/* make (color, depth) from the framebuffer registers the active pass; 0 on success */
static int ensure_pass(void) {
    uint32_t w = R(0x11E) & 0x7ff, h = ((R(0x11E) >> 12) & 0x3ff) + 1;
    uint32_t caddr = pa_to_va((R(0x11D) & 0x0fffffff) << 3), daddr = pa_to_va((R(0x11C) & 0x0fffffff) << 3);
    int cfmt = (int)((R(0x117) >> 16) & 7), dfmt = (int)(R(0x116) & 3);
    if (cfmt > 4) cfmt = 0;
    if (!caddr || !w || !h) return -1;
    if (recording && cur_c && cur_c->addr == caddr && cur_c->w == w && cur_c->h == h && cur_c->fmt == cfmt &&
        ((!daddr && !cur_d) || (cur_d && cur_d->addr == daddr && cur_d->fmt == dfmt))) return 0;
    if (!recording && q_res != cur_scale) rescale();
    begin_batch();
    cur_c = surf_get(caddr, w, h, cfmt, 0);
    static int nowin = -1; if (nowin < 0) nowin = getenv("PWR_VK_NO_DEPTH_WINDOW") != NULL;   /* A/B: depth windows read guest memory */
    cur_d = !daddr ? NULL : (!nowin ? depth_window(daddr, w, h, dfmt) : NULL);
    if (daddr && !cur_d) cur_d = surf_get(daddr, w, h, dfmt, 1);
    if (!cur_c || (daddr && !cur_d)) { cur_c = cur_d = NULL; return -1; }
    cur_c->last_batch = batch_no; cur_c->use_seq = ++use_seq;
    if (cur_d) { cur_d->last_batch = batch_no; cur_d->use_seq = ++use_seq; }
    surf_sync(cur_c);
    if (cur_d) surf_sync(cur_d);
    return 0;
}

/* ---------------- draws ---------------- */
#define UBO_SIZE 2304   /* 104 + 25 vec4, rounded up to the 256-byte offset alignment */

/* The player's Bloom setting (msr_bloom, 1 = as the game draws it). Samus Returns draws its glow as a full-screen pass
   that samples the scene's copy and the blurred, downscaled one (a scaled DisplayTransfer's output, 32x64) and adds
   them in its combiner: one stage takes the blurred texture times a constant (the area's glow tint, often 2x), a later
   one adds it to the scene. That constant, in this draw's copy of the registers (fsu: registers 0x040 on), is scaled. */
static void bloom_scale(uint8_t *fsu) {
    float k = msr_bloom();
    if (k >= .999f || !nbloom_out) return;
    if (k < 0) k = 0;
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 }, addrr[3] = { 0x085, 0x095, 0x09D };
    uint32_t te = R(0x080);
    for (int u = 0; u < 3; u++) {
        if (!((te >> u) & 1)) continue;
        uint32_t a = pa_to_va(R(addrr[u]) << 3); int blurred = 0;
        for (int i = 0; i < nbloom_out; i++) blurred |= bloom_out[i] == a;
        if (!blurred) continue;
        for (int st = 0; st < 5; st++) {
            uint32_t src = R(tb[st]), s0 = src & 15, s1 = src >> 4 & 15, cmb = R(tb[st] + 2) & 15, next = R(tb[st + 1] + 2) & 15;
            /* texture u modulated by the constant, then added (add, multiply-add, add-multiply) */
            if (cmb != 1 || !((s0 == 3u + (uint32_t)u && s1 == 0xe) || (s0 == 0xe && s1 == 3u + (uint32_t)u)) || (next != 2 && next != 8 && next != 9)) continue;
            uint8_t *c = fsu + (size_t)(tb[st] + 3 - 0x040) * 4;   /* the stage's constant color: R, G, B, A bytes */
            for (int ch = 0; ch < 3; ch++) c[ch] = (uint8_t)((float)c[ch] * k + .5f);
            static int told; if (!told) { told = 1; fprintf(stderr, "pica_vk: bloom at %d%% (glow pass: texture %08x, combiner stage %d)\n", (int)(k * 100.f + .5f), a, st); }
        }
    }
}

#define VS_UBO_SIZE 2048   /* 96 + 5 + 12 + 12 + 1 vec4, rounded up to 256 */
/* the depth, stencil and culling state of the draw about to be made (its targets bound: ensure_pass) */
static void draw_ds(DsState *s) {
    uint32_t om = R(0x107); int depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3));
    memset(s, 0, sizeof *s);
    /* pica_sw.c: cull mode 1 drops triangles with positive window-space area, 2 negative ones; Vulkan calls a
       negative area (in its sign convention) front-facing for COUNTER_CLOCKWISE. Checked on the Mii heads (cull
       mode 1): the other way round drops the face and keeps the inside of the hair */
    int cm = (int)(R(0x040) & 3);
    s->cull = cm == 1 ? VK_CULL_MODE_BACK_BIT : cm == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    { static int nocull = -1; if (nocull < 0) nocull = getenv("PWR_VK_NOCULL") != NULL; if (nocull) s->cull = VK_CULL_MODE_NONE; }
    static const VkCompareOp cmp[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
                                        VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL };
    /* PICA writes depth with the test disabled (the game's depth-clearing quads rely on it); Vulkan writes depth only
       while the test is enabled, so a disabled test becomes ALWAYS */
    s->dt = (uint8_t)(depth_on && (om & 1)); s->dw = (uint8_t)(depth_on && ((om >> 12) & 1)); s->dop = cmp[om >> 4 & 7];
    if (s->dw && !s->dt) { s->dt = 1; s->dop = VK_COMPARE_OP_ALWAYS; }
    /* stencil (0x105 test, 0x106 ops; same numbering as Vulkan) only with a D24S8 buffer; writes need 0x115 */
    uint32_t sf = R(0x105), so = R(0x106);
    s->ste = (uint8_t)(has_stencil && depth_on && (sf & 1) && cur_d->fmt == 3);
    s->sfn = cmp[sf >> 4 & 7]; s->sref = (uint8_t)(sf >> 16); s->scmask = (uint8_t)(sf >> 24); s->swmask = (R(0x115) & 3) ? (uint8_t)(sf >> 8) : 0;
    s->sop[0] = (VkStencilOp)(so & 7); s->sop[1] = (VkStencilOp)(so >> 4 & 7); s->sop[2] = (VkStencilOp)(so >> 8 & 7);
}
static void draw_pkey(PKey *k, VkShaderModule vsm, int gpu) {
    /* the pipeline key of the draw about to be made (its targets bound: ensure_pass) */
    uint32_t om = R(0x107), bl = R(0x101);
    int color_on = (R(0x113) & 15) != 0, depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3));
    memset(k, 0, sizeof *k);
    k->vs = (uint64_t)(uintptr_t)vsm; k->blend = (R(0x100) >> 8) & 1 ? bl : 0; k->blend_on = (uint8_t)((R(0x100) >> 8) & 1);
    k->cmask = (uint8_t)(color_on ? pica_logic_cmask((om >> 8) & 15, NULL) : 0); k->has_depth = (uint8_t)(cur_d != NULL); k->gpu_vs = (uint8_t)gpu;
    /* the game's usual depth mapping (Z-buffer, scale -1, offset 0) is exactly the rasterizer's depth: no gl_FragDepth write */
    k->nd = (uint8_t)((R(0x06D) & 1) && (R(0x04D) & 0xffffff) == 0xBF0000 && (R(0x04E) & 0x7fffff) == 0);
    if (vk_dbg == DBG_NOFRAGDEPTH) k->nd = 1;
    static int nospec = -1; if (nospec < 0) nospec = getenv("PWR_VK_NOSPEC") != NULL;   /* A/B: one generic fragment shader */
    if (!nospec) {
        static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 };
        k->sc[0] = 1;
        for (int i = 0; i < 6; i++) { k->sc[1 + i] = R(tb[i]) & 0x0FFF0FFF; k->sc[7 + i] = R(tb[i] + 1) & 0x777FFF; k->sc[13 + i] = R(tb[i] + 2) & 0x000F000F; k->sc[19 + i] = R(tb[i] + 4) & 0x00030003; }
        k->sc[25] = R(0x0E0) & 0x1FF07; k->sc[26] = R(0x104) & 0x71;   /* alpha test enable + function: the animated reference stays a uniform */ k->sc[27] = pica_sc_texen();
        k->sc[28] = (R(0x08F) & 1) && !(R(0x1C6) & 1); k->sc[29] = R(0x06D) & 1;
        if (k->sc[28] && light_spec) pica_sc_light(&k->sc[30]);   /* the material's lighting setup (#37) */
        else if (k->sc[28]) k->sc[32] = 0x80000000u;               /* ...or the registers' (pica.frag L_SPEC) */
        if (vk_dbg == DBG_NOLIGHT) { k->sc[28] = 0; memset(&k->sc[30], 0, 8 * sizeof k->sc[0]); }
        if (vk_dbg == DBG_NOTEX) k->sc[27] = 0;
    }
    if (static_ds) { DsState s; draw_ds(&s); k->ds = ds_pack(&s); }   /* static_ds: in the pipeline */
}
/* the pipeline for k (or its generic one) can be used now; queued for the worker if new */
static int pipe_usable(const PKey *k) {
    Pipe *e = pipe_get(k, 0, 0);
    if (e && atomic_load_explicit(&e->ready, memory_order_acquire)) return 1;
    if (k->sc[0] == 0) return 0;
    PKey g = *k; memset(g.sc, 0, sizeof g.sc);
    Pipe *f = pipe_get(&g, 0, 1);
    return f && atomic_load_explicit(&f->ready, memory_order_acquire);
}
/* no_interp: this draw can have its vertices shaded on the GPU now (its translated shader and a pipeline for it are
   ready; both go on being built in the background), else pica_sw.c shades them on the CPU */
int pica_vk_vs_ready(void) {
    GL_FWD(1);
    if (!no_interp) return 1;
    if (ensure_pass()) return 1;   /* (no target: the draw goes nowhere either way) */
    VkShaderModule g = pica_vsgen_module(dev);
    if (!g) return 0;
    static int sync_pipes = -1; if (sync_pipes < 0) sync_pipes = getenv("PWR_VK_SYNC_PIPES") != NULL;
    PKey t; draw_pkey(&t, g, 1);
    return sync_pipes || pipe_usable(&t);
}
static void pica_vk_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo);
void pica_vk_draw(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo) {
    GL_FWD_VOID(pica_gl_draw(vcache, vlist_index, vlist_slot, nvlist, slots, n, topo));
    uint64_t t0 = prof_ns(); pica_vk_draw_(vcache, vlist_index, vlist_slot, nvlist, slots, n, topo); g_prof_draw_ns += prof_ns() - t0;
}
static void pica_vk_draw_(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                  const uint32_t *slots, uint32_t n, int topo) {
    /* Samus Returns' single screen (msr/compositor.cpp, as the emulator-based build's vk_rasterizer.cpp): the title
       menus' backdrop quads on the bottom screen are left out, and the top screen's world draws (its 240x400
       viewport, depth-tested, not shadows) are squeezed to 16:9 and zoomed in clip space (x runs down the screen) */
    float msx = 1, msy = 1;
    if (msr_single()) {
        uint32_t fw = R(0x11E) & 0x7ff, fh = ((R(0x11E) >> 12) & 0x3ff) + 1;
        if (fw == 240 && fh == 320) {
            uint32_t dim = R(0x082);
            int quad = n == 6 && (R(0x080) & 1) && (dim >> 16 & 0x7ff) == 1024 && (dim & 0x7ff) == 512 && (R(0x08E) & 15) == 7;
            if (msr_skip_bottom_draw(quad)) return;
        } else msr_bottom_frame();
        if (f24(R(0x041)) == 120.f && f24(R(0x043)) == 200.f) {   /* the top screen's viewport */
            /* World draws (depth-tested, not the shadow mode): the widescreen squeeze and the zoom, times the gain the game's
               field of view was widened by for them (msr/camera_fov.cpp: the same picture, and the game culls for the
               zoomed view); those of a camera whose field of view was not widened (the elevator's ride), the squeeze
               alone, as the game frames them. Shadow-mode draws made with the camera's projection: the gain alone (as
               before: not zoomed).
               Draws without depth test (the sky, the post-processing's screen quads) stay as they are: the game sizes them
               for its field of view, wider or not. */
            static float world_px;   /* the camera's projection (x scale) in the last world draw */
            const V4 c3 = pica_vs_cf[3];
            const int camera = c3.x == 0.f && c3.y == 0.f && c3.z == -1.f && c3.w == 0.f, depth = R(0x107) & 1, shadow = (R(0x100) & 3) == 3;
            const float px = -pica_vs_cf[1].x;
            if (depth && !shadow) {
                const float g = camera ? msr_fov_gain(px) : 1.f;
                if (g > 0.f) { msr_world_scale(&msx, &msy); msx *= g; msy *= g; }
                else msr_ui_scale(&msx, &msy);   /* a camera the hooks did not widen (the elevator's ride): as the game frames it */
                if (camera) world_px = px;
            } else if (depth && camera && world_px > 0.f && fabsf(px - world_px) < 1e-3f * world_px) {
                const float g = msr_fov_gain(px);
                msx = msy = g > 0.f ? g : 1.f;
            } else if (!depth && vcache && pica_top_ui()) {
                pica_top_ui_scale(vcache, vlist_slot, nvlist, &msx, &msy);   /* the game's interface (pica_sw.c) */
            }
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (ensure_pass()) return;
        /* indices: lists, strips (alternate winding like pica_sw.c) and fans -> triangle list over the distinct vertices */
        static uint32_t remap[65536], tri_idx[3 * 65536];
        uint32_t nidx = 0;
        #define PUT(a, b, c) (tri_idx[nidx++] = (a), tri_idx[nidx++] = (b), tri_idx[nidx++] = (c))
        if (topo == 1) { for (uint32_t i = 2; i < n; i++) { if (i & 1) PUT(i - 1, i - 2, i); else PUT(i - 2, i - 1, i); } }
        else if (topo == 2) { for (uint32_t i = 2; i < n; i++) PUT(0, i - 1, i); }
        else { for (uint32_t i = 0; i + 2 < n; i += 3) PUT(i, i + 1, i + 2); }
        #undef PUT
        if (!nidx) return;
        for (uint32_t i = 0; i < nvlist; i++) remap[vlist_slot[i]] = i;
        int full = 0, gpu = vcache == NULL;
        uint32_t nattr = (uint32_t)pica_num_attrs();
        VkDeviceSize voff = 0, aoff = 0, vsoff = 0;
        /* uniforms are built in host memory first; a draw whose uniforms equal the previous draw's in this batch reuses
           its copy (most consecutive draws only change vertex data or textures) */
        static uint8_t vsu[VS_UBO_SIZE], fsu[UBO_SIZE], last_vsu[VS_UBO_SIZE], last_fsu[UBO_SIZE];
        static VkDeviceSize last_vsoff, last_uoff; static uint32_t last_ubatch;
        VkShaderModule vsm = vs_mod;
        if (gpu) {   /* the translated shader once it and its pipeline are ready (both are built in the background), the
                        interpreter until then: a new effect never waits for its shaders */
            double t0 = now_ms(); VkShaderModule g = pica_vsgen_module(dev); double dt = now_ms() - t0;
            if (dt > 0.5) { bs.vs_ms += dt; bs.vss++; }
            static int sync_pipes = -1; if (sync_pipes < 0) sync_pipes = getenv("PWR_VK_SYNC_PIPES") != NULL;
            vsm = vsi_mod;
            if (g) { PKey t; draw_pkey(&t, g, 1); if (sync_pipes || pipe_usable(&t)) vsm = g; }
        }
        /* Attributes for the GPU vertex shader. Translated shaders read the game's vertex bytes themselves (fetch() in
           pica_vsgen.c): each loader's used range of vertices is copied as is, about 5x less work than converting every
           vertex to vec4 on the CPU. The CPU conversion stays for immediate mode, the interpreter shader, unaligned data
           and sparse index ranges; its vec4 layout is described to fetch() the same way (f32 x4, stride nattr * 16). */
        uint32_t *fa = (uint32_t *)(vsu + 101 * 16); float *fdef = (float *)(vsu + 113 * 16);
        struct { uint32_t src, len, roff, used; } ld[12];
        int raw = 0; uint32_t imin = 0; VkDeviceSize asize = (VkDeviceSize)nvlist * nattr * 16;
        static int noraw = -1; if (noraw < 0) noraw = getenv("PWR_VK_CPU_FETCH") != NULL;   /* A/B switch */
        if (gpu && vsm != vsi_mod && !noraw) {
            FetchOp op[48]; V4 def[16];
            int nop = pica_fetch_ops(op, def), ok = nop >= 0 && nattr <= 12;
            uint32_t seen = 0, imax = 0; imin = UINT32_MAX;
            for (uint32_t i = 0; ok && i < nvlist; i++) { if (vlist_index[i] < imin) imin = vlist_index[i]; if (vlist_index[i] > imax) imax = vlist_index[i]; }
            if (ok && nvlist && imax - imin + 1 > 4 * nvlist + 64) ok = 0;   /* sparse: most of the range unused */
            memset(ld, 0, sizeof ld);
            for (int o = 0; ok && o < nop; o++) {
                uint32_t sz = op[o].type < 2 ? 1 : op[o].type == 2 ? 2 : 4, al = sz == 4 ? 3 : sz == 2 ? 1 : 0;
                if ((seen >> op[o].dst & 1) || (op[o].addr & al) || (op[o].stride & al)) { ok = 0; break; }
                seen |= 1u << op[o].dst;
                uint32_t lo = op[o].addr + imin * op[o].stride, hi = op[o].addr + imax * op[o].stride + op[o].n * sz;
                if (!ld[op[o].loader].used) { ld[op[o].loader].used = 1; ld[op[o].loader].src = lo; ld[op[o].loader].len = hi; }
                else { if (lo < ld[op[o].loader].src) ld[op[o].loader].src = lo; if (hi > ld[op[o].loader].len) ld[op[o].loader].len = hi; }
            }
            if (ok) {
                asize = 0;
                for (int l = 0; l < 12; l++) if (ld[l].used) {
                    ld[l].src &= ~3u; ld[l].len = (ld[l].len - ld[l].src + 3) & ~3u;   /* len: from src (word aligned) to the end */
                    ld[l].roff = (uint32_t)asize; asize += ld[l].len;
                }
                for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = fa[4 * a + 1] = fa[4 * a + 2] = fa[4 * a + 3] = 0; memcpy(fdef + 4 * a, a < nattr ? &def[a] : &(V4){ 0, 0, 0, 1 }, 16); }
                for (int o = 0; o < nop; o++) {
                    uint32_t *f = fa + 4 * op[o].dst;
                    f[0] = ld[op[o].loader].roff + (op[o].addr + imin * op[o].stride - ld[op[o].loader].src);
                    f[1] = op[o].stride; f[2] = op[o].type | (uint32_t)op[o].n << 4 | 0x100u;
                }
                raw = 1;
            }
        }
        if (gpu && !raw) {
            for (uint32_t a = 0; a < 12; a++) { fa[4 * a] = a * 16; fa[4 * a + 1] = nattr * 16; fa[4 * a + 2] = 3 | 4 << 4 | 0x100u; fa[4 * a + 3] = 0; memset(fdef + 4 * a, 0, 16); }
            asize = (VkDeviceSize)nvlist * nattr * 16;
        }
        if (gpu) {
            memcpy(vsu, pica_vs_cf, 96 * 16);
            uint32_t *w = (uint32_t *)(vsu + 96 * 16);
            w[0] = R(0x2B0); w[1] = R(0x2BA) & 0xffff; w[2] = R(0x2BD); w[3] = R(0x04F);
            w[4] = R(0x2B1); w[5] = R(0x2B2); w[6] = R(0x2B3); w[7] = R(0x2B4);
            w[8] = R(0x2BB); w[9] = R(0x2BC); w[10] = nattr; w[11] = 0;
            for (int i = 0; i < 7; i++) w[12 + i] = R(0x050 + i);
            w[19] = 0;
            float *xf = (float *)(vsu + 125 * 16); xf[0] = msx; xf[1] = msy; xf[2] = xf[3] = 0;   /* clip-space scale (above) */
        }
        {   /* per-draw uniforms: raw registers 0x040-0x1DF + decoded light parameters */
            memcpy(fsu, &pica_regs[0x040], 104 * 16);
            float *lf = (float *)(fsu + 104 * 16);
            for (int l = 0; l < 8; l++) {
                int b = 0x140 + 0x10 * l;
                lf[4 * l + 0] = pica_f16(R(b + 4)); lf[4 * l + 1] = pica_f16(R(b + 4) >> 16); lf[4 * l + 2] = pica_f16(R(b + 5)); lf[4 * l + 3] = 0;
                int sx = (int)(R(b + 6) & 0x1fff), sy = (int)((R(b + 6) >> 16) & 0x1fff), sz = (int)(R(b + 7) & 0x1fff);
                if (sx & 0x1000) sx -= 0x2000; if (sy & 0x1000) sy -= 0x2000; if (sz & 0x1000) sz -= 0x2000;
                lf[32 + 4 * l + 0] = (float)sx / 2047.f; lf[32 + 4 * l + 1] = (float)sy / 2047.f; lf[32 + 4 * l + 2] = (float)sz / 2047.f; lf[32 + 4 * l + 3] = 0;
                lf[64 + 4 * l + 0] = pica_f20(R(b + 0xA)); lf[64 + 4 * l + 1] = pica_f20(R(b + 0xB)); lf[64 + 4 * l + 2] = lf[64 + 4 * l + 3] = 0;
            }
            lf[96] = f24(R(0x04D)); lf[97] = f24(R(0x04E)); lf[98] = lf[99] = 0;
        }
        bloom_scale(fsu);
        int same_batch = recording && last_ubatch == batch_no;
        int vs_new = gpu && !(same_batch && last_vsoff != UINT64_MAX && !memcmp(vsu, last_vsu, sizeof vsu));
        int fs_new = !(same_batch && last_uoff != UINT64_MAX && !memcmp(fsu, last_fsu, sizeof fsu));
        if (gpu) { aoff = ring_alloc(&abuf, asize ? asize : 16, 256); vsoff = vs_new ? ring_alloc(&ubuf, VS_UBO_SIZE, 256) : last_vsoff; if (aoff == UINT64_MAX || vsoff == UINT64_MAX) full = 1; }
        else { voff = ring_alloc(&vbuf, (VkDeviceSize)nvlist * sizeof(Vtx), 16); if (voff == UINT64_MAX) full = 1; }
        VkDeviceSize ioff = ring_alloc(&ibuf, (VkDeviceSize)nidx * 4, 4);
        VkDeviceSize uoff = fs_new ? ring_alloc(&ubuf, UBO_SIZE, 256) : last_uoff;
        if (ioff == UINT64_MAX || uoff == UINT64_MAX) full = 1;
        VkDescriptorImageInfo ii[3];
        uint32_t tex_en = R(0x080);
        for (int u = 0; u < 3 && !full; u++) {
            VkImageView v = (tex_en >> u) & 1 ? tex_get(u, &full) : white.view;
            ii[u] = (VkDescriptorImageInfo){ sampler_for(u), v ? v : white.view, VK_IMAGE_LAYOUT_GENERAL };
        }
        if (!full && lut_uploaded_version != light_lut_version) {
            VkDeviceSize lo = ring_alloc(&lbuf, sizeof light_lut + sizeof fog_lut, 256);
            if (lo == UINT64_MAX) full = 1;
            else { memcpy(lbuf.ptr + lo, light_lut, sizeof light_lut); memcpy(lbuf.ptr + lo + sizeof light_lut, fog_lut, sizeof fog_lut);   /* shader: lut[6144 + i] */
                   lut_off = lo; lut_uploaded_version = light_lut_version; }
        }
        if (!full && gpu && prog_uploaded_version != pica_vs_version) {
            VkDeviceSize po = ring_alloc(&pbuf, sizeof pica_vs_prog, 256);
            if (po == UINT64_MAX) full = 1;
            else { memcpy(pbuf.ptr + po, pica_vs_prog, sizeof pica_vs_prog); prog_off = po; prog_uploaded_version = pica_vs_version; }
        }
        if (full) {
            if (attempt) { fprintf(stderr, "pica_vk: draw does not fit an empty batch, dropped\n"); return; }
            pica_vk_flush(); last_ubatch = 0; continue;
        }
        /* vertices (CPU-shaded) or attributes + vertex shader state (GPU), and indices */
        if (gpu) {
            if (raw) { for (int l = 0; l < 12; l++) if (ld[l].used) memcpy(abuf.ptr + aoff + ld[l].roff, g_mem + ld[l].src, ld[l].len); }
            else {   /* built in cached memory, then one copy into the (write-combined) ring */
                static V4 *stage; static size_t cap_stage;
                if (cap_stage < (size_t)nvlist * nattr) { cap_stage = (size_t)nvlist * nattr; stage = realloc(stage, cap_stage * sizeof(V4)); }
                pica_fetch_attrs_n(vlist_index, nvlist, stage);
                memcpy(abuf.ptr + aoff, stage, (size_t)nvlist * nattr * sizeof(V4));
            }
            if (vs_new) { memcpy(ubuf.ptr + vsoff, vsu, sizeof vsu); memcpy(last_vsu, vsu, sizeof vsu); last_vsoff = vsoff; }
        } else {
            Vtx *vd = (Vtx *)(vbuf.ptr + voff);
            for (uint32_t i = 0; i < nvlist; i++) vd[i] = vcache[vlist_slot[i]];
            if (msx != 1 || msy != 1) for (uint32_t i = 0; i < nvlist; i++) { vd[i].pos.x *= msx; vd[i].pos.y *= msy; }
        }
        uint32_t *id = (uint32_t *)(ibuf.ptr + ioff);
        if (raw) for (uint32_t i = 0; i < nidx; i++) id[i] = vlist_index[remap[slots[tri_idx[i]]]] - imin;   /* raw: the vertex's own index */
        else for (uint32_t i = 0; i < nidx; i++) id[i] = remap[slots[tri_idx[i]]];
        if (fs_new) { memcpy(ubuf.ptr + uoff, fsu, sizeof fsu); memcpy(last_fsu, fsu, sizeof fsu); last_uoff = uoff; }
        last_ubatch = batch_no;

        PKey k; draw_pkey(&k, vsm, gpu);
        /* skippable only for screen-sized targets (eyes, screens) and ones drawn in each of the last 8 frames */
        extern unsigned g_gsp_top_swaps; uint32_t fr = g_gsp_top_swaps;
        if (fr != cur_c->frame_last) { cur_c->frames = fr == cur_c->frame_last + 1 ? cur_c->frames + 1 : 1; cur_c->frame_last = fr; }
        VkPipeline p = pipeline_for(k, cur_c->frames < 8 && cur_c->w * cur_c->h < 240 * 320);
        if (!p) return;
        if (seal_before_draw) { seal(); seal_before_draw = 0; kick_at_boundary(); }
        if (cur_d) {   /* two color targets sharing a depth buffer in one segment: keep their interleaving */
            if (cur_d->seg_id == seg && cur_d->seg_color != cur_c) { seal(); kick_at_boundary(); }
            cur_d->seg_id = seg; cur_d->seg_color = cur_c;
        }
        if (nrec == caprec) { caprec = caprec ? caprec * 2 : 4096; recs = realloc(recs, (size_t)caprec * sizeof *recs); }
        DrawRec *rc = &recs[nrec++];
        rc->c = cur_c; rc->d = cur_d; rc->p = p; rc->gpu = (uint8_t)gpu; rc->voff = voff; rc->ioff = ioff; rc->nidx = nidx;
        float vw = f24(R(0x041)), vh = f24(R(0x043));
        int vx = (int)(R(0x068) & 0x3ff), vy = (int)(R(0x068) >> 16 & 0x3ff);
        if (vx & 0x200) vx -= 0x400; if (vy & 0x200) vy -= 0x400;
        float S = (float)cur_scale;
        rc->vp = (VkViewport){ (float)vx * S, (float)vy * S, 2 * vw * S, 2 * vh * S, 0, 1 };
        rc->sc = (VkRect2D){ { 0, 0 }, { cur_c->w * (uint32_t)cur_scale, cur_c->h * (uint32_t)cur_scale } };
        if (R(0x065) & 3) {
            int ax = (int)(R(0x066) & 0x3ff), ay = (int)(R(0x066) >> 16 & 0x3ff), bx = (int)(R(0x067) & 0x3ff), by = (int)(R(0x067) >> 16 & 0x3ff);
            if (bx >= (int)cur_c->w) bx = (int)cur_c->w - 1; if (by >= (int)cur_c->h) by = (int)cur_c->h - 1;
            int K = cur_scale;
            rc->sc = (VkRect2D){ { ax * K, ay * K }, { bx >= ax ? (uint32_t)((bx - ax + 1) * K) : 0, by >= ay ? (uint32_t)((by - ay + 1) * K) : 0 } };
        }
        uint32_t kc = R(0x103);
        rc->bc[0] = (kc & 255) / 255.f; rc->bc[1] = (kc >> 8 & 255) / 255.f; rc->bc[2] = (kc >> 16 & 255) / 255.f; rc->bc[3] = (kc >> 24) / 255.f;
        DsState s; draw_ds(&s);
        rc->cull = s.cull; rc->dt = s.dt; rc->dw = s.dw; rc->dop = s.dop; rc->ste = s.ste; rc->sfn = s.sfn; rc->sref = s.sref;
        rc->scmask = s.scmask; rc->swmask = s.swmask; memcpy(rc->sop, s.sop, sizeof rc->sop);
        rc->b[0] = (VkDescriptorBufferInfo){ ubuf.buf, uoff, UBO_SIZE };
        rc->b[1] = (VkDescriptorBufferInfo){ lbuf.buf, lut_off, sizeof light_lut + sizeof fog_lut };
        rc->b[2] = (VkDescriptorBufferInfo){ ubuf.buf, vsoff, VS_UBO_SIZE };
        rc->b[3] = (VkDescriptorBufferInfo){ pbuf.buf, prog_off, sizeof pica_vs_prog };
        rc->b[4] = (VkDescriptorBufferInfo){ abuf.buf, aoff, gpu && asize ? asize : 16 };
        memcpy(rc->ii, ii, sizeof ii);
        cur_c->dirty_batch = batch_no;
        g_vk_draws++; g_vk_verts += nvlist; g_vk_idx += nidx;
        kick();
        return;
    }
}
