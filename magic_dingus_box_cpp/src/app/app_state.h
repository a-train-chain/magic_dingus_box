#pragma once

#include <string>
#include <optional>
#include <sstream>
#include <vector>
#include <deque>
#include <cstdint>
#include <chrono>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <array>
#include <cstddef>

#include "guide_nav.h"
#include "marquee_frame.h"
#include "tube/tube_inputs.h"   // tube::Picture (TubeRenderStatus)
#include "tube/tube_setting.h"

namespace app {

// Display mode enumeration
enum class DisplayMode {
    CRT_NATIVE,   // Fullscreen with CRT effects
    MODERN_TV     // 4:3 centered with bezel overlay
};

// How the main menu presents playlists. List is the classic menu; ChannelGuide
// is the optional live-channel overlay. Persisted as display.menu_style
// ("list" | "channel_guide").
enum class MenuStyle {
    List,
    ChannelGuide
};

enum class GuideMode { Live, PickAhead };

// Which CRT engine draws the effects. Classic is the v1.4.3 procedural
// overlay, Enhanced the FBO shader pipeline, Tube the look-based engine
// ported from Sound Factory (Pi 5 only — see
// platform::PlatformProfile::tube_crt_engine). Persisted in
// config/settings.json as display.crt_engine ("classic"/"enhanced"/"tube").
enum class CrtEngine { Classic, Enhanced, Tube };

// The engine that actually draws: a saved Tube on a board whose gate is
// closed (a Pi 5 backup restored onto a Pi 4B) draws as Enhanced. Applied at
// draw time only; the saved choice is never rewritten because of the gate.
constexpr CrtEngine effective_crt_engine(CrtEngine saved, bool tube_gate) noexcept {
    return (saved == CrtEngine::Tube && !tube_gate) ? CrtEngine::Enhanced : saved;
}

namespace detail {
// Index-aligned with CrtEngine's order: the config's word, then the menu's.
inline constexpr std::array<CrtEngine, 3> kCrtEngines{CrtEngine::Classic, CrtEngine::Enhanced,
                                                      CrtEngine::Tube};
inline constexpr std::array<std::string_view, 3> kCrtEngineNames{"classic", "enhanced", "tube"};
inline constexpr std::array<std::string_view, 3> kCrtEngineWords{"Classic", "Enhanced", "Tube"};
}  // namespace detail

// The ONLY spellings of the engine words. crt_engine_name is display.crt_engine's
// word (and the web's); crt_engine_word is what the TV menu shows. A value
// outside the enum reads as Classic.
constexpr std::string_view crt_engine_name(CrtEngine engine) noexcept {
    const auto i = static_cast<std::size_t>(engine);
    return i < detail::kCrtEngineNames.size() ? detail::kCrtEngineNames[i] : detail::kCrtEngineNames[0];
}
constexpr std::string_view crt_engine_word(CrtEngine engine) noexcept {
    const auto i = static_cast<std::size_t>(engine);
    return i < detail::kCrtEngineWords.size() ? detail::kCrtEngineWords[i] : detail::kCrtEngineWords[0];
}
// The engine `word` is the config name of, exactly (case matters), or nullopt.
constexpr std::optional<CrtEngine> parse_crt_engine(std::string_view word) noexcept {
    for (const CrtEngine candidate : detail::kCrtEngines)
        if (crt_engine_name(candidate) == word) return candidate;
    return std::nullopt;
}

// Whether the Tube engine's renderer is built into this binary: true in every
// build since the engine was switched on (2026-11). Whether a box OFFERS Tube is
// then the board gate alone (PlatformProfile::tube_crt_engine: a Pi 5, not under
// MDB_PLATFORM_POLICY_OVERRIDE=pi4). Read through tube_offered(), never directly;
// AppState::tube_renderer_ready copies it so tests can still close this gate.
inline constexpr bool kTubeRendererReady = true;

// What the Tube renderer is doing, refilled by the main loop every iteration. `drawing`: the tube
// draws the picture; `frame_rate`: 60 (lean) or 30 (rich); `too_heavy`: video
// presents ran late - more than half in each of 3 consecutive minutes, or more
// than 5% in each of 10 consecutive minutes, an interval over 100 ms (a box stall, not the look) starting
// the evidence over (app::TubePacingMonitor, latched until the setting or the
// frame class changes); `unavailable`: "" | "build_hung" | "build_failed";
// `picture`: the picture the tube draws into (meaningful while `drawing`), which
// app::tube_not_drawn() plans against - the renderer's own plan for it;
// `yielding`: the tube is not drawing because the look yields this picture (a
// full-screen film) to the Enhanced engine (tube::tube_yields_to_enhanced);
// `film_picture`: the picture a full-screen film would have at the current output
// (the whole framebuffer, the same size video::content_rects gives a film; 0x0 until
// the main loop has run), for app::tube_film_engine().
struct TubeRenderStatus {
    bool drawing = false;
    int frame_rate = 60;
    bool too_heavy = false;
    std::string unavailable;
    tube::Picture picture{0.0, 0.0, false};
    bool yielding = false;
    tube::Picture film_picture{0.0, 0.0, false};
};

// The op log's progress and the Degauss presses. In memory only.
struct TubeLiveState {
    std::uint64_t handled_seq = 0;      // highest op seq read (applied or skipped); published
    std::uint64_t degauss_requests = 0; // presses on the TV or the web; Plan 3 consumes the increase
    bool adopted = false;               // the op log has been looked at since boot
};

// Audio output enumeration. Routing happens via PulseAudio, NOT the old
// ALSA `amixer numid=3` method — see app/audio_router.h. Sink names are
// resolved at runtime against the sinks that actually exist on this board
// (they embed SoC bus addresses that differ between Pi 4 and Pi 5).
// AUTO and HDMI both resolve to the HDMI sink; HEADPHONE resolves to an
// analog sink (Pi 4 3.5mm jack, USB DAC, I2S HAT) and is hidden from the
// Settings cycle on boards without one (Pi 5 has no analog jack).
enum class AudioOutput {
    AUTO,       // PulseAudio default sink + active stream move (defaults to HDMI)
    HDMI,       // first *hdmi* sink
    HEADPHONE   // first analog (mailbox/analog-stereo) sink
};

// Phone remote screen mode — tracks current UI view for status sync.
// Updated by main loop, settings_menu, and controller.
enum class ScreenMode {
    Playlist,
    Playback,
    Settings,
    RetroArch,
    MediaBrowser
};

inline const char* screen_mode_to_string(ScreenMode m) {
    switch (m) {
        case ScreenMode::Playlist:     return "playlist";
        case ScreenMode::Playback:     return "playback";
        case ScreenMode::Settings:     return "settings";
        case ScreenMode::RetroArch:    return "retroarch";
        case ScreenMode::MediaBrowser: return "media_browser";
    }
    return "unknown";
}

#ifdef MEDIA_BROWSER_ENABLED
// Top-level screen/view the app is currently showing. Historically the
// kiosk has had a single main screen (playlist list + settings overlay);
// the Media Browser V2 feature introduces a separate full-screen view
// unlocked by a secret sequence. Task 17+ will add real screens (search,
// library, queue); for now we just need a way to route the main render
// dispatch between the default view and a placeholder.
enum class AppScreen {
    MainMenu,      // Default playlist + settings overlay view
    MediaBrowser   // V2 — unlocked via secret sequence (placeholder until Task 17)
};
#endif

// Bezel info structure (bezels.json; parsed by app/bezel_catalog)
struct BezelInfo {
    std::string id;
    std::string name;
    std::string file;  // filename (empty for procedural)
    std::string description;
    // The frame's transparent window, in the bezel image's 1920x1080
    // pixels (top-left origin). Fit-mode video is drawn inside it. False
    // for procedural and for any entry without a usable opening.
    bool has_opening = false;
    int opening_x = 0, opening_y = 0, opening_w = 0, opening_h = 0;
    bool solid_rim = false;  // Fullscreen pictures and games fit this opening.
};

} // namespace app

