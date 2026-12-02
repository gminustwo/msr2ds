/* The game file (dump.c): a .3ds, .cci or .cxi read as it is, or Azahar's compressed one (.zcci, .zcxi: Z3DS) read
   through its zstd frames, the same bytes. One handle serves every reader at once (a lock around each read). */
#ifndef PWR_DUMP_H
#define PWR_DUMP_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct DumpFile DumpFile;
DumpFile *dump_open(const char *path);   /* NULL when it cannot be opened, or its compressed form cannot be read */
int dump_read(DumpFile *d, uint64_t offset, void *dst, size_t size);   /* 0 when all of it was read */
const char *dump_error(void);            /* why this thread's last dump_read failed ("" when it did not) */
uint64_t dump_size(const DumpFile *d);   /* the game file's size (uncompressed) */
int dump_compressed(const DumpFile *d);  /* a Z3DS file */
void dump_close(DumpFile *d);
extern DumpFile *g_dump;   /* the game's (main.c): its RomFS for fs.c */

/* The game's NCCH: its header (0x200 bytes) and where it starts in the file, and whether its contents are plain: the
   NoCrypto flag, or an ExHeader with the SHA-256 the header gives for its plain text (some tools decrypt a dump and
   leave the flag as it was: No-Intro's decrypted European and Japanese ones). 0 when it is an NCCH and was read. */
int dump_ncch(DumpFile *d, uint8_t header[0x200], uint64_t *ncch_offset, int *plain);

/* Samus Returns' releases, by the program id an NCCH header gives (0x118) */
enum { MSR_USA, MSR_EUROPE, MSR_JAPAN, MSR_RELEASES };
int dump_release_of(uint64_t program);         /* MSR_USA..., -1 for another program */
const char *dump_release_name(int release);    /* "USA", "Europe", "Japan" ("?" for another) */
uint64_t dump_release_program(int release);    /* 0x00040000001BB200... */
extern int g_release;                          /* the game's (main.c load_dump; MSR_USA until then) */

void dump_sha256(const void *data, size_t size, uint8_t out[32]);
#ifdef __cplusplus
}
#endif
#endif
