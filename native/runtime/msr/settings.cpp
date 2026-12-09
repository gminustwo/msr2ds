// The player's settings for msr-native: the emulator-based build's PlayerSettings (src/msr/overlay.h) in the same file
// and keys (user/msr/settings.ini [General], written by the launcher and the overlay), held by the same overlay
// (overlay_host.cpp) and published to the same shared state (src/msr/presentation.h, cheats.h, frame_rate.h).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "dump.h"
#include "ini.h"
#include "log.h"
#include "msr.h"
#include "msr/cheats.h"
#include "msr/frame_rate.h"
#include "msr/overlay.h"
#include "msr/presentation.h"

namespace MSR {

void PlayerSettings::Load(const std::string& path) {
    const MsrIni::File file(path);
    const auto flag = [&](const char* key, bool& value) { value = file.Bool("General", key, value); };
    const auto number = [&](const char* key, float& value) {
        value = static_cast<float>(file.Number("General", key, value));
    };
    flag("widescreen", widescreen);
    flag("ultrawide", ultrawide);
    ultrawide = ultrawide && widescreen;   // it widens the 16:9 view: never on without it (the Display tab keeps to that)
    flag("fill_16_10", fill_16_10);
    fill_16_10 = fill_16_10 && widescreen;   // the same: it keeps 16:9's width
    flag("aspect_4_3", aspect_4_3);
    number("camera_zoom", camera_zoom);
    camera_zoom = std::clamp(camera_zoom, CameraZoomMin, CameraZoomMax);
    flag("wide_culling", wide_culling);
    number("hud_scale", hud_scale);
    number("hud_opacity", hud_opacity);
    flag("show_minimap", show_minimap);
    {   // (an int: the menu's choice)
        float t = static_cast<float>(touch_controls);
        number("touch_controls", t);
        touch_controls = std::clamp(static_cast<int>(t), 0, 2);
    }
    number("minimap_size", minimap_size);
    number("minimap_opacity", minimap_opacity);
    number("minimap_brightness", minimap_brightness);
    flag("show_counters", show_counters);
    flag("show_abilities", show_abilities);
    flag("hud_within_16_9", hud_within_16_9);
    number("panel_scale", panel_scale);
    flag("fit_pause", fit_pause);
    number("menu_backdrop", menu_backdrop);
    flag("control_hints", control_hints);
    number("menu_scale", menu_scale);
    flag("show_fps", show_fps);
    frame_rate = static_cast<int>(file.Number("General", "frame_rate", frame_rate));
    if (std::find(FrameRate::Choices.begin(), FrameRate::Choices.end(), frame_rate) == FrameRate::Choices.end()) {
        frame_rate = 60;
    }
    number("bloom", bloom);
    bloom = std::clamp(bloom, 0.f, 1.f);
    flag("hdr", hdr);
    number("hdr_peak", hdr_peak);
    number("hdr_paper", hdr_paper);
    flag("fxaa", fxaa);
    flag("smooth_packs", smooth_packs);
    flag("sharp_ui", sharp_ui);
    number("brightness", brightness);
    number("contrast", contrast);
    number("saturation", saturation);
    brightness = std::clamp(brightness, .5f, 1.5f);
    contrast = std::clamp(contrast, .5f, 1.5f);
    saturation = std::clamp(saturation, .5f, 1.5f);
    stereo = std::clamp(static_cast<int>(file.Number("General", "stereo", stereo)), 0, static_cast<int>(StereoNames.size()) - 1);
    number("stereo_depth", stereo_depth);
    stereo_depth = std::clamp(stereo_depth, StereoDepthMin, 1.f);
    flag("stereo_swap", stereo_swap);
    flag("unlock_galleries", unlock_galleries);
    flag("unlock_fusion_mode", unlock_fusion_mode);
    flag("unlock_hard_mode", unlock_hard_mode);
    flag("fusion_suit", fusion_suit);
    flag("infinite_energy", infinite_energy);
    flag("infinite_missiles", infinite_missiles);
    flag("infinite_aeion", infinite_aeion);
    damage_taken = Cheats::DamageChoice(Cheats::DamageTakenChoices,
                                        static_cast<int>(file.Number("General", "damage_taken", damage_taken)));
    damage_dealt = Cheats::DamageChoice(Cheats::DamageDealtChoices,
                                        static_cast<int>(file.Number("General", "damage_dealt", damage_dealt)));
    language = static_cast<int>(file.Number("General", "language", language));
    if (std::none_of(Languages.begin(), Languages.end(), [&](const Language& l) { return l.value == language; })) {
        language = 1;   // English
    }
    flag("discord_presence", discord_presence);
    flag("randovania_lan", randovania_lan);
    flag("original_3ds", original_3ds);
    flag("skip_launcher", skip_launcher);
    flag("custom_video", custom_video);
    custom_resolution =std::clamp(static_cast<int>(file.Number("General", "custom_resolution", custom_resolution)), 0, 10);
    custom_aniso = AnisoChoice(static_cast<int>(file.Number("General", "custom_aniso", custom_aniso)));
    flag("custom_fsr", custom_fsr);
    flag("custom_wide_culling", custom_wide_culling);
    flag("custom_power_saving", custom_power_saving);
    custom_frame_rate = static_cast<int>(file.Number("General", "custom_frame_rate", custom_frame_rate));
    if (std::find(FrameRate::Choices.begin(), FrameRate::Choices.end(), custom_frame_rate) == FrameRate::Choices.end()) {
        custom_frame_rate = 60;
    }
}

void PlayerSettings::Save(const std::string& path) const {
    MsrIni::File file(path);
    const auto flag = [&](const char* key, bool value) { file.SetBool("General", key, value); };
    const auto number = [&](const char* key, double value) { file.SetNumber("General", key, value); };
    flag("widescreen", widescreen);
    flag("ultrawide", ultrawide);
    flag("fill_16_10", fill_16_10);
    flag("aspect_4_3", aspect_4_3);
    number("camera_zoom", camera_zoom);
    flag("wide_culling", wide_culling);
    number("hud_scale", hud_scale);
    number("hud_opacity", hud_opacity);
    flag("show_minimap", show_minimap);
    number("touch_controls", touch_controls);
    number("minimap_size", minimap_size);
    number("minimap_opacity", minimap_opacity);
    number("minimap_brightness", minimap_brightness);
    flag("show_counters", show_counters);
    flag("show_abilities", show_abilities);
    flag("hud_within_16_9", hud_within_16_9);
    number("panel_scale", panel_scale);
    flag("fit_pause", fit_pause);
    number("menu_backdrop", menu_backdrop);
    flag("control_hints", control_hints);
    number("menu_scale", menu_scale);
    flag("show_fps", show_fps);
    number("frame_rate", frame_rate);
    number("bloom", bloom);
    flag("hdr", hdr);
    number("hdr_peak", hdr_peak);
    number("hdr_paper", hdr_paper);
    flag("fxaa", fxaa);
    flag("smooth_packs", smooth_packs);
    flag("sharp_ui", sharp_ui);
    number("brightness", brightness);
    number("contrast", contrast);
    number("saturation", saturation);
    number("stereo", stereo);
    number("stereo_depth", stereo_depth);
    flag("stereo_swap", stereo_swap);
    flag("unlock_galleries", unlock_galleries);
    flag("unlock_fusion_mode", unlock_fusion_mode);
    flag("unlock_hard_mode", unlock_hard_mode);
    flag("fusion_suit", fusion_suit);
    flag("infinite_energy", infinite_energy);
    flag("infinite_missiles", infinite_missiles);
    flag("infinite_aeion", infinite_aeion);
    number("damage_taken", damage_taken);
    number("damage_dealt", damage_dealt);
    number("language", language);
    flag("discord_presence", discord_presence);
    flag("randovania_lan", randovania_lan);
    flag("original_3ds", original_3ds);
    flag("skip_launcher", skip_launcher);
    flag("custom_video", custom_video);
    number("custom_resolution", custom_resolution);
    number("custom_aniso", custom_aniso);
    flag("custom_fsr", custom_fsr);
    number("custom_frame_rate", custom_frame_rate);
    flag("custom_wide_culling", custom_wide_culling);
    flag("custom_power_saving", custom_power_saving);
    if (!file.Save()) std::fprintf(stderr, "msr: could not write %s\n", path.c_str());
}

} // namespace MSR