// Forward declaration
namespace ui {
class SettingsMenuManager;
class VirtualKeyboard;
}

#include "../utils/wifi_manager.h"
#include "../platform/platform_profile.h"

namespace app {

struct PlaylistItem {
    std::string path;
    std::string source_type;  // "local", "youtube", "emulated_game"
    std::string title;  // Video/song title
    std::string artist;  // Artist name
    std::string emulator_core;  // RetroArch core name (for games)
    std::string emulator_system;  // System name (NES, SNES, etc.)
    // In/out points in seconds. 0.0 means "not set": start 0 is the natural
    // beginning anyway, and an end of 0 would be a zero-length clip, so neither
    // loses a meaningful value by using 0 as the sentinel.
    double start = 0.0;
    double end = 0.0;
    int movie_tmdb_id = 0;  // 0 for ordinary playlist items
};

struct Playlist {
    std::string title;
    std::string curator;
    std::string path;
    std::vector<PlaylistItem> items;
    // Per-playlist loop, from the `loop:` key. Applies to VIDEO playlists only —
    // a game playlist hands off to RetroArch rather than running through the
    // video pipeline, so there is nothing for it to loop.
    bool loop = false;
    
    // Check if this playlist contains only games (no videos)
    bool is_game_playlist() const {
        if (items.empty()) return false;
        for (const auto& item : items) {
            if (item.source_type != "emulated_game") {
                return false;
            }
        }
        return true;
    }
    
    // Check if this playlist contains any video content
    bool is_video_playlist() const {
        if (items.empty()) return false;
        for (const auto& item : items) {
            if (item.source_type == "local" || item.source_type == "video" || item.source_type == "youtube") {
                return true;
            }
        }
        return false;
    }
};

struct AppState {
    std::vector<Playlist> playlists;  // Video playlists (shown on main screen)
    std::vector<Playlist> game_playlists;  // Game playlists (for menu)
    int selected_index;
    int playlist_scroll_offset = 0;  // Index of first visible playlist in scroll window

    // The Picture (crop) control in the list overlay, one stop below the
    // last playlist row (app/overlay_nav.h). main.cpp sets
    // picture_control_available and picture_crop each frame:
    // picture_control_available = the control is drawn
    // (app::picture_control_visible — a playlist video whose display aspect
    // is not 4:3 plays under the visible overlay); picture_crop mirrors the
    // playing video's media-info setting so the renderer never reads the
    // store. picture_focus: the cursor is on the control (selected_index
    // then stays the last row); it may stay through the load gap between
    // items, while the control is briefly not drawn
    // (app::picture_focus_may_stay). Render thread only.
    bool picture_focus = false;
    bool picture_control_available = false;
    bool picture_crop = true;

    // Display state
    bool ui_visible_when_playing = true; // Tracks whether UI should be visible when video is active

    // Set by Controller::load_next_item when its synchronous retry budget
    // (Controller::kMaxSyncLoadRetries) ran out on items that exist but
    // would not load; current_item_index is the last one that failed.
    // PlaylistPlayback::tick_pipeline_error consumes it on the next frame
    // and hands the item to video::PlaybackErrorPolicy like any other
    // failed item (skip on, or give up after a run). Render thread only.
    bool playlist_item_load_failed = false;

    // Thread-safe flags (accessed from GStreamer callbacks and main thread)
    std::atomic<bool> reset_display{false};       // Signal to reset display state (e.g. after VT switch)
    std::atomic<bool> video_active{false};        // True when video is actively playing
    std::atomic<bool> paused{false};              // True when playback is paused
    std::atomic<bool> is_switching_playlist{false}; // Flag to prevent overlapping playlist switches
    std::atomic<bool> playback_started_{false};   // True when current video has actually started playing

    // Phone remote status sync — derived from current UI mode.
    // Initialized to Playlist; updated by main loop / settings_menu / controller.
    std::atomic<ScreenMode> screen_mode{ScreenMode::Playlist};

