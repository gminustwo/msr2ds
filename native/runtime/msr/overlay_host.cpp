// The emulator-based build's settings overlay on msr-native: src/msr/overlay.cpp itself (Dear ImGui), so the menu,
// its tabs and its look are the same. video.c hands it SDL's events and draws it at the end of its presentation pass;
// its actions are applied here: display and sound through video.c, main.c and dsp.c, the controls through input.c's
// bindings (saved in settings.ini [native_controls]), the mods and texture packs through mods.cpp, as the launcher
// does. Display and sound changes are also written to settings.ini [native] for the launcher to take over.
#include <SDL3/SDL.h>
#include <imgui.h>
#include <vulkan/vulkan.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include "ini.h"
#include "mods.h"
#include "msr.h"
#include "msr/frame_rate.h"
#include "msr/overlay.h"
#include "msr/presentation.h"
extern "C" {
#include "input.h"   // the triggers as buttons (PAD_TRIGGER_*), their press point
}
#ifdef __SWITCH__
#include "msr_gl_lock.h"   // ImGui's OpenGL calls, under the lock of the rest (one thread at a time)
#else
#define MSR_GL_HOLD() ((void)0)
#endif
#ifdef __ANDROID__
#include "android.h"   // msr_android_bottom_available: the Bottom screen on the second display row
#endif

extern "C" {
const char* input_control_label(int c);
const char* input_control_key(int c);
int* input_key_binds(void);
int* input_pad_binds(void);
void input_default_keys(void);
void input_default_pad(void);
void input_binding_text(int c, char* buf, size_t n);
void input_bind_key(int c, int sym);
void input_bind_pad(int c, int button);
void input_release_all(void);
void input_set_right_stick_dpad(int on);
int input_right_stick_dpad(void);
void video_set_fullscreen(int on);
void video_set_vsync(int on);
void video_set_resolution(int factor);
void video_set_aniso(int aniso);
int video_option(const char* name, const char* value);
int video_bottom_display(void);
#ifdef MSR_DRM_LEASE
void second_display_probe(void);   // second_display_lease.c: the Bottom screen on the second display row (Linux)
int second_display_offered(void);
#endif
int video_pad_connected(void);
int video_pad_any_held(void);
unsigned video_pad_combo_held(void);
void dsp_set_volume(float volume);
void dsp_set_directsound(int on);
int dsp_take_directsound_new(void);
void main_set_frame_rate(int fps);
void main_set_power_saving(int on);
void main_exit(int code);
void msr_launcher_action(int kind, const char* text);
extern unsigned g_gsp_top_swaps;
}

