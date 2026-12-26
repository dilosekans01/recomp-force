// The player's settings for recomp-force: the emulator-based build's PlayerSettings (src/rf/overlay.h) in the same file
// and keys (user/rf/settings.ini [General], written by the launcher and the overlay), held by the same overlay
// (overlay_host.cpp) and published to the same shared state (src/rf/presentation.h, cheats.h, frame_rate.h).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "ini.h"
#include "log.h"
#include "rf.h"
#include "rf/cheats.h"
#include "rf/frame_rate.h"
#include "rf/overlay.h"
#include "rf/presentation.h"

namespace MSR {

void PlayerSettings::Load(const std::string& path) {
    const RfIni::File file(path);
    const auto flag = [&](const char* key, bool& value) { value = file.Bool("General", key, value); };
    const auto number = [&](const char* key, float& value) {
        value = static_cast<float>(file.Number("General", key, value));
    };
    flag("widescreen", widescreen);
    flag("ultrawide", ultrawide);
    ultrawide = ultrawide && widescreen;   // it widens the 16:9 view: never on without it (the Display tab keeps to that)
    flag("fill_16_10", fill_16_10);
    fill_16_10 = fill_16_10 && widescreen;   // the same: it keeps 16:9's width
    number("camera_zoom", camera_zoom);
    camera_zoom = std::clamp(camera_zoom, CameraZoomMin, CameraZoomMax);
    flag("wide_culling", wide_culling);
    number("hud_scale", hud_scale);
    number("hud_opacity", hud_opacity);
    flag("show_minimap", show_minimap);
    flag("show_cockpit", show_cockpit);
    number("field_of_view", field_of_view);
    field_of_view = std::clamp(field_of_view, 60.f, 120.f);
    {
        static const char* const keys[4] = {"hud_life", "hud_score", "hud_map", "hud_ammo"};
        for (int i = 0; i < 4; i++) {
            const int v = static_cast<int>(file.Number("General", keys[i], hud_place[static_cast<std::size_t>(i)]));
            if (v >= 0 && v < 4) hud_place[static_cast<std::size_t>(i)] = v;   // (3: not shown)
        }
    }
    if (!show_minimap) hud_place[2] = 3, show_minimap = true;   // (the map's own switch until 2026-12-13: now its place, not shown)
    number("minimap_size", minimap_size);
    number("minimap_opacity", minimap_opacity);
    number("minimap_brightness", minimap_brightness);
    flag("show_counters", show_counters);
    flag("show_abilities", show_abilities);
    flag("hud_within_16_9", hud_within_16_9);
    number("stick_deadzone_left", stick_deadzone_left);
    number("stick_deadzone_right", stick_deadzone_right);
    stick_deadzone_left = std::clamp(stick_deadzone_left, 0.f, StickDeadZoneMax);
    stick_deadzone_right = std::clamp(stick_deadzone_right, 0.f, StickDeadZoneMax);
    number("aim_speed_x", aim_speed_x);
    number("aim_speed_y", aim_speed_y);
    aim_speed_x = std::clamp(aim_speed_x, AimSpeedMin, AimSpeedMax);
    aim_speed_y = std::clamp(aim_speed_y, AimSpeedMin, AimSpeedMax);
    number("aim_curve", aim_curve);
    aim_curve = std::clamp(aim_curve, 1.f, AimCurveMax);
    flag("aim_original", aim_original);
    flag("sticks_as_3ds", sticks_as_3ds);
    flag("mouse_aim", mouse_aim);
    number("mouse_sens", mouse_sens);
    mouse_sens = std::clamp(mouse_sens, MouseSensMin, MouseSensMax);
    flag("mouse_invert", mouse_invert);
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
    flag("precompile_shaders", precompile_shaders);
    flag("smooth_packs", smooth_packs);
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
    flag("freeze_mission_time", freeze_mission_time);
    language = static_cast<int>(file.Number("General", "language", language));
    if (std::none_of(Languages.begin(), Languages.end(), [&](const Language& l) { return l.value == language; })) {
        language = 1;   // English
    }
    player_name = file.String("General", "player_name", player_name);
    join_address = file.String("General", "join_address", join_address);
    online_mode = static_cast<int>(file.Number("General", "online_mode", online_mode));
    if (online_mode < 0 || online_mode > 2) online_mode = 2;
    flag("online_public", online_public);
    room_code = file.String("General", "room_code", room_code);
    amiibo = static_cast<int>(file.Number("General", "amiibo", amiibo)) & 0x3FF;
    flag("discord_presence", discord_presence);
    flag("skip_launcher", skip_launcher);
    flag("full_cpu_speed", full_cpu_speed);
    flag("custom_video", custom_video);
    custom_resolution = std::clamp(static_cast<int>(file.Number("General", "custom_resolution", custom_resolution)), 0, 10);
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
    RfIni::File file(path);
    const auto flag = [&](const char* key, bool value) { file.SetBool("General", key, value); };
    const auto number = [&](const char* key, double value) { file.SetNumber("General", key, value); };
    flag("widescreen", widescreen);
    flag("ultrawide", ultrawide);
    flag("fill_16_10", fill_16_10);
    number("camera_zoom", camera_zoom);
    flag("wide_culling", wide_culling);
    number("hud_scale", hud_scale);
    number("hud_opacity", hud_opacity);
    flag("show_minimap", show_minimap);
    flag("show_cockpit", show_cockpit);
    number("field_of_view", field_of_view);
    number("hud_life", hud_place[0]);
    number("hud_score", hud_place[1]);
    number("hud_map", hud_place[2]);
    number("hud_ammo", hud_place[3]);
    number("minimap_size", minimap_size);
    number("minimap_opacity", minimap_opacity);
    number("minimap_brightness", minimap_brightness);
    flag("show_counters", show_counters);
    flag("show_abilities", show_abilities);
    flag("hud_within_16_9", hud_within_16_9);
    number("stick_deadzone_left", stick_deadzone_left);
    number("stick_deadzone_right", stick_deadzone_right);
    number("aim_speed_x", aim_speed_x);
    number("aim_speed_y", aim_speed_y);
    number("aim_curve", aim_curve);
    flag("aim_original", aim_original);
    flag("sticks_as_3ds", sticks_as_3ds);
    flag("mouse_aim", mouse_aim);
    number("mouse_sens", mouse_sens);
    flag("mouse_invert", mouse_invert);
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
    flag("precompile_shaders", precompile_shaders);
    flag("smooth_packs", smooth_packs);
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
    flag("freeze_mission_time", freeze_mission_time);
    number("language", language);
    file.SetString("General", "player_name", player_name);
    file.SetString("General", "join_address", join_address);
    number("online_mode", online_mode);
    flag("online_public", online_public);
    file.SetString("General", "room_code", room_code);
    number("amiibo", amiibo);
    flag("discord_presence", discord_presence);
    flag("skip_launcher", skip_launcher);
    flag("full_cpu_speed", full_cpu_speed);
    flag("custom_video", custom_video);
    number("custom_resolution", custom_resolution);
    number("custom_aniso", custom_aniso);
    flag("custom_fsr", custom_fsr);
    number("custom_frame_rate", custom_frame_rate);
    flag("custom_wide_culling", custom_wide_culling);
    flag("custom_power_saving", custom_power_saving);
    if (!file.Save()) std::fprintf(stderr, "rf: could not write %s\n", path.c_str());
}

} // namespace MSR

