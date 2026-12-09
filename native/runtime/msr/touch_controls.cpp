// On-screen touch controls for phones (#110): a circle pad, the face buttons, L and R, the D-pad (the Aeion abilities),
// Morph Ball and the next beam (ZL and ZR as the port has them), Start and the settings, drawn over play (overlay.cpp
// DrawTouchControls) and given to the game as the keyboard and a pad are (input.c input_touch_controls).
//
// Shown in play (not in the game's menus, where a finger is the stylus on the touch screen's pieces, nor while the
// settings show). The Touch controls setting: Auto (the default) shows them once the touch screen is used and hides them
// when a pad or the keyboard is, On always in play, Off never. A finger that lands on none of them goes on as before
// (SDL's mouse from the touch: the touch screen's pieces in the view).
//
// Positions are in the window's unit square (SDL's finger coordinates), sizes in its height; a finger keeps the control
// it landed on, but for the face buttons and the D-pad, where sliding across presses the next one. The circle pad
// floats: its middle is where the finger lands in the left part of the screen.
// PWR_TOUCH_MOUSE=1 (tests on a PC): the left mouse button is a finger, and Auto shows them.
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>
#include "msr.h"
extern "C" {
#include "input.h"
}

namespace {

enum Id { CircleArea, A, B, X, Y, L, R, ZL, ZR, Up, Down, Left, Right, Start, Menu, Count };
struct Def { Id id; float x, y, r; const char* label; int control; };   // control: C_* (-1: handled here)
// x: of the width, y: of the height, r: radius in the height
constexpr Def Defs[] = {   // (clear of the HUD at the top left and the map at the top right)
    {A, .935f, .70f, .072f, "A", C_A},    {B, .855f, .84f, .072f, "B", C_B},
    {X, .855f, .56f, .072f, "X", C_X},    {Y, .775f, .70f, .072f, "Y", C_Y},
    {L, .070f, .30f, .065f, "L", C_L},    {R, .930f, .30f, .065f, "R", C_R},
    {ZL, .070f, .47f, .055f, "Morph", C_ZL}, {ZR, .930f, .44f, .055f, "Beam", C_ZR},
    {Up, .215f, .31f, .045f, "", C_UP},   {Down, .215f, .49f, .045f, "", C_DOWN},
    {Left, .168f, .40f, .045f, "", C_LEFT}, {Right, .262f, .40f, .045f, "", C_RIGHT},
    {Start, .575f, .07f, .045f, "Start", C_START}, {Menu, .425f, .07f, .045f, "Menu", -1},
};
constexpr float StickRadius = .13f;   // of the height: the circle pad's travel

struct Finger { SDL_FingerID id = 0; int on = -1; bool used = false; float x0 = 0, y0 = 0, x = 0, y = 0; };
std::mutex lock;
Finger fingers[10];
std::atomic<bool> shown{false};       // drawn and taking fingers this frame
std::atomic<bool> touched{false};     // Auto: the touch screen was the last thing used
float aspect = 16.f / 9.f;            // the window's width over its height
float stick_x0 = -1, stick_y0 = -1, stick_x = 0, stick_y = 0;   // the circle pad's middle and the finger (unit square)
uint32_t held_mask = 0;               // Defs held (bit = index)
bool zl_held = false, zr_held = false;

int Setting() {   // 0 off, 1 auto, 2 on
    return msr_settings_touch_controls();
}
bool MouseTest() {
    static const bool on = std::getenv("PWR_TOUCH_MOUSE") != nullptr;
    return on;
}

// the control under (x, y) in the unit square, or -1; the circle pad's area (CircleArea) is the left part's rest
int Hit(float x, float y) {
    int best = -1;
    float best_d = 1e9f;
    for (const Def& d : Defs) {
        const float dx = (x - d.x) * aspect, dy = y - d.y, dist = std::sqrt(dx * dx + dy * dy);
        if (dist <= d.r * 1.25f && dist < best_d) { best = d.id; best_d = dist; }
    }
    if (best >= 0) return best;
    if (x < .42f && y > .55f) return CircleArea;
    return -1;
}
const Def* DefOf(int id) {
    for (const Def& d : Defs) if (d.id == id) return &d;
    return nullptr;
}
bool Slides(int id) { return id == A || id == B || id == X || id == Y || id == Up || id == Down || id == Left || id == Right; }

// the buttons and circle pad the fingers hold, to input.c (under lock)
void Apply() {
    uint32_t mask = 0;
    stick_x0 = -1;
    for (const Finger& f : fingers) {
        if (f.on < 0) continue;
        if (f.on == CircleArea) { stick_x0 = f.x0; stick_y0 = f.y0; stick_x = f.x; stick_y = f.y; continue; }
        mask |= 1u << f.on;
    }
    uint32_t bits = 0;
    for (const Def& d : Defs) {
        if (!(mask & (1u << d.id)) || d.control < 0 || d.control == C_ZL || d.control == C_ZR) continue;
        bits |= input_control_bit(d.control);
    }
    int sx = 0, sy = 0;
    if (stick_x0 >= 0) {
        float dx = (stick_x - stick_x0) * aspect / StickRadius, dy = (stick_y0 - stick_y) / StickRadius;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len > 1.f) { dx /= len; dy /= len; }
        sx = static_cast<int>(std::lround(dx * 32767.f));
        sy = static_cast<int>(std::lround(dy * 32767.f));
    }
    input_touch_controls(bits, sx, sy);
    // Morph Ball and the next beam: the port's ZL and ZR (taps on the touch screen's pieces, as the keys do: video.c)
    const bool zl = mask & (1u << ZL), zr = mask & (1u << ZR);
    if (zl != zl_held) { msr_trigger_hold(0, zl); if (zl) msr_trigger(0); zl_held = zl; }
    if (zr != zr_held) { msr_trigger_hold(1, zr); if (zr) msr_trigger(1); zr_held = zr; }
    if ((mask & (1u << Menu)) && !(held_mask & (1u << Menu))) msr_overlay_toggle();
    held_mask = mask;
}