namespace {

constexpr int Controls = 18;   // input.c's C_COUNT: A ... D-pad right, Circle Pad up ... right
constexpr int Home = 99, CirclePad = 100, CStick = 101;

MSR::Overlay& O() {
    return MSR::GetOverlay();
}

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

MSR::EmulatorSettings emulator, launched;   // now, and as the launcher started msr-native
bool launcher_mode = false;                 // the program is the launcher (launcher.cpp): no game behind the menu
std::mutex upload_lock;                     // video.c holds its queue lock around Init
int capturing = -1;                         // the control waiting for a new key or button
bool capture_armed = false;                 // the pad button that chose it has been released
double capture_until = 0;
// Quick save's or Quick load's gamepad combo (input.c input_combo) waiting for its count to end: whatever is held
// then is the combo (nothing held: it stays as it was). 2026-11-14, the user: "use a 5 second countdown timer and
// whatever combo is pressed when the time is up becomes the command for that".
constexpr int ComboRow = MSR::ControlsSnapshot::ComboRow;
constexpr double ComboCount = 5.0;
int combo_capturing = -1;
double combo_until = 0;

void RefreshControls() {
    MSR::ControlsSnapshot s;
    s.profile = "msr-native";
    char text[128];
    for (int c = 0; c < Controls; ++c) {
        input_binding_text(c, text, sizeof text);
        s.rows.push_back({c, input_control_label(c), text});
    }
    s.rows.push_back({Home, "Home", "Not set"});
    s.rows.push_back({CirclePad, "Circle Pad", "Gamepad left stick (and the arrow keys)"});
    s.rows.push_back({CStick, "C-Stick", "Not set"});
    for (int i = 0; i < COMBO_COUNT; ++i) {
        input_combo_text(i, text, sizeof text);
        s.combos[i] = text;
        s.rows.push_back({ComboRow + i, i == COMBO_SAVE ? "Quick save" : "Quick load",
                          std::string(i == COMBO_SAVE ? "Key F5" : "Key F8") + (text[0] ? std::string(", Gamepad ") + text : "")});
    }
    s.capturing = capturing >= 0 ? capturing : combo_capturing >= 0 ? ComboRow + combo_capturing : -1;
    s.combo_until = combo_until;
    s.controller_connected = video_pad_connected() != 0;
    s.right_stick_option = true;
    s.right_stick_dpad = input_right_stick_dpad() != 0;
    s.menu_layout_option = true;
    s.menu_confirm_right = msr_menu_confirm_right() != 0;
    s.trigger_option = true;
    s.trigger_press = input_trigger_press();
    s.stick_deadzone = input_stick_deadzone();
    O().SetControls(s);
}

void SaveControls() {
    MsrIni::File file(msr_settings_file());
    for (int c = 0; c < Controls; ++c) {
        const std::string key = input_control_key(c);
        file.SetNumber("native_controls", key + "_key", input_key_binds()[c]);
        file.SetNumber("native_controls", key + "_pad", input_pad_binds()[c]);
    }
    file.SetBool("native_controls", "right_stick_dpad", input_right_stick_dpad() != 0);
    file.SetBool("native_controls", "menu_confirm_right", msr_menu_confirm_right() != 0);
    file.SetNumber("native_controls", "trigger_press", input_trigger_press());
    file.SetNumber("native_controls", "stick_deadzone", input_stick_deadzone());
    file.SetNumber("native_controls", "quick_save_combo", input_combo(COMBO_SAVE));
    file.SetNumber("native_controls", "quick_load_combo", input_combo(COMBO_LOAD));
    file.SetBool("native_controls", "triggers_bound", true);   // the triggers are bindings (2.0.3); LoadControls
    if (!file.Save()) std::fprintf(stderr, "msr: could not save the controls\n");
}

void LoadControls() {
    const MsrIni::File file(msr_settings_file());
    input_set_right_stick_dpad(file.Bool("native_controls", "right_stick_dpad", input_right_stick_dpad() != 0));
    msr_set_menu_confirm_right(file.Bool("native_controls", "menu_confirm_right", msr_menu_confirm_right() != 0));
    input_set_trigger_press(static_cast<int>(file.Number("native_controls", "trigger_press", input_trigger_press())));
    input_set_stick_deadzone(static_cast<int>(file.Number("native_controls", "stick_deadzone", input_stick_deadzone())));
    for (int i = 0; i < COMBO_COUNT; ++i) {   // (none saved: Back + LB and Back + RB)
        const char* key = i == COMBO_SAVE ? "quick_save_combo" : "quick_load_combo";
        if (file.Raw("native_controls", key)) {
            input_set_combo(i, static_cast<unsigned>(file.Number("native_controls", key, input_combo(i))));
        }
    }
    for (int c = 0; c < Controls; ++c) {
        const std::string key = input_control_key(c);
        if (file.Raw("native_controls", key + "_key")) {
            input_key_binds()[c] = static_cast<int>(file.Number("native_controls", key + "_key", input_key_binds()[c]));
        }
        if (file.Raw("native_controls", key + "_pad")) {
            input_pad_binds()[c] = static_cast<int>(file.Number("native_controls", key + "_pad", input_pad_binds()[c]));
        }
    }
    // Before 2.0.3 the triggers were always ZL and ZR's, beside any button bound to them (a pad binding of -1, the
    // default, meant the trigger alone): such a file gets the triggers as ZL and ZR's buttons where those have none
    if (!file.Bool("native_controls", "triggers_bound", false)) {
        int* pad = input_pad_binds();
        if (pad[C_ZL] < 0) pad[C_ZL] = PAD_TRIGGER_LEFT;
        if (pad[C_ZR] < 0) pad[C_ZR] = PAD_TRIGGER_RIGHT;
    }
}

/// The Mods and Textures tabs' lists, from the folders and settings.ini. Any thread: it only reads.
MSR::ModsSnapshot ScanMods() {
    MSR::ModsSnapshot s;
    for (const auto& mod : NativeMods::GameMods()) s.mods.push_back({mod.name, NativeMods::Describe(mod), mod.enabled});
    s.mod_folder = NativeMods::GameModFolder();
    for (const auto& pack : NativeMods::TexturePacks()) s.packs.push_back({pack.name, NativeMods::Describe(pack), pack.enabled});
    s.folder = NativeMods::TexturePackFolder();
    s.preload = true;   // msr-native reads every pack's file list at start and loads the images as they are used
    s.texture_options = false;
    // #64: as the game draws them, on its workers (textures.cpp); from the menu at once, and at the next start
    s.dump = MsrIni::File(msr_settings_file()).Bool("native", "dump_textures", false);
#ifndef MSR_HAVE_PNG
    s.dump_option = false;
#endif
    s.dumped = msr_textures_dumped();
    s.dump_folder = NativeMods::TextureDumpFolder();
    s.restart_needed = !launcher_mode && NativeMods::Pending() != NativeMods::Booted();
    return s;
}

std::atomic<unsigned> mods_generation{0};   // raised by each RefreshMods: a background scan begun before it is stale

void RefreshMods() {
    ++mods_generation;
    O().SetMods(ScanMods());
}

/// While the Mods or Textures tab shows, their folders are scanned again about once a second (native/README.md), so a
/// pack or mod copied in with the menu open appears. The scan walks every file of every pack (thousands for a large
/// one): a thread of its own. A scan begun before a change in the menu is dropped, so the change never flicks back.
/// Allocated once and never freed: its thread is joined in msr_overlay_shutdown, and no static destructor touches
/// its condition variable (the launcher leaves through exit()).
struct ModsScanner {
    std::mutex lock;
    std::condition_variable wake;
    std::thread thread;
    bool wanted = false, quit = false, ready = false;
    unsigned wanted_generation = 0, generation = 0;   // mods_generation when the waiting scan / the result was asked
    MSR::ModsSnapshot result;
    double next = 0;   // render thread: when the next scan is due