    // Phone remote status sync — populated by the main loop / controller.
    // current_playlist_name: display title of the active playlist.
    // current_item_count:    total items in the active playlist.
    // now_playing_title:     human-readable title of the active item.
    // now_playing_subtitle:  secondary label (artist, system name, etc.).
    // now_playing_kind:      "video" | "game" (playlist items, set by
    //                        Controller::load_playlist_item) or
    //                        "movie" | "tv" (Media Browser playback, set by
    //                        PlaybackScreen::publish_now_playing_status);
    //                        "" when nothing is playing.
    // retroarch_rom_name:    ROM filename (populated when ScreenMode == RetroArch).
    // retroarch_core:        libretro core name (populated when ScreenMode == RetroArch).
    // NOTE: is_paused is not added here — use the existing `paused` atomic<bool>
    // field (same semantic, different name from the plan's draft).
    std::string current_playlist_name;
    int current_item_count = 0;
    std::string now_playing_title;
    std::string now_playing_subtitle;
    std::string now_playing_kind;
    std::string retroarch_rom_name;
    std::string retroarch_core;

    // Phone Remote — text input.
    // Pointer to the VirtualKeyboard currently accepting characters
    // from the phone, or nullptr when no text-entry context is active.
    // Updated once per frame at the top of main.cpp's render loop.
    // Lifetime: the pointed-to keyboard outlives the state pointer
    // (both are stack-owned in main.cpp).
    ui::VirtualKeyboard* active_text_keyboard = nullptr;

    // Human-readable label for the current text-input context, e.g.
    // "Search movies" or "Wi-Fi password". Set alongside
    // active_text_keyboard. Empty when no context.
    std::string active_text_title;

    // Settings / game-browser cursor mirror. The SettingsMenu owns this
    // state, but the StatusWriter only reads AppState, so main.cpp copies
    // it here each frame. Exposed in kiosk_status.json so external
    // automation (the emulator smoke-test harness) can navigate the
    // Settings → Browse Games → game menus with closed-loop feedback
    // instead of blindly counting presses. Inert for normal operation.
    bool sm_active = false;                 // settings menu open
    std::string sm_highlighted_label;       // label of the highlighted menu/submenu row
    int sm_selected_index = -1;             // cursor in the current menu/submenu
    bool sm_game_browser_active = false;    // in the Browse Games view
    bool sm_viewing_games = false;          // viewing a specific playlist's games
    int sm_game_browser_selected = -1;      // cursor in the game-playlist list
    int sm_game_playlist_index = -1;        // which game playlist is open
    int sm_selected_game_index = -1;        // cursor within a playlist's games

    double original_volume;  // Stream level when the current video started (intro fade-out ramps from it)
    std::string current_file;
    // Immutable facts of the movie actually loaded, independent of library rows.
    // Cleared on stop/handover/new load; refresh may remove its coordinates.
    struct LoadedMovie {
        std::string channel_identity;
        PlaylistItem item;
    };
    std::optional<LoadedMovie> loaded_movie;
    // The regular programme selected in Pick Ahead. It remains the actual
    // playing item when an ordinary playlist refresh removes/replaces it.
    struct LoadedOnDemand {
        std::string channel_identity;
        std::string source_identity;
        PlaylistItem item;
    };
    std::optional<LoadedOnDemand> loaded_on_demand;
    const PlaylistItem* retained_playlist_item() const {
        if (loaded_movie) return &loaded_movie->item;
        return loaded_on_demand ? &loaded_on_demand->item : nullptr;
    }
    const PlaylistItem* current_playlist_item() const {
        if (const auto* retained = retained_playlist_item()) return retained;
        if (current_playlist_index < 0 ||
            current_playlist_index >= static_cast<int>(playlists.size())) return nullptr;
        const auto& items = playlists[current_playlist_index].items;
        return current_item_index >= 0 && current_item_index < static_cast<int>(items.size())
            ? &items[current_item_index] : nullptr;
    }
    int current_playlist_index;  // Index of playlist currently playing (-1 if none)
    int current_item_index;  // Index of item currently playing (-1 if none)
    int last_advanced_item_index;  // Last item index we advanced from (to prevent multiple advances)
    double last_advanced_duration;  // Duration of the video we last advanced from (to detect when new video loads)

    // Thread-safe position/duration (written by GStreamer, read by UI)
private:
    mutable std::shared_mutex playback_mutex_;
    double position_ = 0.0;
    double duration_ = 0.0;

public:
    // Thread-safe accessors for position/duration
    void set_position(double pos) {
        std::unique_lock lock(playback_mutex_);
        position_ = pos;
    }

    double get_position() const {
        std::shared_lock lock(playback_mutex_);
        return position_;
    }

    void set_duration(double dur) {
        std::unique_lock lock(playback_mutex_);
        duration_ = dur;
    }

    double get_duration() const {
        std::shared_lock lock(playback_mutex_);
        return duration_;
    }

    // Bulk update for efficiency (single lock)
    void update_playback_state(double pos, double dur) {
        std::unique_lock lock(playback_mutex_);
        position_ = pos;
        duration_ = dur;
    }