void ReleaseAll() {
    for (Finger& f : fingers) f = Finger{};
    Apply();
}

} // namespace

// video.c: an SDL event, with the window's size; 1 when it was the touch controls' (SDL's mouse from that finger is not
// handled further either)
extern "C" int msr_touch_controls_event(const SDL_Event* e, int window_w, int window_h) {
    std::scoped_lock guard{lock};
    if (window_h > 0) aspect = static_cast<float>(window_w) / static_cast<float>(window_h);
    SDL_FingerID id = 0;
    float x = 0, y = 0;
    int type = 0;   // 1 down, 2 motion, 3 up
    if (e->type == SDL_FINGERDOWN || e->type == SDL_FINGERMOTION || e->type == SDL_FINGERUP) {
        id = e->tfinger.fingerId + 1;
        x = e->tfinger.x; y = e->tfinger.y;
        type = e->type == SDL_FINGERDOWN ? 1 : e->type == SDL_FINGERMOTION ? 2 : 3;
        if (type == 1) touched = true;
    } else if (e->type == SDL_MOUSEBUTTONDOWN || e->type == SDL_MOUSEBUTTONUP || e->type == SDL_MOUSEMOTION) {
        const bool from_touch = (e->type == SDL_MOUSEMOTION ? e->motion.which : e->button.which) == SDL_TOUCH_MOUSEID;
        if (from_touch) {   // SDL's mouse from a finger: not the touch controls' own, unless that finger is theirs
            for (const Finger& f : fingers) if (f.on >= 0 && f.used) return 1;
            return 0;
        }
        if (!MouseTest() || window_w <= 0 || window_h <= 0) return 0;
        id = 1000;   // the mouse as a finger (PWR_TOUCH_MOUSE)
        const int mx = e->type == SDL_MOUSEMOTION ? e->motion.x : e->button.x, my = e->type == SDL_MOUSEMOTION ? e->motion.y : e->button.y;
        x = static_cast<float>(mx) / static_cast<float>(window_w);
        y = static_cast<float>(my) / static_cast<float>(window_h);
        if (e->type == SDL_MOUSEBUTTONDOWN && e->button.button == SDL_BUTTON_LEFT) { type = 1; touched = true; }
        else if (e->type == SDL_MOUSEBUTTONUP && e->button.button == SDL_BUTTON_LEFT) type = 3;
        else if (e->type == SDL_MOUSEMOTION && (e->motion.state & SDL_BUTTON_LMASK)) type = 2;
        else return 0;
    } else {
        return 0;
    }
    Finger* f = nullptr;
    for (Finger& g : fingers) if (g.on >= 0 && g.id == id) f = &g;
    if (type == 1) {
        if (!shown) return 0;
        const int on = Hit(x, y);
        if (on < 0) return 0;   // (the touch screen's pieces, as before)
        if (!f) for (Finger& g : fingers) if (g.on < 0) { f = &g; break; }
        if (!f) return 1;
        *f = Finger{id, on, true, x, y, x, y};
        Apply();
        return 1;
    }
    if (!f) return 0;
    if (type == 2) {
        f->x = x; f->y = y;
        if (Slides(f->on)) {   // sliding across the face buttons or the D-pad presses the one under the finger
            const int on = Hit(x, y);
            if (on >= 0 && Slides(on)) f->on = on;
        }
        Apply();
        return 1;
    }
    f->on = -1;
    Apply();
    return 1;
}