    void Run() {
        k_background_thread();
        std::unique_lock guard{lock};
        for (;;) {
            wake.wait(guard, [this] { return wanted || quit; });
            if (quit) return;
            wanted = false;
            const unsigned asked = wanted_generation;
            guard.unlock();
            MSR::ModsSnapshot found = ScanMods();
            guard.lock();
            result = std::move(found);
            generation = asked;
            ready = true;
        }
    }
};

ModsScanner& Scanner() {
    static ModsScanner* scanner = new ModsScanner;
    return *scanner;
}

/// Each frame, after the menu's actions: a finished scan shown, and the next one asked for while the tabs show.
void PollModsScan() {
    ModsScanner& sc = Scanner();
    MSR::ModsSnapshot found;
    bool fresh = false;
    {
        std::scoped_lock guard{sc.lock};
        if (sc.ready) {
            sc.ready = false;
            fresh = sc.generation == mods_generation;
            if (fresh) found = std::move(sc.result);
        }
    }
    if (fresh) O().SetMods(found);
    if (!O().ModsTabShown()) {
        sc.next = 0;   // scanned at once when the tab shows again
        return;
    }
    const double now = Now();
    if (now < sc.next) return;
    sc.next = now + 1.0;
    std::scoped_lock guard{sc.lock};
    if (sc.quit) return;
    if (!sc.thread.joinable()) sc.thread = std::thread([&sc] { sc.Run(); });
    sc.wanted = true;
    sc.wanted_generation = mods_generation;
    sc.wake.notify_one();
}

void StopModsScan() {
    ModsScanner& sc = Scanner();
    {
        std::scoped_lock guard{sc.lock};
        sc.quit = true;
    }
    sc.wake.notify_one();
    if (sc.thread.joinable()) sc.thread.join();
}

/// The graphics API in settings.ini ([native] renderer, as --renderer takes it): 0 auto, 1 vulkan, 2 opengl
int Renderer(const MsrIni::File& file) {
    const std::string r = file.String("native", "renderer", "auto");
    return r == "vulkan" ? 1 : r == "opengl" ? 2 : 0;
}
const char* RendererName(int renderer) {
    return renderer == 1 ? "vulkan" : renderer == 2 ? "opengl" : "auto";
}

/// What the overlay changed, applied, and kept for the launcher where it differs from what the launcher gave. In the
/// launcher they are only kept (they are the game's: its window stays as it is) and written whatever they are.
void ApplyEmulator(const MSR::EmulatorSettings& e) {
    if (launcher_mode) {
        emulator = e;
        MsrIni::File file(msr_settings_file());
        file.SetBool("native", "fullscreen", e.fullscreen);
        file.SetNumber("native", "resolution", e.resolution);
        file.SetBool("native", "vsync", e.vsync);
        file.SetNumber("native", "volume", e.volume);
        file.SetNumber("native", "aniso", e.aniso);
        file.SetString("native", "filter", e.fsr ? "fsr" : "linear");
        file.SetBool("native", "power_saving", e.power_saving);
        file.SetNumber("native", "texture_detail", e.texture_detail);
        if (e.bottom_display_option) file.SetBool("native", "bottom_display", e.bottom_display);
        if (e.renderer_option) file.SetString("native", "renderer", RendererName(e.renderer));
        if (!file.Save()) std::fprintf(stderr, "msr: could not save the display settings\n");
        return;
    }
    if (e.fullscreen != emulator.fullscreen) video_set_fullscreen(e.fullscreen);
    if (e.resolution != emulator.resolution) video_set_resolution(e.resolution);
    if (e.vsync != emulator.vsync) video_set_vsync(e.vsync);
    if (e.volume != emulator.volume) dsp_set_volume(static_cast<float>(e.volume) / 100.f);
    if (e.aniso != emulator.aniso) video_set_aniso(e.aniso);
    if (e.fsr != emulator.fsr) video_option("filter", e.fsr ? "fsr" : "linear");
    if (e.power_saving != emulator.power_saving) main_set_power_saving(e.power_saving);
    if (e.bottom_display != emulator.bottom_display) video_option("bottom_display", e.bottom_display ? "on" : "off");
    emulator = e;
    MsrIni::File file(msr_settings_file());
    if (emulator.fullscreen != launched.fullscreen) file.SetBool("native", "fullscreen", emulator.fullscreen);
    if (emulator.resolution != launched.resolution) file.SetNumber("native", "resolution", emulator.resolution);
    if (emulator.vsync != launched.vsync) file.SetBool("native", "vsync", emulator.vsync);
    if (emulator.volume != launched.volume) file.SetNumber("native", "volume", emulator.volume);
    if (emulator.aniso != launched.aniso) file.SetNumber("native", "aniso", emulator.aniso);
    if (emulator.fsr != launched.fsr) file.SetString("native", "filter", emulator.fsr ? "fsr" : "linear");
    if (emulator.power_saving != launched.power_saving) file.SetBool("native", "power_saving", emulator.power_saving);
    // (as it is now, not only when it differs from the start: back to that value, the file kept the other one)
    if (emulator.bottom_display_option) file.SetBool("native", "bottom_display", emulator.bottom_display);
    if (emulator.texture_detail != launched.texture_detail) file.SetNumber("native", "texture_detail", emulator.texture_detail);
    if (emulator.renderer != launched.renderer) file.SetString("native", "renderer", RendererName(emulator.renderer));
    if (!file.Save()) std::fprintf(stderr, "msr: could not save the display settings\n");
}

ImGuiKey KeyOf(SDL_Keycode k) {
    if (k >= SDLK_A && k <= SDLK_Z) return static_cast<ImGuiKey>(ImGuiKey_A + (k - SDLK_A));
    if (k >= SDLK_0 && k <= SDLK_9) return static_cast<ImGuiKey>(ImGuiKey_0 + (k - SDLK_0));
    if (k >= SDLK_F1 && k <= SDLK_F12) return static_cast<ImGuiKey>(ImGuiKey_F1 + (k - SDLK_F1));
    switch (k) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_INSERT: return ImGuiKey_Insert;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey PadKeyOf(int button) {
    // SDL names the face buttons by position (A = bottom; video.c asks it to for Nintendo pads too), as ImGui does.
    // overlay.cpp has ImGui choose with the right face button (ConfigNavSwapGamepadButtons, the game's layout): the
    // pad's choosing button (glyphs.cpp msr_pad_choose: the bottom one, the right one on a Nintendo pad) is given as it.
    // Its back button (msr_pad_back) is given as the bottom one, ImGui's back; the other face buttons choose and go
    // back nowhere (the Nintendo menu layout can put the game's A and B on any two).
    const int choose = msr_pad_choose(), back = msr_pad_back();
    if (button == choose) return ImGuiKey_GamepadFaceRight;
    if (button == back) return ImGuiKey_GamepadFaceDown;
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH:
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_None;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return ImGuiKey_GamepadL3;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return ImGuiKey_GamepadR3;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    default: return ImGuiKey_None;
    }
}

void Modifiers(Uint16 mod) {
    O().Key(ImGuiMod_Ctrl, (mod & SDL_KMOD_CTRL) != 0);
    O().Key(ImGuiMod_Shift, (mod & SDL_KMOD_SHIFT) != 0);
    O().Key(ImGuiMod_Alt, (mod & SDL_KMOD_ALT) != 0);
}

/// The texture pack size in settings.ini: 1, 2 or 4 (textures.cpp takes it the same way)
int TextureDetail(const MsrIni::File& file) {
    const int detail = static_cast<int>(file.Number("native", "texture_detail", 1));
    return detail >= 4 ? 4 : detail >= 2 ? 2 : 1;
}

} // namespace