    bool loop;
    bool playlist_loop;  // Whether to loop back to start of playlist when finished
    bool shuffle;        // Whether to play videos in random order
    // Channel Guide: the channel last tuned, as a playlist_identity() string
    // ("shuffle" = channel 00, "" = none). Persisted as playback.last_channel.
    std::string last_channel_id;
    bool on_demand = false;  // selected whole programme; render-thread only
    // Overnight parking destination and early-EOF return suppression; transient.
    std::string off_air_return_id;
    double off_air_return_after_utc = 0;
    // Channel Guide, written by PlaylistPlayback (render thread only):
    // tuned_channel: the channel (= UI row) on screen, or waiting for its
    //   next item after a failed one; -1 = none. 00 stays 00 while the
    //   playing playlist is the on-air item's source playlist.
    // guide_gave_up: channels given up after repeated failures since a
    //   channel last proved it plays (5 s of progress past its join point,
    //   or an item's natural end — never a load alone); the
    //   nothing-playing rule skips them.
    // guide_wait_until_utc: after a failed item, the UTC second its
    //   scheduled slot ends (at most its length after the failure) — the
    //   channel is not re-tuned before then.
    int tuned_channel = -1;
    // Transient on-screen channel identification. Count from the first
    // confirmed fullscreen picture, so decoder startup consumes no reading time.
    struct ChannelIdent {
        using Clock = std::chrono::steady_clock;
        int channel = -1;
        Clock::time_point tuned_at{};
        bool loaded = false;
        std::optional<Clock::time_point> started;  // first destination picture drawn
        bool active() const { return channel >= 0; }
        float tear(Clock::time_point now) const {
            if (!loaded) return 0.0f;
            const float age = started ? std::chrono::duration<float>(now - *started).count() : 0.0f;
            if (age < 0.042f) return 0.030f;
            if (age < 0.085f) return -0.012f;
            return 0.0f;
        }
        float opacity(Clock::time_point now) {
            if (!active()) return 0.0f;
            if (!started) return 1.0f;  // the receiver already knows the dial position
            const float age = std::chrono::duration<float>(now - *started).count();
            if (age <= 3.0f) return 1.0f;
            if (age < 3.6f) return (3.6f - age) / 0.6f;
            *this = {};
            return 0.0f;
        }
    } channel_ident;
    std::vector<int> guide_gave_up;
    double guide_wait_until_utc = 0;
    // Channel Guide input state, written by app::guide_input / guide_frame
    // (app/guide_nav.h, called from main.cpp; render thread only):
    // guide_cursor: channel row, the grid's 5-row window, on the Picture
    //   control. The List style's selected_index / picture_focus are not
    //   used in guide style.
    // guide_opened_by_viewer: the viewer owns the guide — SELECT opened it,
    //   or the shown guide got any other input. Cleared by the viewer's
    //   Close and Tune presses, whenever the overlay hides, and when a game
    //   session begins (GameSessionBracket::begin: after a game the video
    //   comes back full screen). A tune's load
    //   (PlaylistPlayback, decided when the load RUNS) never hides a guide
    //   the viewer owns — "the guide never closes by itself"; one the
    //   viewer does not own goes, so the video simply comes back.
    // guide_viewer_tune: the row of a viewer's Tune press whose load has not
    //   run (-1 none) — the knob and NEXT/PREV leave that tune's close alone.
    // guide_appeared: the frame the guide comes on screen.
    GuideCursor guide_cursor;
    bool guide_opened_by_viewer = false;
    int guide_viewer_tune = -1;
    GuideShownEdge guide_appeared;
    bool master_shuffle_active; // True if Master Shuffle is playing (picks random video from ANY playlist)
    
    // Shuffle queue - ensures all videos play once before reshuffling
    // For regular shuffle: indices within current playlist
    std::vector<int> shuffle_queue;
    int shuffle_queue_position = 0;
    int shuffle_queue_playlist_id = -1;  // Track which playlist the queue is for
    
    // Master shuffle queue - pairs of (playlist_index, item_index) for global shuffle
    std::vector<std::pair<int, int>> master_shuffle_queue;
    int master_shuffle_queue_position = 0;

    // Shuffle history for "Previous" in master shuffle — written and read
    // only through app::shuffle::record_history / pop_valid_history
    // (app/shuffle_queue.h), which own the cap and the validity rules.
    std::deque<std::pair<int, int>> shuffle_history;

    // Master Volume Control
    int master_volume = 100; // 0-100%
    bool show_volume_slider = false;

#ifdef MEDIA_BROWSER_ENABLED
    // Media Browser feature (unlocked via secret sequence)
    // Layer 1: operator-side unlock via secret sequence (persisted to settings.json).
    bool media_browser_unlocked = false;

    // Layer 2: WIREGUARD_PRIVATE_KEY non-empty in services/.env at boot.
    // Re-read on each Settings menu open so an operator who configures
    // VPN via Content Manager doesn't need to restart the kiosk.
    bool media_browser_vpn_configured = false;

    // Layer 3: Radarr /ping reachable on localhost:7878. Owned by
    // VpnHealthMonitor (background thread). Three consecutive failed
    // polls (~30s at 10s interval) flips this true->false; recovery
    // is instant on first successful poll. std::atomic because writes
    // happen on the monitor's worker thread while reads happen on the
    // main thread (toast detection) and settings_menu thread (Movies
    // entry visibility) — matches the convention used by other
    // cross-thread flags in this struct.
    // Initial value is TRUE (optimistic). VpnHealthMonitor does its first
    // ping ~10 s after kiosk start, but Radarr/Prowlarr/Byparr containers
    // typically take 30-60 s to become healthy after a fresh Docker boot.
    // If we started false, the Movies entry would be hidden in the
    // settings menu for that whole window every reboot, which produces
    // the "Movies disappeared after reboot" UX bug. Starting true means:
    //   - cold boot, tunnel actually fine: Movies visible immediately
    //   - cold boot, tunnel genuinely down: 3 failed pings (~30 s)
    //     flip this to false, toast fires, Movies entry hides — same
    //     end-state as before, just delayed by 30 s
    // The boot-time disagreement window is the price for "innocent
    // until proven guilty"; it's much smaller than the previous
    // "guilty until proven innocent" window.
    std::atomic<bool> media_browser_vpn_healthy{true};
    std::atomic<bool> movie_channel_quiet_active{false}; // includes channel-surf grace

    // Is the external movie drive mounted at STORAGE_ROOT? Refreshed
    // whenever the settings menu opens. When false the Movies row shows
    // "drive not connected" instead of disappearing, since a missing
    // drive also takes Radarr down and would otherwise look like an
    // unexplained vanishing feature.
    std::atomic<bool> media_browser_storage_present{true};

    // Active top-level screen. Only meaningful when media_browser_unlocked
    // is true; otherwise always MainMenu.
    AppScreen current_screen = AppScreen::MainMenu;
#endif

