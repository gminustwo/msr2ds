// The camera zoom without objects popping in at the edges (msr-native). The zoom (and the 16:9 view, which shows 1/15
// more of the level at the sides) scales the top screen's draws in clip space (pica_vk.c, msr_world_scale): the picture
// is right, but the game culls and switches objects on by its own field of view, so things beyond the 3DS's frame
// appeared only as they crossed it. Here the game's camera draws with a field of view wide enough for what the zoomed
// view shows, and the renderer scales every draw made with it back by the same factor: the picture is the same, and the
// game draws everything in it.
//
// The camera (Samus Returns USA): the one object with the vtable 0x6D1FD4; +0x4C is the horizontal field of view in
// degrees (45 in play, 28 in a save station; it eases to +0x70, which the camera logic sets). Each frame its manager
// (0x2EB3B0) runs the camera in use's update through its vtable (0x33715C for this kind, called at 0x2EB644: logic,
// easing, and keeping the view inside the room's camera limits; a Metroid's fight has a camera of another kind), copies
// its position and field of view, lets its modifiers change them (a fight's framing of the arena), and hands them to the
// scene's render camera (0x173A70, called at 0x2EB850, the field of view in s0), which keeps the field of view and what
// comes of it (the half-angle tangents, the culling cone's sine and cosine: RenderFov) and builds the projection. That
// call's s0 is widened on entry (a call hook, dispatch.cpp), so the scene is drawn and culled wider. The camera's limits
// and framing are worked out with the render camera's last field of view: on the manager's entry the render camera gets
// the game's own values back (the next set-up widens them again), so the camera stays where it is at zoom 1 (with the
// wider values it moved off that place near the room's edges, and rose in a fight: the user saw the focus drift).
// A field of view whose tangent is G times wider brings every projected point G times closer to the screen's center,
// so clip x and y times G give the same picture (msr_fov_gain, measured per draw from its projection).
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include "msr.h"
#include "common/common_types.h"
#include "msr/presentation.h"
#include "cpu.h"
extern "C" {
#include "kernel.h"
}
extern "C" unsigned g_gsp_top_swaps;   /* gsp.c: game frames */