extern "C" void msr_overlay_launcher(int on) {
    launcher_mode = on != 0;
}
#ifdef __SWITCH__
/// The launcher done, the game next in the same program (main.c): the menu is the game's, and closed.
extern "C" void msr_overlay_launcher_done(void) {
    launcher_mode = false;
    O().SetLauncher({});
    O().SetVisible(false);
}
#endif

/// The launcher, after the game ended: what its menu changed (settings.ini).
extern "C" void msr_overlay_reload(void) {
    msr_settings_load(msr_settings_file());
    MsrIni::File file(msr_settings_file());
    emulator.fullscreen = file.Bool("native", "fullscreen", emulator.fullscreen);
    emulator.resolution = static_cast<int>(file.Number("native", "resolution", emulator.resolution));
    emulator.vsync = file.Bool("native", "vsync", emulator.vsync);
    emulator.volume = static_cast<int>(file.Number("native", "volume", emulator.volume));
    emulator.aniso = MSR::AnisoChoice(static_cast<int>(file.Number("native", "aniso", emulator.aniso)));
    emulator.fsr = file.String("native", "filter", emulator.fsr ? "fsr" : "linear") != "linear";
    emulator.power_saving = file.Bool("native", "power_saving", emulator.power_saving);
    emulator.bottom_display = file.Bool("native", "bottom_display", emulator.bottom_display);
    emulator.texture_detail = emulator.texture_detail_running = TextureDetail(file);
    emulator.renderer = emulator.renderer_running = Renderer(file);
    O().SetEmulatorSettings(emulator);
    LoadControls();
    RefreshControls();
    RefreshMods();
}

/// A Steam Deck (LCD: Jupiter, OLED: Galileo), by its firmware's names: the Display tab offers its preset
static bool SteamDeck() {
#ifdef __linux__
    const auto read = [](const char* path) {
        std::string s;
        if (FILE* f = std::fopen(path, "rb")) {
            char buf[64];
            const std::size_t n = std::fread(buf, 1, sizeof buf, f);
            std::fclose(f);
            s.assign(buf, n);
        }
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        return s;
    };
    const std::string vendor = read("/sys/devices/virtual/dmi/id/board_vendor"), product = read("/sys/devices/virtual/dmi/id/product_name");
    return vendor == "Valve" && (product == "Jupiter" || product == "Galileo");
#else
    return false;
#endif
}