    // Seek bar overlay state (only visible while actively seeking via rotary encoder)
    bool show_seek_bar = false;
    double seek_bar_timer = 0.0;  // Countdown timer - bar hides when this reaches 0
    
    // UI Visibility Timer
    double ui_visibility_timer = 0.0; // Seconds to keep UI visible

    std::string status_text;

    // Error message overlay (displayed as a banner at bottom of screen)
    std::string error_message;
    std::chrono::steady_clock::time_point error_message_time;

    void set_error(const std::string& msg) {
        error_message = msg;
        error_message_time = std::chrono::steady_clock::now();
    }

    bool has_error_message() const {
        if (error_message.empty()) return false;
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - error_message_time);
        return elapsed.count() < 4;
    }
    
    // Sample mode
    bool sample_mode_active;
    std::vector<double> markers;
    
    // Settings menu (pointer - managed externally)
    ui::SettingsMenuManager* settings_menu;
    
    // Fade animation state (synchronized UI and audio fade)
    std::chrono::steady_clock::time_point fade_start_time;
    std::chrono::milliseconds fade_duration;  // Duration of fade in/out
    bool fade_target_ui_visible;  // Target UI visibility state during fade
    bool is_fading;  // Whether a fade is currently in progress
    
    // Playlist switching state
    std::chrono::steady_clock::time_point playlist_switch_start_time;  // When playlist switch started
    
    // Intro video state
    bool showing_intro_video;  // True when intro video is loaded/playing
    bool intro_ready;  // True when intro video is actually playing (first frame rendered)
    bool intro_complete;  // True after intro has finished (prevents replaying)
    bool intro_fading_out;  // True when intro video is fading out
    std::chrono::steady_clock::time_point intro_fade_out_start_time;  // When intro fade-out started
    
    // Loading state
    std::atomic<bool> is_loading_game{false}; // True when a game is being launched
    // What the launch screen shows. There is a hard limit on how long the
    // kiosk can animate: once it releases DRM master, only RetroArch may draw,
    // and the last frame the kiosk presented stays on the panel until RetroArch
    // takes over the display (~2.5s later). Measured on hardware: of a 4.3s
    // launch, only the first ~0.4s was animatable and 3.9s was a frozen frame.
    //
    // So the launch screen is deliberately built to look CORRECT WHEN STOPPED.
    // These fields drive a phase-stepped progress bar rather than a spinner —
    // a stopped spinner reads as "hung", a full bar reads as "about to start",
    // and the bar is genuinely full at that point because everything the kiosk
    // controls really has finished.
    std::atomic<float> loading_progress{0.0f};   // 0..1, stepped per real phase
    std::string loading_title;                   // game being launched
    std::string loading_system;                  // e.g. "N64", "Dreamcast"
    std::string loading_phase;                   // short status line
    // Note: playback_started is now playback_started_ (atomic) - use playback_started_.load()/store()

    // Global alpha for the launch plate, 1.0 = fully drawn.
    //
    // The plate is dissolved to 0 on the way back from a game. The frame the
    // dissolve STARTS from is pixel-identical to the one already frozen on
    // the panel (the kiosk's own stale framebuffer, which the scanout picks
    // back up when RetroArch dies) — so the stale frame stops reading as a
    // hang and becomes frame 1 of a deliberate fade. Reset to 1.0 by
    // prepare_loading_state_for_launch at the NEXT launch, or that launch
    // opens invisible.
    std::atomic<float> loading_alpha{1.0f};

    // Set true by the game-exit path after it successfully restores the
    // kiosk's display mode; consumed (exchange(false)) by the main loop's
    // reset_display handler so it can SKIP its own set_mode. Without this,
    // every game exit did two mode changes and the TV resynced twice.
    // An explicit flag, not a get_current_mode() comparison: that getter
    // returns a cached mode which RetroArch's own mode changes never update,
    // so a comparison would wrongly skip the restore exactly when the exit
    // path's set_mode had failed.
    std::atomic<bool> display_mode_restored{false};

    // Post-game menu fade-up. 0 = idle. -1 = fade REQUESTED, set by
    // prepare_kiosk_state_after_game (which runs only on the post-handover
    // exit path — NOT the game-session exit hook, which also fires on
    // launch failures where the display was never released and a fade
    // would black-flash the still-visible menu). >0 = steady_clock
    // time_since_epoch in ms of the first frame the render loop actually
    // drew: the loop stamps the sentinel on first sight, so the fade covers
    // 250ms of RENDERED frames even when frame_ctx/EGL/GStreamer re-init
    // eats a chunk of wall-clock before the first frame.
    std::atomic<int64_t> post_game_fade_start_ms{0};

    // Display settings for CRT effects and display mode
    struct DisplaySettings {
        DisplayMode mode = DisplayMode::CRT_NATIVE;
        GuideMode guide_mode = GuideMode::Live;
        MenuStyle menu_style = MenuStyle::List;  // display.menu_style
        int bezel_index = 0;  // Index into bezels array (0 = procedural/none)
        
        float scanline_intensity = 0.0f;      // 0.0 - 1.0
        float warmth_intensity = 0.0f;        // 0.0 - 1.0
        float glow_intensity = 0.0f;          // 0.0 - 1.0
        float rgb_mask_intensity = 0.0f;      // 0.0 - 1.0
        float bloom_intensity = 0.0f;         // 0.0 - 1.0
        float interlacing_intensity = 0.0f;   // 0.0 - 1.0
        float flicker_intensity = 0.0f;       // 0.0 - 1.0

