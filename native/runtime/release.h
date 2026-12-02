/* The game's addresses in the running release (release.c). The port names the game's code and data as the North
   American game has them (the European game's are the same); the Japanese game is another build of the same code, its
   functions and data elsewhere (tools/msr/recomp/release_map_japan.inc). */
#ifndef MSR_RELEASE_H
#define MSR_RELEASE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The running release's address for a North American one; 0 where the Japanese game has none (code or data it
   changed: the log names the address once, and what checks the words there finds nothing of its own) */
uint32_t msr_addr(uint32_t usa);
/* An instruction word of the North American game at `usa`, as the running release has it there: an ARM B, BL or BLX
   with its target's offset from the new place (the rest are the same); 0 when the target or the place has none */
uint32_t msr_word(uint32_t usa, uint32_t word);

#ifdef __cplusplus
}
/* A game address as the North American game has it, given as the running release's wherever it is used */
struct GameAddr {
    uint32_t usa;
    operator uint32_t() const { return msr_addr(usa); }
};
/* the running release's address for a North American one (in place of a literal) */
inline uint32_t Rel(uint32_t usa) { return msr_addr(usa); }
#include <atomic>
/* The same, looked up once: for what is compared many times a frame (the GUI tree's method tables). A global, not
   const; used once the game runs (its release is known from load_dump on). */
struct GameAddrOnce {
    uint32_t usa;
    std::atomic<uint32_t> at{0};
    operator uint32_t() {
        uint32_t a = at.load(std::memory_order_relaxed);
        if (!a) { a = msr_addr(usa); at.store(a, std::memory_order_relaxed); }
        return a;
    }
};
#endif
#endif