namespace {

namespace P = MSR::Presentation;

// (the North American game's addresses; the running release's: release.h)
constexpr GameAddr Vtable{0x6D1FD4};
constexpr std::array<GameAddr, 3> VtableWords{{{0x337450}, {0x5B1770}, {0x33629C}}};   // its words 1-3 (functions): this game, this version
constexpr GameAddr ManagerFn{0x2EB3B0};                           // the camera manager's frame (push {r4-sl, lr})
constexpr GameAddr UpdateFn{0x33715C}, UpdateReturn{0x2EB648};     // the camera's update, called by its manager
constexpr GameAddr SetViewFn{0x173A70}, SetViewReturn{0x2EB854};   // the render camera's set-up, called by the manager
constexpr u32 SetViewCamera = 0xD8;                             // in the set-up's r0: the render camera
constexpr u32 FovNow = 0x4C, FovTarget = 0x70, Size = 0x100;
constexpr float Rad = 3.14159265f / 180.f;
constexpr GameAddr GamePointer{0x76F314};                         // the game; Samus's entity through a handle (msr/cheats.h)
constexpr std::array<u32, 3> PlayerHandles{0xFC, 0xF0, 0xF4};

bool Valid(u32 address) { return address >= 0x00100000 && k_region_state(address) != 0; }
float Rf(u32 a) { u32 w = rd32(a); float f; std::memcpy(&f, &w, 4); return f; }
void Wf(u32 a, float f) { u32 w; std::memcpy(&w, &f, 4); wr32(a, w); }
bool Sane(float fov) { return fov > 1.f && fov < 170.f; }
// a field of view whose half-angle tangent is g times the given one's
float Widen(float fov, float g) { return std::fmin(2.f * std::atan(g * std::tan(fov * Rad * .5f)) / Rad, 170.f); }

struct {
    std::atomic<int> scan{0};      // 0 idle, 1 running, 2 done
    std::atomic<u32> found{0};
    std::atomic<u32> camera{0};    // set by the main thread, read by the hooks (game thread)
    std::atomic<u32> active{0};    // the camera its manager last updated (UpdateHook, game thread)
    double next_scan = 0;
    std::atomic<float> gain{1};    // wanted (eased), main thread -> hooks
    float eased = 1;
    double last_s = 0;
    std::atomic<int> supported{-1};
    // the last set-ups' projections, as the renderer meets them in the draws: (the projection's x scale's bits << 32 |
    // the gain it was widened by's bits), 0 = none; written by the hooks (game thread), read by the GX thread
    std::array<std::atomic<uint64_t>, 16> setups{};
    unsigned setup_n = 0;
    // game thread (hooks): the render camera and the fields of view last handed to it, the game's and the widened one
    u32 render = 0;
    float render_own = 0, render_wide = 0;
    // the view last set up (SetViewHook), as drawn: the eye and the game's own field of view, for the mouse's aim
    std::atomic<float> view_x{0}, view_y{0}, view_z{0}, view_fov{0};
    std::atomic<unsigned> view_frame{0};
} cam;

u32 FindCamera() {
    uint32_t base[64], size[64], state[64];
    const int n = k_region_list(base, size, state, 64);
    const u32 vtable = Vtable;   // (looked up once for the scan)
    for (int r = 0; vtable && r < n; ++r) {
        if ((state[r] != 5 && state[r] != 7) || base[r] < 0x08000000 || size[r] < Size) continue;
        for (u32 o = 0; o + Size <= size[r]; o += 4) {
            const u32 at = base[r] + o;
            if (rd32(at) == vtable && Sane(Rf(at + FovNow)) && Sane(Rf(at + FovTarget))) return at;
        }
    }
    return 0;
}

// A set-up handing the render camera the field of view wide for the game's own: the projection it builds (its x scale,
// 1 / tan(wide / 2), as the draws carry it) and how much wider than the game's it is
void Note(float own, float wide) {
    const float scale = 1.f / std::tan(wide * Rad * .5f), gain = std::tan(wide * Rad * .5f) / std::tan(own * Rad * .5f);
    u32 s, g;
    std::memcpy(&s, &scale, 4);
    std::memcpy(&g, &gain, 4);
    cam.setups[cam.setup_n++ % cam.setups.size()].store(static_cast<uint64_t>(s) << 32 | g, std::memory_order_release);
}

// The render camera's fields that come from its field of view f (as 0x19997C sets them): the half-angle tangents
// (+0x4C, and +0x48 over its aspect +0x64), f (+0x50), the vertical angle (+0x54, radians), and the culling cone (half
// the angle plus a degree: sine, cosine, 1 / cosine, cosine squared, tangent at +0x1D8..+0x1E8).
void RenderFov(u32 rc, float f) {
    const float aspect = Rf(rc + 0x64);
    if (!(aspect > .1f && aspect < 10.f)) return;
    const float t = std::tan(f * Rad * .5f), tv = t / aspect, m = (f * .5f + 1.f) * Rad, sn = std::sin(m), cs = std::cos(m);
    Wf(rc + 0x48, tv);
    Wf(rc + 0x4C, t);
    Wf(rc + 0x50, f);
    Wf(rc + 0x54, 2.f * std::atan(tv));
    Wf(rc + 0x1D8, sn);
    Wf(rc + 0x1DC, cs);
    Wf(rc + 0x1E0, 1.f / cs);
    Wf(rc + 0x1E4, cs * cs);
    Wf(rc + 0x1E8, sn / cs);
}

// On entry to the camera manager's frame, before any camera logic of the frame (a camera's own update, the modifiers
// the manager runs on the view): the render camera's fields as the game set them, where they are still the widened
// ones the last set-up made. The camera's limits and a fight's framing are worked out from them. With the wider values
// the view kept away from a room's edges (the user saw the focus drift), and in a Metroid's fight, whose camera is
// another kind (its update is not 0x33715C) framed by a modifier, the camera rose with the wider view: in ultrawide
// Samus stood at the bottom edge, cut off (2026-11-05, the user's video). The next set-up widens them again.
void ManagerHook(CPU*) {
    const u32 rc = cam.render;
    if (!rc || cam.render_wide == cam.render_own || !Valid(rc + 0x1EC)) return;
    if (std::fabs(Rf(rc + 0x50) - cam.render_wide) > 1e-3f) return;   // set since by someone else
    RenderFov(rc, cam.render_own);
}

// On entry to the camera's update from its manager: the camera of its kind in use (msr_camera_frame)
void UpdateHook(CPU* c) {
    if (c->r[14] == UpdateReturn && rd32(c->r[0]) == Vtable) cam.active.store(c->r[0], std::memory_order_relaxed);
}

// On entry to the render camera's set-up from the camera's manager: the field of view (s0) the manager hands it, from
// whichever camera and modifiers made the view, widened by the zoom's gain; and the eye (r1: x, y, z), the view as
// drawn, for the mouse's aim (msr_samus_view).
void SetViewHook(CPU* c) {
    if (c->r[14] != SetViewReturn) return;
    float own; std::memcpy(&own, &c->s[0], 4);
    if (!Sane(own)) return;
    const float g = cam.gain.load(std::memory_order_relaxed);
    const u32 rc = rd32(c->r[0] + SetViewCamera);
    const float wide = g > 1.f ? Widen(own, g) : own;
    Note(own, wide);
    cam.render = Valid(rc + 0x1EC) ? rc : 0;
    cam.render_own = own;
    cam.render_wide = wide;
    if (wide != own) std::memcpy(&c->s[0], &wide, 4);
    if (Valid(c->r[1] + 12)) {
        cam.view_x.store(Rf(c->r[1]), std::memory_order_relaxed);
        cam.view_y.store(Rf(c->r[1] + 4), std::memory_order_relaxed);
        cam.view_z.store(Rf(c->r[1] + 8), std::memory_order_relaxed);
        cam.view_fov.store(own, std::memory_order_relaxed);
        cam.view_frame.store(g_gsp_top_swaps, std::memory_order_release);
    }
}

} // namespace