#ifdef __ANDROID__
// The app goes to the background: what was changed in the menu is written now. A phone's player leaves the app and swipes
// it away, which ends the process without a word, and the launcher wrote its settings only at Play and Quit (2026-12-12:
// a switch turned on there was off again at the next start). A watch, since SDL holds this thread from the event on.
extern "C" int msr_launcher_moving(void);   // launcher.cpp: the user folder went to another place, with the settings
static bool SDLCALL SaveInBackground(void*, SDL_Event* e) {
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND && O().Visible() && !msr_launcher_moving()) msr_settings_save();
    return true;
}
#endif

extern "C" SDL_Window* video_window(void);   // video.c

extern "C" void msr_overlay_start(int fullscreen, int resolution, int vsync, int volume, int aniso, int fsr,
                                  int power_saving) {
#ifdef __ANDROID__
    SDL_AddEventWatch(SaveInBackground, nullptr);
#endif
    launched.fullscreen = fullscreen != 0;
    launched.resolution = resolution;
    launched.vsync = vsync != 0;
    launched.volume = volume;
    launched.aniso = MSR::AnisoChoice(aniso);
    launched.aniso_option = true;
    launched.fsr = fsr != 0;
    launched.power_saving = power_saving != 0;
    launched.performance_options = true;
    // read from settings.ini by textures.cpp as the packs start, in the game; the launcher's is the same file
    launched.texture_detail = launched.texture_detail_running = TextureDetail(MsrIni::File(msr_settings_file()));
    dsp_set_directsound(MsrIni::File(msr_settings_file()).Bool("native", "audio_directsound", false));   // (dsp.c: audio_watch)
    // the launcher gives the game --renderer as settings.ini has it, and takes it for its own window
    launched.renderer = launched.renderer_running = Renderer(MsrIni::File(msr_settings_file()));
#ifdef MSR_OPENGL
    launched.renderer_option = true;
#endif
#ifdef __ANDROID__
    // the Bottom screen on the second display row, where there is one (a dual-screen handheld's lower screen)
    launched.bottom_display_option = msr_android_bottom_available() != 0;
    launched.bottom_display = MsrIni::File(msr_settings_file()).Bool("native", "bottom_display", false);
#elif defined(MSR_DRM_LEASE)
    // Linux: the same row, where the compositor offers a panel to lease (second_display_lease.c asks on a thread of its
    // own; the row comes with its answer, msr_overlay_frame) or the setting is on (so it can be turned off there). The
    // game leases the panel as it starts: in the game the row applies from the next start.
    launched.bottom_display = MsrIni::File(msr_settings_file()).Bool("native", "bottom_display", false);
    if (launcher_mode || !video_bottom_display()) second_display_probe();   // (a game leasing it: not asked)
    launched.bottom_display_option = launched.bottom_display || second_display_offered();
    if (!launcher_mode) launched.bottom_display_running = video_bottom_display() ? 1 : 0;
#endif
    launched.max_resolution = 10;
    launched.quick_saves = true;
    launched.bloom_option = true;
    launched.stereo_option = true;
    launched.ultrawide_option = true;
    launched.deck_preset = SteamDeck();
    emulator = launched;
    O().SetEmulatorSettings(emulator);
    LoadControls();
    RefreshControls();
    RefreshMods();
    if (!launcher_mode) O().ShowStartupHint();
}

extern "C" void msr_overlay_vk_init(VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family,
                                    VkQueue queue, VkFormat format, uint32_t images, VkRenderPass render_pass) {
    MSR::OverlayHook::VulkanContext c{};
    c.api_version = render_pass ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;   /* the 1.1 mode: a render pass, not dynamic rendering */
    c.instance = instance;
    c.physical_device = physical;
    c.device = device;
    c.queue_family = family;
    c.queue = queue;
    c.render_pass = render_pass;
    c.image_count = images;
    c.get_instance_proc_addr = vkGetInstanceProcAddr;
    c.queue_mutex = &upload_lock;
    c.color_format = format;
    O().Init(c);
    launched.renderer_active = emulator.renderer_active = 1;
    O().SetEmulatorSettings(emulator);
}

extern "C" void msr_overlay_draw(VkCommandBuffer command, uint32_t width, uint32_t height) {
    O().Draw(command, width, height);
}

#ifdef MSR_OPENGL
extern "C" void msr_overlay_gl_init(void) {
    MSR_GL_HOLD();
    O().InitOpenGL();
    launched.renderer_active = emulator.renderer_active = 2;
    O().SetEmulatorSettings(emulator);
}

extern "C" void msr_overlay_gl_draw(uint32_t width, uint32_t height) {
    MSR_GL_HOLD();
    O().DrawOpenGL(width, height);
}
#endif

extern "C" void msr_overlay_shutdown(void) {
    StopModsScan();
    O().Shutdown();
}

extern "C" int msr_overlay_visible(void) {
    return O().Visible();
}

extern "C" int msr_overlay_capturing(void) {
    return capturing >= 0 || combo_capturing >= 0;
}

extern "C" int msr_overlay_launcher_mode(void) {
    return launcher_mode;
}

extern "C" int msr_overlay_typing(void) {
    return O().Typing();
}