        // Enhanced CRT pipeline opt-in flag.
        //
        // When true, the renderer redirects kiosk-side video+UI into an
        // offscreen scene FBO and composites it back to the default
        // framebuffer through a CRT shader that has direct read access
        // to the scene pixels. This is the substrate for higher-fidelity
        // effects (Lottes-style subpixel mask, brightness-modulated
        // Gaussian scanlines, color-matrix warmth, convergence error,
        // halation/bloom) that cannot be implemented as a procedural
        // alpha-blended overlay.
        //
        // Default false: the legacy procedural-overlay path is used,
        // which is bit-for-bit identical to the v1.4.3 behavior. This
        // makes Phase 1 a zero-visible-change refactor — operators only
        // see different visuals after they explicitly opt in. They can
        // also flip back to the classic path live if the enhanced look
        // doesn't suit their CRT.
        //
        // Persisted in config/settings.json as display.enhanced_crt_enabled.
        //
        // Since the Tube engine this flag is DERIVED from crt_engine below
        // (true for Enhanced and Tube) and kept in step by set_crt_engine();
        // never assign it directly. It stays because the renderer and
        // main.cpp read it, and because a kiosk rolled back to an older
        // release knows only this key — Tube must read there as Enhanced.
        bool enhanced_crt_enabled = false;

        // The engine the user chose (see CrtEngine). Change it through
        // set_crt_engine() only. The board gate is NOT applied here: what
        // draws is effective_crt_engine(crt_engine, gate).
        CrtEngine crt_engine = CrtEngine::Classic;

        // The Tube engine's look and the rows moved on top of it. Kept (and
        // persisted as display.tube) whichever engine is chosen, so switching
        // away from Tube and back loses nothing.
        tube::TubeSetting tube;

        void set_crt_engine(CrtEngine engine) {
            crt_engine = engine;
            enhanced_crt_enabled = (engine != CrtEngine::Classic);
        }

        // Media Browser playback wood-frame toggle (v1.6.x).
        //   true  — wood-frame overlay stays visible during movie playback,
        //           and the video is inset 40 px on every side to fit
        //           cleanly INSIDE the frame's interior.
        //   false — wood-frame is hidden during playback and the movie
        //           fills the whole 1280×720 framebuffer (the same look
        //           operators saw before the Marquee redesign added the
        //           wood-frame asset).
        // Default true matches the visual intent of the Marquee design.
        // The toggle row lives in MovieSettings → Library, alongside
        // Quality preference / Auto-grab on add. Persisted in
        // config/settings.json as display.mb_playback_show_frame.
        bool mb_playback_show_frame = true;
        std::size_t marquee_frame_index = 0;

        const MarqueeFrame& marquee_frame() const {
            return kMarqueeFrames[marquee_frame_index];
        }

        void next_marquee_frame() {
            marquee_frame_index = (marquee_frame_index + 1) % kMarqueeFrames.size();
        }

        // Media Browser CRT-overlay intensities — independent from the
        // kiosk's main-menu values above. Each one mirrors the
        // corresponding scanline/warmth/etc. field semantically and is
        // written by the MB Settings → "CRT overlay" rows. Defaults are
        // 0 so a brand-new Pi has zero overlay on the Marquee menus
        // until the operator dials them in. On upgrade, settings_persistence
        // load falls back to inheriting the kiosk values when the
        // mb_* keys aren't present in settings.json yet — that way an
        // upgrading operator doesn't see a sudden visual regression
        // on their MB menus the first frame after install.
        //
        // CRT effects on MB menus go through the legacy procedural
        // overlay path (render_crt_effects), called from main.cpp's
        // MB render block AFTER the per-frame value-swap that
        // temporarily aliases mb_* into the kiosk fields the
        // renderer reads. The swap is per-frame, scoped, and
        // restores the kiosk values right after render — so the
        // home-menu UI never sees the MB values.
        //
        // Persisted in config/settings.json as display.mb_<name>.
        float mb_scanline_intensity   = 0.0f;
        float mb_warmth_intensity     = 0.0f;
        float mb_glow_intensity       = 0.0f;
        float mb_rgb_mask_intensity   = 0.0f;
        float mb_bloom_intensity      = 0.0f;
        float mb_interlacing_intensity = 0.0f;
        float mb_flicker_intensity    = 0.0f;

        // Media Browser Library overlay (v1.6.x). Two enums + two
        // fields capture the operator's chosen sort + filter for the
        // Library grid. The slide-in overlay (BTN4 on LibraryScreen)
        // writes these; LibraryScreen::rebuild_view() reads them on
        // every entry to apply the chosen ordering / subset.
        // Persisted to config/settings.json as
        //   display.mb_library_sort   (string: "recent"/"title"/"year"/"size")
        //   display.mb_library_filter (string: "all"/"unwatched"/"missing_files"/"recently_added")
        // Defaults match what an operator sees on a fresh kiosk.
        enum class MbLibrarySort {
            Recent = 0,
            Title  = 1,
            Year   = 2,
            Size   = 3,
        };
        enum class MbLibraryFilter {
            All            = 0,
            Unwatched      = 1,  // Placeholder until watched-history lands.
            MissingFiles   = 2,
            RecentlyAdded  = 3,
        };
        MbLibrarySort   mb_library_sort   = MbLibrarySort::Recent;
        MbLibraryFilter mb_library_filter = MbLibraryFilter::All;

        // Media Browser Discover tab filters (Popular + TopRated).
        // Persisted to config/settings.json under the display.mb_popular_*
        // and display.mb_toprated_* keys. Defaults represent "no filter
        // applied" — a fresh kiosk shows unfiltered Popular/TopRated results
        // exactly as TMDB returns them. The filter overlay (BrowseScreen)
        // writes these fields; BrowseScreen::fetch_page() reads them to
        // build the TMDB query parameters on every page load.
        enum class MbDecade : uint8_t {
            Any     = 0,
            D2020s  = 1,
            D2010s  = 2,
            D2000s  = 3,
            D1990s  = 4,
            D1980s  = 5,
            D1970s  = 6,
            Classic = 7,  // pre-1970
        };

        enum class MbMinRating : uint8_t {
            Any   = 0,
            Six   = 1,
            Seven = 2,
            Eight = 3,
        };

        enum class MbRuntime : uint8_t {
            Any          = 0,
            Under90      = 1,
            Range90To120 = 2,
            Range2To3Hr  = 3,
            Over3Hr      = 4,
        };