// Each VBlank (main.c), on the main thread: find the camera, choose the gain the zoom asks for.
extern "C" void msr_camera_frame(double now) {
    if (cam.supported.load(std::memory_order_relaxed) < 0) {
        bool ok = Vtable && SetViewFn && SetViewReturn && UpdateFn && ManagerFn;
        for (std::size_t i = 0; i < VtableWords.size(); ++i)
            if (rd32(Vtable + 4 + 4 * static_cast<u32>(i)) != VtableWords[i]) ok = false;
        if (ok && getenv("PWR_NO_CAMERA_FOV")) ok = false;
        // push {r4-r6, lr} at both; bl 0x173A70 before its return address; the manager's push {r4-sl, lr}
        if (ok && (rd32(SetViewFn) != 0xE92D4070u || rd32(SetViewReturn - 4) != msr_word(0x2EB854 - 4, 0xEBFA2086u) || rd32(UpdateFn) != 0xE92D4070u ||
                   rd32(ManagerFn) != 0xE92D47F0u))
            ok = false;
        if (ok && (!rt_add_call_hook(SetViewFn, SetViewHook) || !rt_add_call_hook(UpdateFn, UpdateHook) ||
                   !rt_add_call_hook(ManagerFn, ManagerHook)))
            ok = false;
        if (!ok) std::fprintf(stderr, "msr: camera: not this game's version (or off), the zoom scales the picture only\n");
        cam.supported.store(ok ? 1 : 0, std::memory_order_release);
    }
    if (!cam.supported.load(std::memory_order_relaxed)) return;
    const float seconds = cam.last_s > 0 ? static_cast<float>(std::fmin(now - cam.last_s, .1)) : 0.f;
    cam.last_s = now;

    // the camera: found again when its object is gone (an area load, a save state)
    u32 at = cam.camera.load();
    if (at && (!Valid(at + Size - 4) || rd32(at) != Vtable || !Sane(Rf(at + FovTarget)))) cam.camera.store(at = 0);
    // the camera the game updates, when it is another one of its kind than the one found (#31: the scan finds the first
    // in memory, and a camera kept but no longer used put Samus elsewhere on the screen for the mouse's aim)
    if (const u32 active = cam.active.load(std::memory_order_relaxed);
        active && active != at && Valid(active + Size - 4) && rd32(active) == Vtable && Sane(Rf(active + FovTarget))) {
        cam.camera.store(at = active);
        std::fprintf(stderr, "msr: camera at %08x, the one the game updates (field of view %g)\n", at, Rf(at + FovTarget));
    }
    if (!at) {
        if (cam.scan.load() == 2) {
            at = cam.found.exchange(0); cam.scan.store(0);
            if (at) {
                cam.camera.store(at);
                std::fprintf(stderr, "msr: camera at %08x (field of view %g)\n", at, Rf(at + FovTarget));
            }
        } else if (cam.scan.load() == 0 && now >= cam.next_scan && msr_world_in_play()) {
            cam.next_scan = now + 1.0;
            cam.scan.store(1);
            std::thread([] {   // ~25 ms: not on this thread
                k_background_thread();
                cam.found.store(FindCamera());
                cam.scan.store(2);
            }).detach();
        }
    }

    // the gain wanted: the zoomed view's widest axis over the game's, in play. With the menu's "Draw only the 3DS's view"
    // (Presentation::wide_culling off; the Minimum preset sets it), 1: the game draws what the 3DS's view shows, as in the emulator-based 1.x, whose zoom
    // and 16:9 only scaled the picture. The hooks stay, for the mouse's aim (msr_samus_view); PWR_NO_CAMERA_FOV=1 leaves
    // them out, and the aim with them.
    // the view's larger squeeze: 15/16 at 16:9, 15/32 at 32:9, 0.9 (up the view) at 16:10
    // (4:3 mode: 0.8 up the view; without either, the 5:3 view's 1)
    const float ws = P::widescreen.load(std::memory_order_relaxed) || P::aspect_4_3.load(std::memory_order_relaxed)
                         ? std::fmin(P::ViewScale(), P::ViewScaleV()) : 1.f;
    const float zoom = P::world_zoom.load(std::memory_order_relaxed);
    const bool widen = P::wide_culling.load(std::memory_order_relaxed);
    const float want = widen && at && msr_world_in_play() ? std::fmax(1.f, 1.f / (ws * zoom)) : 1.f;
    cam.eased += (want - cam.eased) * (1.f - std::exp(-8.f * seconds));
    if (std::fabs(want - cam.eased) < .0005f || msr_credits_showing()) cam.eased = want;   // (the credits: out of play at once)
    cam.gain.store(cam.eased, std::memory_order_relaxed);
}