extern "C" void msr_overlay_toggle(void) {
    if (!O().Visible()) {
        input_release_all();
        RefreshControls();   // a pad may have come or gone
    }
    O().Toggle();
}

/// video.c, once it knows the display: whether HDR can be turned on, the display's peak and Windows' SDR white (nits).
extern "C" void msr_overlay_hdr(int option, float peak, float paper) {
    launched.hdr_option = emulator.hdr_option = option;
    launched.display_peak = emulator.display_peak = peak;
    launched.display_paper = emulator.display_paper = paper;
    O().SetEmulatorSettings(emulator);
}

extern "C" void msr_overlay_fullscreen(int on) {   // F11 or Alt+Enter
    emulator.fullscreen = on != 0;
    O().SetEmulatorSettings(emulator);
}

/// The bottom screen's panel this frame (x, y, w, h in drawable pixels), or NULL when there is none: the control hints
/// go beside it.
extern "C" void msr_overlay_panel(const float* panel) {
    namespace P = MSR::Presentation;
    P::panel_x0 = panel ? static_cast<int>(panel[0]) : 0;
    P::panel_y0 = panel ? static_cast<int>(panel[1]) : 0;
    P::panel_x1 = panel ? static_cast<int>(panel[0] + panel[2]) : 0;
    P::panel_y1 = panel ? static_cast<int>(panel[1] + panel[3]) : 0;
}

/// An SDL event: 1 when the overlay took it (any input while it shows, or a key or button for a binding).
/// sx, sy: drawable pixels per window coordinate.
extern "C" int msr_overlay_event(const SDL_Event* e, float sx, float sy) {
    if (combo_capturing >= 0) {   // the pad's buttons are held for the combo, not the menu; Escape gives up
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat && e->key.key == SDLK_ESCAPE) {
            combo_capturing = -1;
            RefreshControls();
            return 1;
        }
        if (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP || e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
            e->type == SDL_EVENT_GAMEPAD_BUTTON_UP || e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
            return 1;
        }
    }
    if (capturing >= 0) {
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
            if (e->key.key != SDLK_ESCAPE) {
                input_bind_key(capturing, e->key.key);
                SaveControls();
            }
            capturing = -1;
            RefreshControls();
            return 1;
        }
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && capture_armed) {
            input_bind_pad(capturing, e->gbutton.button);
            SaveControls();
            capturing = -1;
            RefreshControls();
            return 1;
        }
        // a trigger pulled past the press point: bound as a button (#35)
        if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && capture_armed &&
            (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
            e->gaxis.value > input_trigger_press() * 32767 / 100) {
            input_bind_pad(capturing, e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ? PAD_TRIGGER_RIGHT : PAD_TRIGGER_LEFT);
            SaveControls();
            capturing = -1;
            RefreshControls();
            return 1;
        }
        if (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP || e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
            e->type == SDL_EVENT_GAMEPAD_BUTTON_UP || e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
            return 1;
        }
    }
    const bool visible = O().Visible();
    static const bool trace = std::getenv("PWR_INPUT_TRACE") != nullptr;
    if (trace && (e->type == SDL_EVENT_MOUSE_MOTION || e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP)) {
        std::fprintf(stderr, "overlay: mouse event %#x at %.0f,%.0f (visible %d)\n", e->type,
                     e->type == SDL_EVENT_MOUSE_MOTION ? e->motion.x : e->button.x,
                     e->type == SDL_EVENT_MOUSE_MOTION ? e->motion.y : e->button.y, visible);
    }
    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION:
        O().PointerIsTouch(e->motion.which == SDL_TOUCH_MOUSEID);
        O().MousePosition(static_cast<float>(e->motion.x) * sx, static_cast<float>(e->motion.y) * sy);
        return visible;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!visible) return 0;
        O().PointerIsTouch(e->button.which == SDL_TOUCH_MOUSEID);
        O().MousePosition(static_cast<float>(e->button.x) * sx, static_cast<float>(e->button.y) * sy);
        const int button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1
                         : e->button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
        if (button >= 0) O().MouseButton(button, e->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        return 1;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!visible) return 0;
        O().MouseWheel(e->wheel.y);
        return 1;
    case SDL_EVENT_TEXT_INPUT:   // what a key typed, for the text fields (the launcher's game file, its REPORT tab)
        if (!visible) return 0;
        O().Text(e->text.text);
        return 1;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        if (!visible) return 0;
        if (e->key.repeat) return 1;   // ImGui repeats held keys itself
        Modifiers(e->key.mod);
        if (const ImGuiKey key = KeyOf(e->key.key); key != ImGuiKey_None) O().Key(key, e->type == SDL_EVENT_KEY_DOWN);
        return 1;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (!visible) return 0;
        if (visible) O().PointerIsTouch(false);
        if (const ImGuiKey key = PadKeyOf(e->gbutton.button); key != ImGuiKey_None) {
            O().Key(key, e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        }
        return 1;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!visible) return 0;
        const float v = static_cast<float>(e->gaxis.value) / 32767.f;
        const auto axis = [](ImGuiKey negative, ImGuiKey positive, float value) {
            const float dead = .2f;
            O().Analog(negative, value < -dead, value < -dead ? -value : 0.f);
            O().Analog(positive, value > dead, value > dead ? value : 0.f);
        };
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: axis(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, v); break;
        case SDL_GAMEPAD_AXIS_LEFTY: axis(ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown, v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: axis(ImGuiKey_GamepadRStickLeft, ImGuiKey_GamepadRStickRight, v); break;
        case SDL_GAMEPAD_AXIS_RIGHTY: axis(ImGuiKey_GamepadRStickUp, ImGuiKey_GamepadRStickDown, v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: O().Analog(ImGuiKey_GamepadL2, v > .5f, v); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: O().Analog(ImGuiKey_GamepadR2, v > .5f, v); break;
        }
        return 1;
    }
    default:
        return 0;
    }
}