namespace {
std::string settings_path;
std::string player_name = "Player";
}

extern "C" int rf_settings_load(const char* path) {
    settings_path = path ? path : "";
    std::FILE* f = path ? std::fopen(path, "rb") : nullptr;
    if (f) std::fclose(f);
    MSR::PlayerSettings p;
    if (f) p.Load(settings_path);
    {   // the player's name (2026-12-09, the user: "If no username has been provided give the name 'Player'"): the game
        // shows it under the player's mech and in the lobby; up to 10 characters as a 3DS's (UTF-8 kept whole)
        std::string name = p.player_name;
        const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        while (!name.empty() && space(name.back())) name.pop_back();
        std::size_t lead = 0; while (lead < name.size() && space(name[lead])) lead++;
        name.erase(0, lead);
        std::size_t cut = 0; int chars = 0;
        while (cut < name.size() && chars < 10) { cut++; while (cut < name.size() && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) cut++; chars++; }
        name.resize(cut);
        player_name = name.empty() ? "Player" : name;
        std::fprintf(stderr, "rf: the player's name: %s\n", name.empty() ? "Player (none given: settings.ini player_name)" : "as set (settings.ini player_name)");
    }
    MSR::GetOverlay().SetPlayerSettings(p);   // publishes them (presentation, extras, frame rate)
    std::fprintf(stderr, "rf: settings %s%s (extras %#x)\n", path ? path : "(none)", f ? "" : " not found, defaults",
                 MSR::Cheats::enabled.load());
    if (f) log_settings_file(path);   // all of them, for the log (log.c)
    return f ? 0 : -1;
}

