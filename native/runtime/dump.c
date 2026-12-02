/* The game file: a .3ds/.cci/.cxi read as it is, or Azahar's compressed Z3DS (.zcci, .zcxi) read in place, without
 * unpacking it (2026-11-03, msr2ds issue 22: "Is it possible to add support for compressed .zcci rom files?").
 * Z3DS (Azahar src/common/file_derived.h, Z3DSFileHeader, version 1): a 0x20-byte header
 *   0x00 "Z3DS", 0x04 the file's own magic ("NCSD"...), 0x08 u8 version 1, 0x0A u16 header size, 0x0C u32 metadata size
 *   (padded to 16), 0x10 u64 compressed size, 0x18 u64 uncompressed size,
 * the metadata, then zstd's seekable format (contrib/seekable_format/zstd_seekable_compression_format.md): independent
 * zstd frames (256 KiB of the game file each for a .cci) and, last in the file, a skippable frame (magic 0x184D2A5E)
 * holding a seek table: each frame's compressed and decompressed size (and a checksum when the descriptor's bit 7 says
 * so), then the frame count, the descriptor and 0x8F92EAB1. A read decompresses the frames it covers: whole ones
 * straight into the caller's buffer, partial ones through a few cached frames. zstd's own decoder (libzstd; the build
 * takes the system's or MSR_ZSTD_SOURCE, native/CMakeLists.txt). */
#include "dump.h"
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <zstd.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

DumpFile *g_dump;

/* why this thread's last read failed (dump_error), for the log: a game file on a drive that fails a read (a cloud or
   network drive, a failing USB drive) otherwise looks like a level that never loads (msr2ds issue 68, 2026-11-18) */
static _Thread_local char read_error[200];
static void failed(const char *fmt, ...) {
    va_list a; va_start(a, fmt); vsnprintf(read_error, sizeof read_error, fmt, a); va_end(a);
}
const char *dump_error(void) { return read_error; }

#define CACHE_BYTES (8u << 20)   /* the partly read frames kept decompressed */
#define CACHE_MAX 16