/// Each presented frame, before drawing: the game's frame count (the FPS counter) and the overlay's actions.
extern "C" void msr_overlay_frame(void) {
    if (dsp_take_directsound_new()) {   // the sound output fell behind in this session: the next one starts with the other
        MsrIni::File file(msr_settings_file());
        file.SetBool("native", "audio_directsound", true);
        if (!file.Save()) std::fprintf(stderr, "msr: could not save the sound output\n");
    }
    using Kind = MSR::OverlayAction::Kind;
    MSR::FrameRate::game_frames.store(g_gsp_top_swaps, std::memory_order_relaxed);
    if (!launcher_mode) msr_report_tick();   // the REPORT tab's state, as its worker left it (launcher.cpp)
#ifdef MSR_DRM_LEASE
    // Linux: the compositor's answer (msr_overlay_start): a panel offered brings the Bottom screen on the second display row
    if (!emulator.bottom_display_option && second_display_offered()) {
        launched.bottom_display_option = emulator.bottom_display_option = true;
        O().SetEmulatorSettings(emulator);
    }
#endif
    {   // typed text, and a phone's on-screen keyboard, while a text field is typed in (the game file, the REPORT tab's):
        // SDL sends neither unless asked
        static bool keyboard = false;
        if (const bool typing = O().Typing(); typing != keyboard) {
            keyboard = typing;
            if (typing ? !SDL_StartTextInput(video_window()) : !SDL_StopTextInput(video_window()))
                std::fprintf(stderr, "overlay: typed text %s: %s\n", typing ? "on" : "off", SDL_GetError());
            else if (std::getenv("PWR_INPUT_TRACE"))
                std::fprintf(stderr, "overlay: typed text %s (SDL: %d)\n", typing ? "on" : "off", SDL_TextInputActive(video_window()));
        }
    }
    if (capturing >= 0) {
        if (!capture_armed && !video_pad_any_held()) capture_armed = true;
        if (Now() > capture_until) {
            capturing = -1;
            RefreshControls();
        }
    }
    if (combo_capturing >= 0 && Now() >= combo_until) {   // the count is up: what is held now
        // Two buttons or more: one alone would stop doing its own job in play (Back alone would no longer open these
        // settings from the pad)
        const unsigned held = video_pad_combo_held();
        const bool taken = (held & (held - 1)) != 0;
        if (taken) {
            input_set_combo(combo_capturing, held);
            SaveControls();
        }
        char text[96];
        input_combo_text(combo_capturing, text, sizeof text);
        std::fprintf(stderr, "msr: %s combo %s%s\n", combo_capturing == COMBO_SAVE ? "quick save" : "quick load",
                     taken ? "set to " : "unchanged (not two buttons or more): ", text[0] ? text : "none");
        combo_capturing = -1;
        RefreshControls();
    }
    for (const auto& action : O().TakeActions()) {
        switch (action.kind) {
        case Kind::Emulator:
            ApplyEmulator(action.emulator);
            break;
        case Kind::Player:
            msr_settings_save();
            break;
        case Kind::Layout:
            break;   // the compositor reads the presentation settings each frame
        case Kind::FrameRate:
            // In the launcher there is no game: its memory is not set up (rt_mem_init), and rewriting its code there
            // crashed (#28). The rate is saved with the settings, and the game applies it when it starts (main.c).
            if (!launcher_mode) main_set_frame_rate(O().GetPlayerSettings().AsPlayed().frame_rate);
            break;
        case Kind::QuickSave:
            msr_state_quick_save();   // state.c
            break;
        case Kind::QuickLoad:
            msr_state_quick_load();
            break;
        case Kind::PreloadTextures:
            break;   // msr-native always preloads (the overlay shows it unavailable)
        case Kind::DumpTextures: {
            MsrIni::File file(msr_settings_file());
            file.SetBool("native", "dump_textures", action.value != 0);
            if (!file.Save()) std::fprintf(stderr, "msr: could not save the texture dumping setting\n");
            if (!launcher_mode) msr_textures_set_dump(action.value);   // (the launcher's: when the game starts)
            RefreshMods();
            break;
        }
        case Kind::DumpFolder: {
            const std::string folder = NativeMods::TextureDumpFolder();
            std::error_code e;
            std::filesystem::create_directories(std::u8string(reinterpret_cast<const char8_t*>(folder.c_str())), e);
            NativeMods::OpenFolder(folder);
            break;
        }
        case Kind::Restart:
            msr_settings_save();
            main_exit(MSR_EXIT_RESTART);
            break;
        case Kind::QuitToLauncher:   // (shown only in a game started without the launcher: launcher.cpp opens it)
            if (launcher_mode) break;
            msr_settings_save();
            main_exit(MSR_EXIT_LAUNCHER);
            break;
        case Kind::LauncherPlay:
        case Kind::LauncherBuild:
        case Kind::LauncherBuildAndroid:
        case Kind::LauncherCancel:
        case Kind::LauncherBrowse:
        case Kind::LauncherGame:
        case Kind::LauncherFolder:
        case Kind::LauncherUpdate:
        case Kind::LauncherUpdatePage:
        case Kind::LauncherImportSaves:
        case Kind::LauncherImportConfirm:
        case Kind::LauncherImportCancel:
        case Kind::LauncherSavesFolder:
        case Kind::LauncherGpuDriver:
        case Kind::LauncherGpuDriverInstall:
        case Kind::LauncherGpuDriverRemove:
        case Kind::LauncherDiscord:
        case Kind::LauncherSupport:
        case Kind::LauncherReportLogs:
        case Kind::LauncherReportSend:
        case Kind::LauncherReportCancel:
        case Kind::LauncherReportCodePage:
        case Kind::LauncherReportCopyCode:
        case Kind::LauncherReportOpenIssue:
        case Kind::LauncherReportNew:
        case Kind::LauncherReportLogsFolder:
        case Kind::LauncherReportWebForm:
        case Kind::LauncherPlaceMove:
        case Kind::LauncherPlaceConfirm:
        case Kind::LauncherPlaceCancel:
        case Kind::LauncherSyncKeep:
        case Kind::LauncherSyncUseServer:
        case Kind::LauncherSyncRetry:
        case Kind::CoopHost:
        case Kind::CoopJoin:
        case Kind::CoopStop:
        case Kind::CoopCopyCode:
        case Kind::CoopOpenToAnyone:
        case Kind::CoopName:
        case Kind::CoopBrowse:
        case Kind::CoopJoinAny:
            msr_launcher_action(static_cast<int>(action.kind), action.text.c_str());
            break;
        case Kind::Quit:
            if (launcher_mode) {
                msr_launcher_action(static_cast<int>(action.kind), nullptr);
                break;
            }
            msr_settings_save();
            main_exit(0);
            break;
        case Kind::Bind:
            if (action.value >= 0 && action.value < Controls) {
                capturing = action.value;
                capture_armed = false;
                capture_until = Now() + 8.0;
                combo_capturing = -1;
            } else if (action.value >= ComboRow && action.value < ComboRow + COMBO_COUNT) {
                combo_capturing = action.value - ComboRow;
                combo_until = Now() + ComboCount;
                capturing = -1;
            }
            RefreshControls();
            break;
        case Kind::CancelBind:
            capturing = -1;
            combo_capturing = -1;
            RefreshControls();
            break;
        case Kind::GamepadLayout:
            input_default_pad();
            SaveControls();
            RefreshControls();
            break;
        case Kind::KeyboardLayout:
            input_default_keys();
            SaveControls();
            RefreshControls();
            break;
        case Kind::RightStickDpad:
            input_set_right_stick_dpad(action.value);
            SaveControls();
            RefreshControls();
            break;
        case Kind::MenuConfirmRight:
            msr_set_menu_confirm_right(action.value);
            SaveControls();
            RefreshControls();
            break;
        case Kind::TriggerPress:
            input_set_trigger_press(action.value);
            SaveControls();
            RefreshControls();
            break;
        case Kind::StickDeadzone:
            input_set_stick_deadzone(action.value);
            SaveControls();
            RefreshControls();
            break;
        case Kind::GameMod:
        case Kind::GameModUp:
        case Kind::GameModDown: {
            const auto mods = NativeMods::GameMods();
            if (action.value >= 0 && action.value < static_cast<int>(mods.size())) {
                const auto& mod = mods[static_cast<std::size_t>(action.value)];
                if (action.kind == Kind::GameMod) NativeMods::SetModEnabled(mod.name, !mod.enabled);
                else NativeMods::MoveMod(mod.name, action.kind == Kind::GameModUp ? -1 : 1);
            }
            RefreshMods();
            break;
        }
        case Kind::GameModsFolder:
            NativeMods::OpenFolder(NativeMods::GameModFolder());
            break;
        case Kind::TexturePack:
        case Kind::TexturePackUp:
        case Kind::TexturePackDown: {
            const auto packs = NativeMods::TexturePacks();
            if (action.value >= 0 && action.value < static_cast<int>(packs.size())) {
                const auto& pack = packs[static_cast<std::size_t>(action.value)];
                if (action.kind == Kind::TexturePack) NativeMods::SetPackEnabled(pack.name, !pack.enabled);
                else NativeMods::MovePack(pack.name, action.kind == Kind::TexturePackUp ? -1 : 1);
            }
            RefreshMods();
            break;
        }
        case Kind::ModsFolder:
            NativeMods::OpenFolder(NativeMods::TexturePackFolder());
            break;
        }
    }
    PollModsScan();
}