// video.c, each frame: whether they show (in play, the settings closed; Auto: after the touch screen was used, until a
// pad or the keyboard is); fingers let go when they stop showing
// PWR_TEST_TOUCH_CONTROLS=<s>:down|move|up:<x>:<y>[:<finger>],...: SDL finger events at those run times (from the first
// frame), in the window's unit square (tests: a background window's posted clicks land where the pointer is)
static void TestFingers() {
    static int state = -1;
    static const char* script;
    static double t0;
    static int next;   // the script's entries done
    if (state < 0) {
        script = std::getenv("PWR_TEST_TOUCH_CONTROLS");
        state = script != nullptr;
        t0 = static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(SDL_GetPerformanceFrequency());
    }
    if (!state) return;
    const double t = static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(SDL_GetPerformanceFrequency()) - t0;
    int index = 0;
    for (const char* p = script; p && *p; ++index) {
        char* end;
        const double at = std::strtod(p, &end);
        if (end == p || *end != ':') return;
        p = end + 1;
        const int type = !std::strncmp(p, "down", 4) ? SDL_FINGERDOWN : !std::strncmp(p, "move", 4) ? SDL_FINGERMOTION : SDL_FINGERUP;
        while (*p && *p != ':' && *p != ',') ++p;
        float x = 0, y = 0;
        long finger = 0;
        if (*p == ':') { x = std::strtof(p + 1, &end); p = end; }
        if (*p == ':') { y = std::strtof(p + 1, &end); p = end; }
        if (*p == ':') { finger = std::strtol(p + 1, &end, 10); p = end; }
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
        if (index < next) continue;
        if (at > t) return;
        next = index + 1;
        SDL_Event e{};
        e.type = static_cast<Uint32>(type);
        e.tfinger.touchId = 1;
        e.tfinger.fingerId = finger;
        e.tfinger.x = x;
        e.tfinger.y = y;
        e.tfinger.pressure = 1.f;
        SDL_PushEvent(&e);
        std::fprintf(stderr, "test: PWR_TEST_TOUCH_CONTROLS: finger %ld %s at %.3f,%.3f\n", finger,
                     type == SDL_FINGERDOWN ? "down" : type == SDL_FINGERMOTION ? "moves" : "up", x, y);
    }
}

extern "C" void msr_touch_controls_frame(int in_play, int menu_open) {
    TestFingers();
    const int setting = Setting();
    const bool want = setting != 0 && in_play && !menu_open && (setting == 2 || touched.load());
    if (want != shown.load()) {
        shown = want;
        if (!want) { std::scoped_lock guard{lock}; ReleaseAll(); }
    }
}

// video.c: a pad's button or a key was used (Auto hides them)
extern "C" void msr_touch_controls_other_input(void) {
    if (touched.exchange(false) && Setting() == 1) {
        shown = false;
        std::scoped_lock guard{lock};
        ReleaseAll();
    }
}

// overlay.cpp: what to draw (positions in the unit square, radii in the height), 0 when they don't show
extern "C" int msr_touch_controls_layout(MsrTouchControl* out, int max) {
    if (!shown.load()) return 0;
    std::scoped_lock guard{lock};
    int n = 0;
    for (const Def& d : Defs) {
        if (n >= max) break;
        MsrTouchControl& c = out[n++];
        c.x = d.x; c.y = d.y; c.r = d.r;
        c.held = (held_mask & (1u << d.id)) != 0;
        c.kind = d.id >= Up && d.id <= Right ? 1 + (d.id - Up) : 0;   // the D-pad's arrows: 1 up, 2 down, 3 left, 4 right
        std::snprintf(c.label, sizeof c.label, "%s", d.label);
    }
    if (n < max) {   // the circle pad: where it floats while held, else where a thumb would put it
        MsrTouchControl& c = out[n++];
        c.kind = 5;
        c.r = StickRadius;
        c.held = stick_x0 >= 0;
        c.x = c.held ? stick_x0 : .14f; c.y = c.held ? stick_y0 : .74f;
        c.knob_x = c.held ? stick_x : c.x; c.knob_y = c.held ? stick_y : c.y;
        c.label[0] = 0;
    }
    return n;
}