namespace {
std::string settings_path;
}

extern "C" int msr_settings_load(const char* path) {
    settings_path = path ? path : "";
    std::FILE* f = path ? std::fopen(path, "rb") : nullptr;
    if (f) std::fclose(f);
    MSR::PlayerSettings p;
    if (f) p.Load(settings_path);
    MSR::GetOverlay().SetPlayerSettings(p);   // publishes them (presentation, extras, frame rate)
    std::fprintf(stderr, "msr: settings %s%s (extras %#x)\n", path ? path : "(none)", f ? "" : " not found, defaults",
                 MSR::Cheats::enabled.load());
    if (f) log_settings_file(path);   // all of them, for the log (log.c)
    return f ? 0 : -1;
}

extern "C" int msr_settings_frame_rate(void) {
    return MSR::GetOverlay().GetPlayerSettings().AsPlayed().frame_rate;
}

extern "C" int msr_settings_randovania_lan(void) {   // (soc.c: read when the game's server binds)
    return MSR::GetOverlay().GetPlayerSettings().randovania_lan;
}

extern "C" int msr_settings_wide_culling(void) {
    return MSR::GetOverlay().GetPlayerSettings().AsPlayed().wide_culling;
}

// main.c: 4:3 mode as the game starts (not in 3DS mode): its window opens 4:3
extern "C" int msr_settings_aspect_4_3(void) {
    return MSR::GetOverlay().GetPlayerSettings().AsPlayed().aspect_4_3;
}