        enum class MbLanguage : uint8_t {
            Any      = 0,
            English  = 1,
            Japanese = 2,
            French   = 3,
            Spanish  = 4,
            Korean   = 5,
            Italian  = 6,
            German   = 7,
            Hindi    = 8,
            Mandarin = 9,
        };

        enum class MbDiscoverSort : uint8_t {
            Popularity     = 0,
            TopRated       = 1,
            MostVoted      = 2,
            RecentRelease  = 3,
        };

        // One tab's discover filter, for one mode. Aggregate on purpose so
        // the four defaults below can be written as brace-init.
        struct MbFilterSet {
            uint32_t       genre_mask = 0;
            MbDecade       decade     = MbDecade::Any;
            MbMinRating    min_rating = MbMinRating::Any;
            MbRuntime      runtime    = MbRuntime::Any;
            MbLanguage     language   = MbLanguage::Any;
            MbDiscoverSort sort       = MbDiscoverSort::Popularity;
        };

        // Which media the Marquee content tabs (Popular / Top Rated / For
        // You) are browsing. Persisted as display.mb_mode; toggled from the
        // filter overlay's MODE row. Library and Queue ignore it by design.
        enum class MbMode : uint8_t { Movies = 0, Tv = 1 };
        // The two chart tabs that own persisted filter state. For You keeps
        // none, in either mode, so it deliberately has no value here.
        enum class MbChartTab : uint8_t { Popular = 0, TopRated = 1 };

        MbMode mb_mode = MbMode::Movies;

        // [mode][tab]. Popular and Top Rated each keep two independent
        // filter sets keyed by mode, so toggling mode swaps sets without
        // clearing either. Genre masks index DIFFERENT catalogs per mode
        // (TMDB's movie and TV genre id spaces differ), which is exactly why
        // the two modes must not share storage. Index via mb_filter().
        MbFilterSet mb_filters[2][2] = {
            /* Movies */ {
                MbFilterSet{},
                MbFilterSet{0, MbDecade::Any, MbMinRating::Any, MbRuntime::Any,
                            MbLanguage::Any, MbDiscoverSort::TopRated},
            },
            /* Tv */ {
                MbFilterSet{},
                MbFilterSet{0, MbDecade::Any, MbMinRating::Any, MbRuntime::Any,
                            MbLanguage::Any, MbDiscoverSort::TopRated},
            },
        };

        MbFilterSet& mb_filter(MbMode m, MbChartTab t) {
            return mb_filters[static_cast<int>(m)][static_cast<int>(t)];
        }
        const MbFilterSet& mb_filter(MbMode m, MbChartTab t) const {
            return mb_filters[static_cast<int>(m)][static_cast<int>(t)];
        }

        // Helper to cycle intensity: OFF -> Low (0.25) -> Medium (0.50) -> High (0.75) -> OFF.
        //
        // The four steps are clean fractions (0, 1/4, 1/2, 3/4) so the
        // mental model is "off / quarter / half / three-quarters". The
        // shader's effects are designed to be subtle at 0.25, comfortable
        // at 0.50, and clearly CRT-like at 0.75.
        //
        // Float-fuzz tolerances on each comparison absorb the noise that
        // JSON deserialization introduces (e.g. 0.30 round-trips back as
        // 0.30000001192092896) and also catch operators upgrading from
        // older settings.json files with the previous 0.15/0.30/0.50
        // cycle values — a few clicks rolls them onto the new clean
        // values without leaving them stranded mid-tier.
        //
        // Pair this with intensity_to_label() in settings_menu.cpp; the
        // label thresholds are placed at the midpoints between adjacent
        // cycle values (0.05, 0.375, 0.625) so cycle output always lands
        // in its correct bucket.
        void cycle_setting(float& setting) {
            if (setting <= 0.05f) setting = 0.25f;        // OFF (or near-zero)  → Low
            else if (setting <= 0.32f) setting = 0.50f;  // ≤Low-ish (incl legacy 0.15/0.30) → Medium
            else if (setting <= 0.55f) setting = 0.75f;  // ≤Medium-ish (incl legacy 0.50)   → High
            else setting = 0.0f;                          // High (or above) → OFF
        }
        
        // Cycle display mode: CRT_NATIVE <-> MODERN_TV
        void cycle_mode() {
            mode = (mode == DisplayMode::CRT_NATIVE) 
                   ? DisplayMode::MODERN_TV 
                   : DisplayMode::CRT_NATIVE;
        }
        
        // Get mode name for display
        std::string get_mode_name() const {
            return (mode == DisplayMode::CRT_NATIVE) ? "CRT Native" : "Modern TV";
        }
    } display_settings;
    
    // Audio settings for output selection and game volume
    struct AudioSettings {
        AudioOutput output = AudioOutput::AUTO;  // Default to auto
        float retroarch_volume_offset_db = 0.0f; // -12 to 0, applied to game volume

        // True when this board has a 3.5mm analog jack. Set from
        // platform::PlatformProfile at startup — Pi 4B has the jack,
        // Pi 5 does not, so Headphone is hidden from the cycle there.
        bool analog_audio_available = true;

        // Next value in the Settings-menu cycle, skipping HEADPHONE on
        // boards without an analog jack.
        static AudioOutput next_output(AudioOutput cur, bool analog_available) {
            switch (cur) {
                case AudioOutput::AUTO:
                    return AudioOutput::HDMI;
                case AudioOutput::HDMI:
                    return analog_available ? AudioOutput::HEADPHONE
                                            : AudioOutput::AUTO;
                case AudioOutput::HEADPHONE:
                    return AudioOutput::AUTO;
            }
            return AudioOutput::AUTO;
        }

        // Reconcile a loaded settings.json value with the actual board:
        // a stale "headphone" preference on a jack-less board becomes
        // AUTO (which resolves to HDMI) instead of pointing at a sink
        // that will never exist.
        void sanitize_for_platform(bool analog_available) {
            analog_audio_available = analog_available;
            if (!analog_available && output == AudioOutput::HEADPHONE) {
                output = AudioOutput::AUTO;
            }
        }
        