// The renderer (pica_vk.c, pica_gl.c): the gain a draw made with a camera's projection (x scale px) was widened by: that
// of the last set-up that built this projection (the draws lag the set-ups by a frame or two); 0 when none of the last
// set-ups did: another camera's, which the hooks never widened, drawn as the game frames it. The elevator's ride is one
// (its close-up of Samus, a 27-degree view): it took the gain of the camera's last set-up, 2.15 in ultrawide at zoom 0.7,
// and showed her half again as large as the game does (2026-12-06, the user: "the screen is SUPER ZOOMED in on her").
// Without the hooks (another version of the game, PWR_NO_CAMERA_FOV) 1: the zoom scales the picture.
extern "C" float msr_fov_gain(float px) {
    if (cam.supported.load(std::memory_order_acquire) != 1) return 1.f;
    for (const auto& s : cam.setups) {
        const uint64_t v = s.load(std::memory_order_acquire);
        if (!v) continue;
        float scale, gain;
        const u32 sb = static_cast<u32>(v >> 32), gb = static_cast<u32>(v);
        std::memcpy(&scale, &sb, 4);
        std::memcpy(&gain, &gb, 4);
        if (std::fabs(px - scale) <= 2e-3f * scale) return gain >= 1.f && gain < 8.f ? gain : 1.f;
    }
    return 0.f;
}

// video.c (mouse aiming): Samus on the top screen, in the game's own view (zoom 1, the 3DS's 5:3 frame): *h to the right
// and *v up, -1..1 across it. The point is where her entity is drawn, its transform's translation (+0x70, +0x80; her
// position at +0xFC, +0x100 is the same in play), which the camera (looking straight down -z) shows at about her arm
// cannon's height. Her entity is found as the game finds it (0x27109C): the first of the player handles that is set
// (#31: the next one was tried whenever the position and the translation differed, and the aim then followed another
// entity or froze). 0 outside play; PWR_AIM_TRACE=1 logs why, each time the reason changes.
extern "C" int msr_samus_view(float* h, float* v) {
    static const bool trace = std::getenv("PWR_AIM_TRACE") != nullptr;
    static const char* last = "";
    const auto result = [](const char* why) {
        if (trace && std::strcmp(why, last) != 0) { std::fprintf(stderr, "msr: aim: %s\n", why); last = why; }
        return why[0] == 'o' ? 1 : 0;
    };
    if (!msr_world_in_play()) return result("not in play");
    // the view as the manager last set it up (SetViewHook), whichever camera made it (a fight's is another kind, and
    // the camera found then stood still elsewhere)
    if (g_gsp_top_swaps - cam.view_frame.load(std::memory_order_acquire) > 30) return result("no view set up");
    const float ex = cam.view_x.load(std::memory_order_relaxed), ey = cam.view_y.load(std::memory_order_relaxed);
    const float ez = cam.view_z.load(std::memory_order_relaxed), fov = cam.view_fov.load(std::memory_order_relaxed);
    const u32 game = rd32(GamePointer);
    u32 entity = 0;
    for (const u32 offset : PlayerHandles) {
        if (!Valid(game + offset + 4)) return result("no game object");
        const u32 handle = rd32(game + offset);
        if (!handle) continue;
        entity = Valid(handle + 12) ? rd32(handle + 8) : 0;
        break;
    }
    if (!Valid(entity + 0x108)) return result("no Samus");
    const float x = Rf(entity + 0x70), y = Rf(entity + 0x80), z = Rf(entity + 0x104);
    const float dz = ez - z, t = std::tan(fov * Rad * .5f);
    if (!(dz > 1.f) || !(t > 0.f)) return result("camera not behind her");
    *h = (x - ex) / (dz * t);
    *v = (y - ey) / (dz * t * (240.f / 400.f));
    if (!std::isfinite(*h) || !std::isfinite(*v) || std::fabs(*h) >= 4.f || std::fabs(*v) >= 4.f) return result("off the screen");
    return result("ok");
}