// main.c, once the settings are read: 3DS mode when the player's setting has it. Published again as played
// (PlayerSettings::AsPlayed: the 3DS's 5:3 view); main.c then gives video.c the two screens. The player's own settings
// stay as they are, and are saved as they are; the video and texture settings apply as usual.
extern "C" int msr_original_3ds_start(void) {
    auto& overlay = MSR::GetOverlay();
    const MSR::PlayerSettings p = overlay.GetPlayerSettings();
    if (!p.original_3ds) return 0;
    MSR::Presentation::original.store(true, std::memory_order_relaxed);
    overlay.SetPlayerSettings(p);   // (publishes them as played)
    std::fprintf(stderr, "msr: 3DS mode: both screens (top above bottom) in the 3DS's 5:3 view, the HUD on the touch "
                         "screen (widescreen, ultrawide, 16:10 and the camera zoom left off)\n");
    return 1;
}

extern "C" int msr_settings_language(void) {
    if (g_release == MSR_JAPAN) return 0;   // the Japanese game: Japanese, its one language (the setting is the others')
    return MSR::GetOverlay().GetPlayerSettings().language;
}

extern "C" int msr_settings_region(void) {
    if (g_release == MSR_EUROPE) return 2;   // the European and Japanese games: their own region (cfg's codes)
    if (g_release == MSR_JAPAN) return 0;
    const int language = msr_settings_language();
    for (const auto& l : MSR::Languages) {
        if (l.value == language) return l.european ? 2 : 1;   // Europe, else the game's own (USA)
    }
    return 1;
}

extern "C" int msr_settings_save(void) {
    if (settings_path.empty()) return -1;
    char* before = log_read_text(settings_path.c_str());   // what this save changed, for the log (log.c)
    MSR::GetOverlay().GetPlayerSettings().Save(settings_path);
    char* after = log_read_text(settings_path.c_str());
    log_settings_changes(before, after);
    std::free(before);
    std::free(after);
    return 0;
}

/// The renderer's view of the player's picture settings (pica_vk.c, video.c).
extern "C" float msr_bloom(void) {
    return MSR::Presentation::bloom.load(std::memory_order_relaxed);
}

/// FXAA on the game's picture (video.c, video_gl.c)
extern "C" int msr_fxaa(void) {
    return MSR::Presentation::fxaa.load(std::memory_order_relaxed);
}

/// Texture packs' textures filtered smoothly (pica_vk.c, pica_gl.c sampler_for)
extern "C" int msr_smooth_packs(void) {
    return MSR::Presentation::smooth_packs.load(std::memory_order_relaxed);
}
extern "C" int msr_settings_touch_controls(void) {   // (touch_controls.cpp, #110)
    return std::clamp(MSR::GetOverlay().GetPlayerSettings().touch_controls, 0, 2);
}
extern "C" int msr_sharp_ui(void) {
    return MSR::Presentation::sharp_ui.load(std::memory_order_relaxed);
}

/// The picture's brightness, contrast and saturation (1 = as drawn); 1 when all three are as drawn
extern "C" int msr_grade(float* v) {
    namespace P = MSR::Presentation;
    v[0] = P::brightness.load(std::memory_order_relaxed);
    v[1] = P::contrast.load(std::memory_order_relaxed);
    v[2] = P::saturation.load(std::memory_order_relaxed);
    v[3] = 0.f;
    return v[0] == 1.f && v[1] == 1.f && v[2] == 1.f ? 0 : 1;
}

/// Stereoscopic 3D (#17): the mode (0 off), the 3DS's 3D slider and the eyes swapped (gsp.c, video.c)
extern "C" int msr_stereo(float* depth, int* swap) {
    namespace P = MSR::Presentation;
    *depth = P::stereo_depth.load(std::memory_order_relaxed);
    *swap = P::stereo_swap.load(std::memory_order_relaxed);
    return P::stereo.load(std::memory_order_relaxed);
}

extern "C" int msr_hdr(float* peak, float* paper) {
    namespace P = MSR::Presentation;
    *peak = P::hdr_peak.load(std::memory_order_relaxed);
    *paper = P::hdr_paper.load(std::memory_order_relaxed);
    return P::hdr.load(std::memory_order_relaxed);
}

extern "C" const char* msr_settings_file(void) {
    return settings_path.c_str();
}
