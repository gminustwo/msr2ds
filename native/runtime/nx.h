/* The Switch's side of the program (nx.c): msr-native.nro, started from Atmosphere's homebrew menu. The launcher and
 * the game run one after the other in the same program (msr_nx_play: the Switch starts no second one); the end of either
 * goes back to the HOME menu. The user folder is beside the .nro
 * (sdmc:/switch/msr-native/user), where a PC copies the game file and the native code (Build for Android: the same
 * AArch64 code, loaded by nx.c's own loader). The Switch also gives the functions of android.h that make sense there
 * (msr_android_root, msr_android_module, msr_android_relaunch, msr_android_open_url, msr_android_http, the performance
 * hints); the rest are left out of its build (MSR_HANDHELD sites that are __ANDROID__ only). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The start: the folder of the .nro made the current one (the paths are user/..., as in a PC's folder), the log's
   console over the network when nxlink started it (a developer's start: its stdout and stderr go back to the PC), and
   the start's arguments, from user/switch-args.txt when the homebrew loader gave none and that file is there (a test:
   one argument a line, as the launcher's Play would give them; the file is removed once read). */
void msr_nx_start(int *argc, char ***argv);
/* The launcher's Play: the game's arguments (the program's name first), copied; main.c takes them once the launcher has
   closed (1; 0 when there was no Play) and runs the game with them */
void msr_nx_play(int argc, const char *const *argv);
int msr_nx_play_args(int *argc, char ***argv);
/* OpenGL contexts made while this is on share their objects with the one made before it (video_gl.c) */
void msr_nx_gl_share(int on);
/* The game's start: the processor at its fastest official clock (1785 MHz, the boost the Switch's own games load
   with), the GPU at the docked clock while docked; what was set is logged. msr_nx_clocks_restore puts the system's
   back (the game's end). */
void msr_nx_clocks(void);
void msr_nx_clocks_restore(void);
/* The 3DS's 4 GiB address space: reserved, with nothing behind it (Horizon commits no memory on first touch, and the
   homebrew menu started from the album has ~400 MB in all). msr_nx_guest_commit puts memory behind the parts the game
   is given (kernel.c k_add_region: its code, heap, linear heap and stack; rt_mem_commit), and msr_nx_guest_memory those
   it always has: VRAM (with frame interpolation's shadow copies), DSP RAM, the kernel's pages, the shared memory blocks'
   place above the stack. An address outside them is a crash, its address in the log. NULL when it cannot be done. */
uint8_t *msr_nx_guest_memory(size_t *size);
int msr_nx_guest_commit(uint32_t addr, size_t len);   /* 0 done (or there already), -1 no memory */
int msr_nx_guest_present(uint32_t addr);               /* 1 when memory is behind that address (reading it is safe) */
/* The game's end: the clocks put back and the whole program ended at once, its threads with it (back to the HOME
   menu). Does not return. */
void msr_nx_game_end(void);
/* A [memory] line in the log: the heap (all of it, what malloc took from it and what it holds now), at `when` */
void msr_nx_memory_line(const char *when);
/* The memory this program may use and what it uses now, in bytes */
void msr_nx_memory(uint64_t *total, uint64_t *used);
/* This thread's processor time in nanoseconds (svcGetInfo's thread ticks), 0 when unknown */
uint64_t msr_nx_thread_cpu_ns(void);
/* The crash report (the log's last lines: the exception, where, the calls), set up at the start */
void msr_nx_crash_report(void);
/* The system for the log's first lines: "Horizon <firmware>, Atmosphere <version>, <model>" */
void msr_nx_system_text(char *out, size_t n);
/* stderr and stdout into the log's writer thread (log.c): the Switch has no pipes. Writes go into a buffer that
   msr_nx_log_read takes them from (blocking; 0 once msr_nx_log_close was called and all is read). msr_nx_log_direct
   sends them straight to `fd` instead (the crash report's end, the program's). */
void msr_nx_log_capture(int stdout_too);
size_t msr_nx_log_read(char *buf, size_t n);
void msr_nx_log_direct(int fd);
/* Where an address is, for the crash report: "msr-native.nro+0x1234" or "libmsr_aot.so+0x5678"; 0 when in neither */
int msr_nx_where(uintptr_t addr, char *out, size_t n);
/* timegm (the C library has none) */
#include <time.h>
time_t msr_nx_timegm(struct tm *tm);

#ifdef __cplusplus
}
#endif