typedef struct { uint32_t frame; uint8_t *data; uint64_t used; } Cached;
struct DumpFile {
    FILE *f;
    pthread_mutex_t lock;
    uint64_t size;            /* the game file's */
    int z3ds;
    uint64_t base;            /* the seekable stream's start in the file */
    uint32_t frames;
    uint64_t *coff, *doff;    /* each frame's start, compressed (from base) and in the game file; frames + 1 entries */
    ZSTD_DCtx *dctx;
    uint8_t *cbuf; size_t cbuf_cap;
    Cached cache[CACHE_MAX]; int cached, cache_cap; uint64_t tick;
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static int raw_read(FILE *f, uint64_t off, void *dst, size_t n) {
    if (fseeko(f, (off_t)off, SEEK_SET)) { failed("it could not go to %llu in the file: %s", (unsigned long long)off, strerror(errno)); clearerr(f); return -1; }
    const size_t got = fread(dst, 1, n, f);
    if (got == n) return 0;
    if (ferror(f)) {
#ifdef _WIN32
        const unsigned long os = GetLastError();   /* the system's own code (cloud drives have their own: 362-400) */
        failed("the system's read failed after %zu of %zu bytes: %s, Windows error %lu", got, n, strerror(errno), os);
#else
        failed("the system's read failed after %zu of %zu bytes: %s", got, n, strerror(errno));
#endif
    } else {
        failed("the file ended after %zu of %zu bytes", got, n);
    }
    clearerr(f);
    return -1;
}

/* the seek table of a Z3DS file of `file_size` bytes; 0 when it is whole */
static int z3ds_open(DumpFile *d, uint64_t file_size) {
    uint8_t h[0x20], foot[9];
    if (raw_read(d->f, 0, h, sizeof h) || h[8] != 1) return -1;
    const uint64_t header = le32(h + 0x0A) & 0xffff, meta = le32(h + 0x0C);
    d->base = header + meta;
    d->size = le64(h + 0x18);
    if (d->base > file_size || file_size - d->base < 8 + sizeof foot) return -1;
    if (raw_read(d->f, file_size - sizeof foot, foot, sizeof foot) || le32(foot + 5) != 0x8F92EAB1u || (foot[4] & 0x7C)) return -1;
    const uint32_t frames = le32(foot), entry = foot[4] & 0x80 ? 12 : 8;
    if (!frames || frames > 0x8000000u) return -1;
    const uint64_t table = (uint64_t)frames * entry, start = file_size - sizeof foot - table - 8;   /* the skippable frame */
    if (table + sizeof foot + 8 > file_size - d->base) return -1;
    uint8_t skip[8];
    if (raw_read(d->f, start, skip, sizeof skip) || le32(skip) != 0x184D2A5Eu || le32(skip + 4) != table + sizeof foot) return -1;
    uint8_t *t = malloc(table);
    d->coff = malloc(((size_t)frames + 1) * sizeof *d->coff);
    d->doff = malloc(((size_t)frames + 1) * sizeof *d->doff);
    if (!t || !d->coff || !d->doff || raw_read(d->f, start + 8, t, table)) { free(t); return -1; }
    uint64_t c = 0, u = 0;
    uint32_t largest = 0;
    for (uint32_t i = 0; i < frames; i++) {
        const uint32_t cs = le32(t + (size_t)i * entry), ds = le32(t + (size_t)i * entry + 4);
        if (!cs || ds > 0x40000000u) { free(t); return -1; }   /* empty frames are allowed (zstd ends with one) */
        d->coff[i] = c; d->doff[i] = u;
        c += cs; u += ds;
        if (ds > largest) largest = ds;
    }
    free(t);
    d->coff[frames] = c; d->doff[frames] = u;
    if (u != d->size || d->base + c > start) return -1;   /* the frames end before the seek table */
    d->frames = frames;
    d->cache_cap = (int)(CACHE_BYTES / largest);
    if (d->cache_cap < 1) d->cache_cap = 1;
    if (d->cache_cap > CACHE_MAX) d->cache_cap = CACHE_MAX;
    d->dctx = ZSTD_createDCtx();
    return d->dctx ? 0 : -1;
}

DumpFile *dump_open(const char *path) {
    DumpFile *d = calloc(1, sizeof *d);
    if (!d || !path || !(d->f = fopen(path, "rb"))) { free(d); return NULL; }
    pthread_mutex_init(&d->lock, NULL);
    uint8_t magic[4] = {0};
    fseeko(d->f, 0, SEEK_END);
    const uint64_t file_size = (uint64_t)ftello(d->f);
    if (file_size >= 4 && !raw_read(d->f, 0, magic, 4) && !memcmp(magic, "Z3DS", 4)) {
        d->z3ds = 1;
        if (z3ds_open(d, file_size)) {
            fprintf(stderr, "dump: %s is a compressed game file (Z3DS) that cannot be read: damaged?\n", path);
            dump_close(d);
            return NULL;
        }
        fprintf(stderr, "dump: compressed (Z3DS), %u frames, %llu bytes as %llu\n", d->frames, (unsigned long long)file_size,
                (unsigned long long)d->size);
    } else {
        d->size = file_size;
    }
    return d;
}

uint64_t dump_size(const DumpFile *d) { return d ? d->size : 0; }
int dump_compressed(const DumpFile *d) { return d && d->z3ds; }

/* frame i decompressed into dst (its whole size); 0 when it was */
static int frame_into(DumpFile *d, uint32_t i, uint8_t *dst) {
    const uint64_t cs = d->coff[i + 1] - d->coff[i], ds = d->doff[i + 1] - d->doff[i];
    if (cs > d->cbuf_cap) {
        uint8_t *b = realloc(d->cbuf, (size_t)cs);
        if (!b) { failed("no memory for compressed frame %u", i); return -1; }
        d->cbuf = b; d->cbuf_cap = (size_t)cs;
    }
    if (raw_read(d->f, d->base + d->coff[i], d->cbuf, (size_t)cs)) return -1;
    const size_t n = ZSTD_decompressDCtx(d->dctx, dst, (size_t)ds, d->cbuf, (size_t)cs);
    if (ZSTD_isError(n)) { failed("compressed frame %u of %u did not decompress: %s", i, d->frames, ZSTD_getErrorName(n)); return -1; }
    if (n != ds) { failed("compressed frame %u of %u gave %zu bytes, not %llu", i, d->frames, n, (unsigned long long)ds); return -1; }
    return 0;
}

/* frame i, decompressed: from the cache, else into its least recently used slot */
static const uint8_t *frame_cached(DumpFile *d, uint32_t i) {
    Cached *slot = NULL;
    for (int k = 0; k < d->cached; k++)
        if (d->cache[k].frame == i) { d->cache[k].used = ++d->tick; return d->cache[k].data; }
    if (d->cached < d->cache_cap) {
        slot = &d->cache[d->cached++];
    } else {
        slot = &d->cache[0];
        for (int k = 1; k < d->cached; k++) if (d->cache[k].used < slot->used) slot = &d->cache[k];
    }
    slot->frame = UINT32_MAX;   /* empty until it holds frame i */
    slot->used = 0;
    const size_t ds = (size_t)(d->doff[i + 1] - d->doff[i]);
    uint8_t *data = realloc(slot->data, ds);
    if (!data) { failed("no memory for compressed frame %u", i); return NULL; }
    slot->data = data;
    if (frame_into(d, i, data)) return NULL;
    slot->frame = i;
    slot->used = ++d->tick;
    return data;
}

int dump_read(DumpFile *d, uint64_t offset, void *dst, size_t size) {
    read_error[0] = 0;
    if (!d || offset > d->size || size > d->size - offset) { failed("%zu bytes at %llu are past the game file's end", size, (unsigned long long)offset); return -1; }
    if (!size) return 0;
    pthread_mutex_lock(&d->lock);
    int r = 0;
    if (!d->z3ds) {
        r = raw_read(d->f, offset, dst, size);
    } else {
        uint32_t lo = 0, hi = d->frames - 1;   /* the frame holding offset */
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo + 1) / 2;
            if (d->doff[mid] <= offset) lo = mid; else hi = mid - 1;
        }
        uint8_t *out = dst;
        for (uint32_t i = lo; size && !r && i < d->frames; i++) {
            const uint64_t at = offset - d->doff[i], len = d->doff[i + 1] - d->doff[i];
            if (len <= at) continue;   /* an empty frame */
            const size_t take = (size_t)(len - at < size ? len - at : size);
            if (at == 0 && take == len) {
                r = frame_into(d, i, out);
            } else {
                const uint8_t *frame = frame_cached(d, i);
                if (frame) memcpy(out, frame + at, take);
                else r = -1;
            }
            out += take; offset += take; size -= take;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return r;
}

void dump_close(DumpFile *d) {
    if (!d) return;
    if (d->f) fclose(d->f);
    for (int k = 0; k < d->cached; k++) free(d->cache[k].data);
    free(d->cbuf); free(d->coff); free(d->doff);
    if (d->dctx) ZSTD_freeDCtx(d->dctx);
    pthread_mutex_destroy(&d->lock);
    if (g_dump == d) g_dump = NULL;
    free(d);
}

/* ---- the game's NCCH, and which release it is ---- */
int dump_ncch(DumpFile *d, uint8_t h[0x200], uint64_t *ncch_offset, int *plain) {
    uint64_t at = 0;
    if (dump_read(d, 0, h, 0x200)) return -1;
    if (!memcmp(h + 0x100, "NCSD", 4)) { at = (uint64_t)le32(h + 0x120) * 0x200; if (dump_read(d, at, h, 0x200)) return -1; }
    if (memcmp(h + 0x100, "NCCH", 4)) return -1;
    *ncch_offset = at;
    *plain = (h[0x188 + 7] & 4) != 0;
    if (!*plain) {   /* (the ExHeader's hash covers its first 0x400 bytes) */
        uint8_t ex[0x400], hash[32];
        if (dump_read(d, at + 0x200, ex, sizeof ex)) return -1;
        dump_sha256(ex, sizeof ex, hash);
        *plain = !memcmp(hash, h + 0x160, 32);
    }
    return 0;
}

int g_release = MSR_USA;
static const uint64_t programs[MSR_RELEASES] = { 0x00040000001BB200ull, 0x00040000001BFB00ull, 0x00040000001BFC00ull };
int dump_release_of(uint64_t program) {
    for (int r = 0; r < MSR_RELEASES; r++) if (programs[r] == program) return r;
    return -1;
}
const char *dump_release_name(int r) { return r == MSR_USA ? "USA" : r == MSR_EUROPE ? "Europe" : r == MSR_JAPAN ? "Japan" : "?"; }
uint64_t dump_release_program(int r) { return r >= 0 && r < MSR_RELEASES ? programs[r] : 0; }

/* ---- SHA-256 (FIPS 180-4) ---- */
static uint32_t rotr(uint32_t x, int n) { return x >> n | x << (32 - n); }
static void sha_block(uint32_t s[8], const uint8_t *p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, s, sizeof v);
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = v[7] + (rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        const uint32_t t2 = (rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof v[0]); v[4] += t1; v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s[i] += v[i];
}
void dump_sha256(const void *data, size_t size, uint8_t out[32]) {
    uint32_t s[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const uint8_t *p = data; size_t left = size;
    for (; left >= 64; p += 64, left -= 64) sha_block(s, p);
    uint8_t last[128] = { 0 }; memcpy(last, p, left); last[left] = 0x80;
    const size_t n = left < 56 ? 64 : 128; const uint64_t bits = (uint64_t)size * 8;
    for (int i = 0; i < 8; i++) last[n - 1 - i] = (uint8_t)(bits >> (8 * i));
    sha_block(s, last); if (n == 128) sha_block(s, last + 64);
    for (int i = 0; i < 8; i++) { out[4 * i] = (uint8_t)(s[i] >> 24); out[4 * i + 1] = (uint8_t)(s[i] >> 16); out[4 * i + 2] = (uint8_t)(s[i] >> 8); out[4 * i + 3] = (uint8_t)s[i]; }
}