extern "C" const char* rf_settings_player_name(void) { return player_name.c_str(); }
extern "C" int rf_settings_precompile_shaders(void) { return MSR::GetOverlay().GetPlayerSettings().precompile_shaders ? 1 : 0; }   // (main.c)
extern "C" int rf_settings_full_cpu_speed(void) { return MSR::GetOverlay().GetPlayerSettings().full_cpu_speed ? 1 : 0; }   // (cpu_speed.c, main.c)

// local play (uds.c): the hosts the menu's Join address names, as set now (a change counts from the next search)
extern "C" void rf_settings_join_address(char* out, size_t size) {
    if (!size) return;
    const std::string a = MSR::GetOverlay().GetPlayerSettings().join_address;
    std::snprintf(out, size, "%s", a.c_str());
}

// online rooms (uds_online.c): 0 off, 1 direct first, 2 relay only; the room listed for everyone; the code of a room to
// join (empty: the public rooms are shown), as set now
extern "C" int rf_settings_online_mode(void) { return MSR::GetOverlay().GetPlayerSettings().online_mode; }
extern "C" int rf_settings_online_public(void) { return MSR::GetOverlay().GetPlayerSettings().online_public ? 1 : 0; }
extern "C" void rf_settings_room_code(char* out, size_t size) {
    if (!size) return;
    const std::string c = MSR::GetOverlay().GetPlayerSettings().room_code;
    std::snprintf(out, size, "%s", c.c_str());
}

extern "C" int rf_settings_frame_rate(void) {
    return MSR::GetOverlay().GetPlayerSettings().frame_rate;
}

extern "C" int rf_settings_wide_culling(void) {
    return MSR::GetOverlay().GetPlayerSettings().wide_culling;
}

extern "C" int rf_settings_language(void) {
    if (g_program_id == RF_PROGRAM_JPN) return 0;   // (Japanese: its files hold no other)
    return MSR::GetOverlay().GetPlayerSettings().language;
}

extern "C" int rf_settings_region(void) {
    if (g_program_id == RF_PROGRAM_JPN) return 0;
    if (g_program_id == RF_PROGRAM_EUR) return 2;
    const int language = rf_settings_language();
    for (const auto& l : MSR::Languages) {
        if (l.value == language) return l.european ? 2 : 1;   // Europe, else the game's own (USA)
    }
    return 1;
}

extern "C" int rf_settings_save(void) {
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
extern "C" float rf_bloom(void) {
    return MSR::Presentation::bloom.load(std::memory_order_relaxed);
}

/// FXAA on the game's picture (video.c, video_gl.c)
extern "C" int rf_fxaa(void) {
    return MSR::Presentation::fxaa.load(std::memory_order_relaxed);
}

/// Texture packs' textures filtered smoothly (pica_vk.c, pica_gl.c sampler_for)
extern "C" int rf_smooth_packs(void) {
    return MSR::Presentation::smooth_packs.load(std::memory_order_relaxed);
}

/// The picture's brightness, contrast and saturation (1 = as drawn); 1 when all three are as drawn
extern "C" int rf_grade(float* v) {
    namespace P = MSR::Presentation;
    v[0] = P::brightness.load(std::memory_order_relaxed);
    v[1] = P::contrast.load(std::memory_order_relaxed);
    v[2] = P::saturation.load(std::memory_order_relaxed);
    v[3] = 0.f;
    return v[0] == 1.f && v[1] == 1.f && v[2] == 1.f ? 0 : 1;
}

/// Stereoscopic 3D (#17): the mode (0 off), the 3DS's 3D slider and the eyes swapped (gsp.c, video.c)
extern "C" int rf_stereo(float* depth, int* swap) {
    namespace P = MSR::Presentation;
    *depth = P::stereo_depth.load(std::memory_order_relaxed);
    *swap = P::stereo_swap.load(std::memory_order_relaxed);
    return P::stereo.load(std::memory_order_relaxed);
}

extern "C" int rf_hdr(float* peak, float* paper) {
    namespace P = MSR::Presentation;
    *peak = P::hdr_peak.load(std::memory_order_relaxed);
    *paper = P::hdr_paper.load(std::memory_order_relaxed);
    return P::hdr.load(std::memory_order_relaxed);
}

extern "C" const char* rf_settings_file(void) {
    return settings_path.c_str();
}