        // Get output name for display
        std::string get_output_name() const {
            switch (output) {
                case AudioOutput::AUTO: return "Auto";
                case AudioOutput::HDMI: return "HDMI";
                case AudioOutput::HEADPHONE: return "Headphone";
                default: return "Auto";
            }
        }
        
        // PulseAudio routing for the current output setting. Defined in
        // app/audio_router.cpp, which owns every pactl call (bounded — these
        // run on the render thread) and is unit-tested with a fake runner.
        //
        // resolve_output_sink(): the sink this setting maps to among the
        // sinks that actually exist on this board — names embed SoC bus
        // addresses that differ between Pi 4 and Pi 5 (and USB DACs), so
        // nothing is hardcoded. "" when PulseAudio is unreachable.
        //
        // apply_output(): make that sink the default and move every live
        // stream onto it. Returns the sink applied ("" = none usable, the
        // default left alone).
        std::string resolve_output_sink() const;
        std::string apply_output() const;
        
        // Get volume offset label for display
        std::string get_volume_offset_label() const {
            if (retroarch_volume_offset_db >= 0.0f) return "Normal";
            else if (retroarch_volume_offset_db >= -4.0f) return "Quiet (-3dB)";
            else if (retroarch_volume_offset_db >= -7.0f) return "Quieter (-6dB)";
            else return "Much Quieter (-12dB)";
        }
        
        // Cycle through volume offset options
        void cycle_volume_offset() {
            if (retroarch_volume_offset_db >= 0.0f) retroarch_volume_offset_db = -3.0f;
            else if (retroarch_volume_offset_db >= -4.0f) retroarch_volume_offset_db = -6.0f;
            else if (retroarch_volume_offset_db >= -7.0f) retroarch_volume_offset_db = -12.0f;
            else retroarch_volume_offset_db = 0.0f;
        }
        
        // Cycle through audio output options (and apply — audio_router.cpp)
        void cycle_output();
    } audio_settings;
    
    // Detected board profile (Pi 4B vs Pi 5) — set once at startup in
    // main.cpp before settings are sanitized; read wherever behavior
    // must branch on the actual hardware (audio gating, RetroArch
    // launch contract).
    platform::PlatformProfile platform_profile;

    // Tube live tuning (op log progress, Degauss presses) and the renderer-ready
    // gate. Ask app::tube_offered(state), which ANDs this flag with the board
    // gate above; production never changes the flag from kTubeRendererReady
    // (true): only tests close it.
    TubeLiveState tube_live;
    bool tube_renderer_ready = kTubeRendererReady;
    TubeRenderStatus tube_render;

    // Available bezels (loaded from bezels.json)
    std::vector<BezelInfo> available_bezels;

    AppState()
        : selected_index(0),
          original_volume(100.0),
          current_playlist_index(-1),
          current_item_index(-1),
          last_advanced_item_index(-1),
          last_advanced_duration(0.0),
          loop(false),
          playlist_loop(true),
          shuffle(false),
          master_shuffle_active(false),
          sample_mode_active(false),
          settings_menu(nullptr),
          fade_duration(300),
          fade_target_ui_visible(false),
          is_fading(false),
          showing_intro_video(false),
          intro_ready(false),
          intro_complete(false),
          intro_fading_out(false)
    {
        // Atomic members are already initialized inline
        // Initialize default display settings
        display_settings.scanline_intensity = 0.1f;
    }
    
    // Wi-Fi State
    struct WifiState {
        bool enabled = true;
        bool scanning = false;
        std::vector<utils::WifiNetwork> scan_results;
        std::string status_message;
    } wifi_state;
    
    // Address the Phone Remote pairing QR should point at. Refreshed when
    // the pairing screen opens, because the QR is only valid for the ~2
    // minutes the code lives and the box may have changed IP since boot.
    // Empty lan_ip falls back to <hostname>.local — see ui/pairing_url.h.
    std::string lan_ip;
    std::string hostname;

    // How many playlist rows the renderer is currently showing on screen.
    // Computed per-frame in render_playlist_list from height_ + item_height
    // and written here so main.cpp's input handler scrolls only when the
    // selection actually goes off-screen. Default 8 matches the established
    // CRT layout — the renderer overwrites this on every frame anyway.
    int playlist_max_visible = 8;
    
    // Virtual Keyboard
    ui::VirtualKeyboard* keyboard = nullptr; // pointer to keyboard instance (owned by main/renderer or here?) 
    // Better to let AppState own it or main. Let's make it a pointer managed by main, 
    // or include the header and make it a member. Header inclusion is cleaner for usage.
    // For now, pointer to avoid header dependency hell in this header 
    // (forward declared above).
};

// Whether Tube may be offered anywhere: the Pi 5 board gate AND the renderer
// built in. Every Tube decision (menu rows, the engine cycle, Degauss, the web
// tab, applying live ops) takes this, never the profile field directly.
inline bool tube_offered(const AppState& s) noexcept {
    return s.platform_profile.tube_crt_engine && s.tube_renderer_ready;
}

// Whether a film can be drawn FULL-SCREEN in this configuration at all: only the
// Channel Guide menu style shows films full-screen (app::movie_full_screen requires it
// first; in the List style every film plays in the 4:3 picture). The one predicate for
// "films can be full-screen here".
inline bool full_screen_films_possible(const AppState& s) noexcept {
    return s.display_settings.menu_style == MenuStyle::ChannelGuide;
}

// Why Tube is not offered, for the status file and the web: "" when it is,
// "needs_pi5" when the board gate is closed, otherwise "not_ready".
inline std::string_view tube_not_offered_reason(const AppState& s) noexcept {
    if (tube_offered(s)) return "";
    if (!s.platform_profile.tube_crt_engine) return "needs_pi5";
    return "not_ready";
}

} // namespace app
