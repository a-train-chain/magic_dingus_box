#pragma once

#include <cstdint>
#include <atomic>
#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include <memory>
#include <string_view>
#include <unordered_map>
#include "theme.h"               // For Color type
#include "ui_batch.h"
#include "pairing_screen_renderer.h"  // For PairedDevice
#include "../tube/tube_frame_class.h"  // TubeStatus::cls
#include "../tube/tube_programs.h"     // tube::YieldDecision
#include "../video/picture_placement.h" // video::IRect (the tube's picture)

namespace tube {
class FrameDriver;
}

namespace ui {
class TubeRenderer;
class Theme;
class FontManager;
class ControllerWizard;
class PairingScreen;
class SettingsMenuManager;
class VirtualKeyboard;
struct GuideView;
}

namespace app {
struct Playlist;
struct AppState;
}

#ifdef MEDIA_BROWSER_ENABLED
namespace media_browser {
class ArtworkCache;
}
#endif

namespace ui {

class Renderer {
    // Toast overlay needs access to private drawing helpers (draw_quad,
    // draw_text, draw_line) and to theme_/body_font_manager_ for measuring
    // and styling its centered panel. Kept as a friend to avoid widening
    // the public Renderer API for a single overlay primitive.
    // Note: Toast is always compiled (Wi-Fi connection feedback in settings_menu
    // uses it regardless of ENABLE_MEDIA_BROWSER), so the friend is unconditional.
    friend class Toast;

public:
    Renderer(uint32_t width, uint32_t height);
    ~Renderer();

    // Initialize renderer (load fonts, set up GL state)
    // title_font_path: Zen Dots for title/heading
    // body_font_path: Mono font for body text
    bool initialize(const std::string& title_font_path, const std::string& body_font_path);
    
    // Set UI alpha (0.0 = fully transparent, 1.0 = fully opaque)
    void set_ui_alpha(float alpha) { ui_alpha_ = alpha; }

    // ── UI draw-call batching (MDB_BATCH_UI; ui/ui_batch.h) ──────────
    // Inside a BatchScope, draw_quad / draw_text / draw_line /
    // draw_textured_quad / mb_fill_* accumulate into one CPU vertex batch
    // that is submitted in a single draw when it must be: texture change,
    // any non-batched GL work in the renderer (every such site calls
    // flush_ui_batch() first), or the end of the outermost scope. Outside
    // a scope every primitive is submitted at once. Draw order is exactly
    // the immediate path's. MDB_BATCH_UI=0 (read once at construction)
    // restores the immediate path for A/B comparison.
    class BatchScope {
    public:
        explicit BatchScope(Renderer& r) : r_(r) { ++r_.batch_scope_depth_; }
        ~BatchScope() {
            if (--r_.batch_scope_depth_ == 0) r_.flush_ui_batch();
        }
        BatchScope(const BatchScope&) = delete;
        BatchScope& operator=(const BatchScope&) = delete;

    private:
        Renderer& r_;
    };
    // Submits pending batched geometry (no-op when empty). Public so the
    // main loop can flush before GL work of its own.
    void flush_ui_batch();
    bool ui_batching_enabled() const { return batch_enabled_; }
    // UI renderer glDrawArrays calls since the last take — per-frame
    // accounting for the journal (and the batching A/B).
    uint64_t take_ui_draw_calls() {
        const uint64_t n = ui_draw_calls_;
        ui_draw_calls_ = 0;
        return n;
    }
    uint64_t ui_draw_calls() const { return ui_draw_calls_; }

    // Current content viewport dimensions — the logical coordinate
    // space the projection matrix is set up for. Differs from the
    // HDMI mode size when set_content_viewport() has narrowed the
    // visible area (e.g., 960×720 inside 1280×720 for Modern TV's
    // 4:3 letterbox, or 640×480 for CRT_NATIVE). Overlay code
    // (Toast, error banner, anything centered or coordinate-aware)
    // should call these instead of using `mode.width/height`,
    // otherwise the overlay's logical coordinates project past the
    // visible area and the operator sees a partially-clipped panel
    // in the corner of the screen.
    int get_width() const { return static_cast<int>(width_); }
    int get_height() const { return static_cast<int>(height_); }
    
    // Render UI overlay.
    //
    // Non-const because the renderer publishes back computed layout
    // state (e.g., state.playlist_max_visible) so the input handler
    // in main.cpp can scroll only when the selection actually goes
    // off-screen for the current viewport size, instead of using a
    // hardcoded CRT-tuned row count.
    void render(app::AppState& state);

    // Channel Guide style: the guide main.cpp laid out for this frame
    // (ui/channel_guide_view.h), painted by render(state) in place of the
    // playlist list; nullptr when the guide is not painted this frame
    // (app::guide_painted). Set before every render(); the view must stay
    // alive until that render returns. In List style it is never read.
    void set_channel_guide(const GuideView* view) { channel_guide_ = view; }

    // Render loading overlay
    void render_loading_overlay(const app::AppState& state);

#ifdef MEDIA_BROWSER_ENABLED
    // Task 18: minimal public drawing primitives that Media Browser screens
    // use to compose their own layouts (poster grids, category strips,
    // outlines, etc.). These are thin wrappers over the private draw_*
    // helpers, intentionally kept scoped to MEDIA_BROWSER_ENABLED so the
    // rest of the renderer API stays unchanged.
    void mb_fill_background();                           // Full-screen dark overlay
    void mb_fill_rect(float x, float y, float w, float h,
                      const ui::Color& color, float alpha_multiplier = 1.0f);
    void mb_stroke_rect(float x, float y, float w, float h, float thickness,
                        const ui::Color& color, float alpha_multiplier = 1.0f);
    // Draw a filled 5-point star centered at (cx, cy) with `outer_r` as the
    // bounding-circle radius. Inner radius is auto-derived to give classic
    // star proportions. Used by DetailScreen for the rating indicator so we
    // don't depend on the font shipping the U+2605 codepoint.
    void mb_fill_star(float cx, float cy, float outer_r,
                      const ui::Color& color, float alpha_multiplier = 1.0f);
    void mb_draw_text(const std::string& text, float x, float baseline_y,
                      int font_size, const ui::Color& color,
                      float alpha_multiplier = 1.0f);
    int  mb_text_width(const std::string& text, int font_size);
    int  mb_text_baseline(int font_size);
    // Retro-styled section headers and titles use the Zen Dots title font,
    // which is the same family the home-menu/playlist UI draws "Playlists"
    // and the product wordmark in. Body text stays on the body font.
    void mb_draw_title_text(const std::string& text, float x, float baseline_y,
                            int font_size, const ui::Color& color,
                            float alpha_multiplier = 1.0f);
    int  mb_title_text_width(const std::string& text, int font_size);
    int  mb_title_text_baseline(int font_size);
    // Stroke a single-pixel-thick line for underlines / section dividers —
    // the home menu uses these for the title and "Playlists" header.
    void mb_draw_line(float x1, float y1, float x2, float y2,
                      float thickness, const ui::Color& color,
                      float alpha_multiplier = 1.0f);
    // Filled triangle (3 vertices). Used for the blinking ◂ selection
    // marker next to focused buttons, matching the playlist-cursor idiom.
    void mb_fill_triangle(float x1, float y1, float x2, float y2,
                          float x3, float y3, const ui::Color& color,
                          float alpha_multiplier = 1.0f);
    const ui::Theme& mb_theme() const { return *theme_; }

    // Draw a poster at the given rect. If the ArtworkCache has a texture
    // for `url`, draws a textured quad; otherwise draws `fallback_tint`
    // as a filled rect AND enqueues the URL for background fetching.
    // Idempotent — safe to call every frame for the same URL.
    void mb_draw_poster_or_tint(const std::string& url,
                                float x, float y, float w, float h,
                                const ui::Color& fallback_tint,
                                float alpha_multiplier = 1.0f);

    // Like mb_draw_poster_or_tint but PRESERVES the image's native aspect
    // ratio. Letterboxes (top/bottom bars) or pillarboxes (left/right bars)
    // the texture inside (x, y, w, h), filling the empty space with a dim
    // copy of fallback_tint so the slot is still visually anchored. If the
    // poster is not yet loaded, fills the entire slot with fallback_tint.
    void mb_draw_poster_fit(const std::string& url,
                            float x, float y, float w, float h,
                            const ui::Color& fallback_tint,
                            float alpha_multiplier = 1.0f);

    // Called once per frame from the main loop. Drains any completed
    // background fetches and performs the GL uploads. Must run on the
    // GL-owning thread.
    // Returns the number of textures uploaded (the redraw gate draws a
    // frame when posters land).
    std::size_t pump_artwork();

    // Called at the start of every DRAWN Media Browser frame (never on a
    // frame the redraw gate skips). Drives the artwork cache's on-screen
    // eviction protection: posters drawn this or last frame are never
    // evicted, so a visible set larger than the budget overshoots instead
    // of thrashing. See ArtworkCache::begin_frame().
    void begin_artwork_frame();

    // Renders the same seek bar overlay the main UI draws during scrubs.
    // The Media Browser's PlaybackScreen calls this so its scrub feedback
    // is visually identical to the kiosk's playlist scrubbing — same
    // colors, same position, same fade behavior. Reads
    // state.show_seek_bar / state.seek_bar_timer / state.get_position() /
    // state.get_duration(), all of which are already populated by the
    // controller and the screen's own input handler.
    void mb_render_seek_bar(const app::AppState& state);

    // Bind the UI shader program, enable alpha blending, and set the
    // screenSize uniform. Required before calling any of the mb_*
    // drawing helpers (mb_fill_rect, mb_draw_text, etc.) when the
    // caller cannot rely on render(state) having run first.
    //
    // Why this exists: render(state) does the same setup at the top of
    // its body (the "CRITICAL: Reset OpenGL state after mpv renders"
    // block), but the Media Browser dispatcher in main.cpp skips
    // render(state) entirely when current_screen == MediaBrowser. That
    // skip leaves whatever shader gst_renderer.render() most recently
    // bound (a YUV→RGB sampler) as the active program — so all
    // subsequent draw_quad / draw_text calls silently bind uniforms on
    // the wrong program and the geometry renders as garbage (or not at
    // all). PlaybackScreen, where gst_renderer runs every frame just
    // before the MB dispatch, was the worst-affected path: scrub
    // overlay draws were invisible and the Detail screen on exit
    // showed only fragments of the last video frame ("green rectangle
    // upper-right"). Calling this from the MB dispatch path guarantees
    // the UI shader is bound before any MB screen renders.
    void mb_begin_2d_state();
#endif
    
    // Render CRT effects (scanlines, warmth, glow, etc.)
    // scanlines_enabled: if true, scanlines are rendered (based on settings), otherwise forced off
    //
    // In the legacy path this draws a procedural alpha-blended overlay.
    // In the enhanced path (begin_scene_fbo returned true), this becomes a
    // no-op — the effects are deferred to end_scene_fbo_and_composite
    // where the shader has direct access to the scene texture.
    void render_crt_effects(const app::AppState& state, bool scanlines_enabled);

    // ----- Enhanced CRT pipeline (Phase 1: render-to-FBO + composite) -----
    //
    // The enhanced pipeline routes the kiosk's video+UI into an offscreen
    // RGBA8 texture (the "scene FBO"), then composites that texture back
    // to the default framebuffer through a shader that can sample the
    // scene pixels directly. This is the substrate for higher-fidelity
    // CRT effects (Lottes mask, brightness-modulated scanlines, color
    // matrix, halation) that are impossible to express as a procedural
    // alpha-blend overlay because they need to react to the underlying
    // pixel content.
    //
    // Lifecycle:
    //   - begin_scene_fbo() — call after clearing the default framebuffer
    //     and computing letterbox/viewport math, BEFORE video/UI render.
    //     Returns true if it actually bound the FBO; the caller MUST then
    //     call end_scene_fbo_and_composite() before the bezel/toast pass.
    //     Returns false in any of these cases (then caller behaves
    //     exactly like the legacy path):
    //       * enhanced_crt_enabled flag is off in settings
    //       * the Media Browser screen is active (its content is 16:9
    //         and the CRT effects are intentionally main-UI only)
    //       * all 7 effect intensities are 0 (no point paying FBO cost)
    //       * FBO creation failed (e.g. driver out of memory)
    //   - end_scene_fbo_and_composite() — call after ui_renderer.render(),
    //     before bezel/toast. Pairs with begin_scene_fbo. Safe no-op when
    //     begin_scene_fbo returned false.
    bool begin_scene_fbo(const app::AppState& state);
    void end_scene_fbo_and_composite(const app::AppState& state);

    // Render error overlay banner
    void render_error_overlay(const app::AppState& state);

    // Cleanup
    void cleanup();
    
    // Reset GL resources after external context takeover (e.g., RetroArch)
    // This invalidates current GL resources and triggers re-creation on next render
    void reset_gl();
    
    // Bezel management for Modern TV mode
    bool load_bezel(const std::string& path);  // Load bezel texture from file
    void render_bezel();  // Render bezel overlay (fullscreen)

    // Fullscreen black quad at `alpha` — the menu fade-up after a game.
    // Fullscreen like render_bezel (original_width_/original_height_, not the
    // possibly-letterboxed content viewport); caller sets glViewport first.
    void render_post_game_fade(float alpha);

    // Phase of the main menu's selected-row indicator blink: increments
    // every 500 ms, indicator drawn on even phases. Public so the main
    // loop's redraw gate (app/redraw_gate.h) can redraw the otherwise
    // static menu exactly when the blink flips, and not in between.
    int64_t main_menu_blink_phase(std::chrono::steady_clock::time_point now) const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   now - blink_epoch_).count() / 500;
    }

    // Pin the CRT shaders' time to one interlace field for the next frames
    // (ui::crt_field_time), or -1 to follow the wall clock
    // (ui::crt_shader_time). The main loop pins it while the redraw gate
    // draws the static CRT menu at field rate (30 fps), so every drawn
    // frame shows the opposite field (ui::crt_render_field).
    void set_crt_field_override(int64_t field) { crt_field_override_ = field; }

    // ----- The Tube CRT engine (ui/tube_renderer.h, tube/tube_driver.h) -----
    //
    // enable_tube() makes the TubeRenderer and its FrameDriver. main() calls it
    // once, after the platform profile is known and before the main loop, ONLY
    // when app::tube_offered(state) (a Pi 5, not under the pi4 policy override);
    // the gate cannot change while the kiosk runs. Without it every method here is
    // a no-op, tube_status() reports "not drawing" and begin_scene_fbo /
    // end_scene_fbo_and_composite take the Classic/Enhanced path. With it, nothing
    // is built or drawn unless the effective engine is Tube.
    void enable_tube();
    //
    // A Tube frame: the effective engine is Tube (app::effective_crt_engine with
    // app::tube_offered), the Media Browser does not own the screen, the guard did
    // not trip ("build_hung"), and the look does not YIELD this picture to Enhanced
    // (tube::tube_yields_to_enhanced: a full-screen film it cannot afford even after
    // dropping afterglow and glow; owner's decision 2026-11-15). A yielded picture is
    // handed over exactly like a Media Browser frame - the tube stops drawing, its
    // targets go, its programs stay, no warm-up on the way back - and the Enhanced
    // composite draws it under its own gates (1 and 4), as if the engine were Enhanced. It draws through the scene FBO even with
    // every Enhanced slider at 0 (Enhanced's gates 1 and 4 do not apply), and
    // when TubeRenderer::composite() cannot draw the frame, the Enhanced composite
    // draws it, as for any other engine.
    //
    // The picture: the content rectangle (video::content_rects().content,
    // top-left-origin framebuffer px) and whether the output is CRT Native. Stores
    // two values; main.cpp sets it every iteration before tube_status().
    // `full_screen_film`: app::movie_full_screen, the fact content_rects was given; only
    // an actual full-screen film can yield to Enhanced (tube::tube_yields_to_enhanced).
    void set_tube_picture(video::IRect content, bool crt_native, bool full_screen_film) {
        tube_picture_ = content;
        tube_crt_native_ = crt_native;
        tube_full_screen_film_ = full_screen_film;
    }
    // The loop's clock for this iteration, in seconds (the iteration's
    // steady_clock time point), so the composite's FrameDriver::frame() and
    // mean_due() read the same clock tube_status()'s peek() did.
    void set_tube_clock(double now_seconds) { tube_now_ = now_seconds; }
    // After a stretch in which the tube did not draw with the engine still Tube
    // (the Media Browser had the screen; the web's op log is applied meanwhile),
    // the first iteration that would draw it re-baselines the degauss counter
    // (FrameDriver::skip_degauss_to): a press made while nothing showed it is
    // dropped, not fired unprompted later. main.cpp calls it every iteration,
    // BEFORE tube_status(), so peek() agrees with the frame. A no-op otherwise.
    // (A game is not such a stretch: the loop does not run during it, so a press
    // made then is applied after the return and degausses then, like any press.)
    void skip_missed_tube_degauss(const app::AppState& state);
    struct TubeStatus {
        bool drawing = false;
        tube::FrameClass cls = tube::FrameClass::Lean60;
        bool moving = false;
        tube::Picture picture{0.0, 0.0, false};   // what the tube draws into (app::tube_not_drawn)
        bool yielding = false;   // not drawing because this picture is yielded to Enhanced
    };
    // Whether the tube draws this iteration (a Tube frame as above, and
    // TubeRenderer::available()), and its frame class and motion from
    // FrameDriver::peek() - const: advances nothing. Not drawing: the defaults.
    TubeStatus tube_status(const app::AppState& state, double now_seconds) const;
    // "" | "build_hung" | "build_failed" (TubeRenderer::unavailable_reason()).
    std::string_view tube_unavailable_reason() const;
    // Right after READY=1 (the watchdog runs from there): no program is built
    // before it. Also reads the developer switch MDB_TUBE_VALIDATE here (once).
    void allow_tube_builds();

    // Marquee wood-grain frame — the "TV cabinet" outer 30px border.
    // Used ONLY when the kiosk is on Marquee (Media Browser) screens. Other
    // surfaces (main playlist, settings, RetroArch handoff) keep their
    // existing bezel — see the bezel_allowed gate in main.cpp render loop.
    //
    // load_marquee_frame() loads the tile texture once with GL_REPEAT wrap
    // mode so render_marquee_frame() can tile it across the four border
    // strips by overshooting UV coordinates beyond [0, 1].
    bool load_marquee_frame(const std::string& path);
    void render_marquee_frame();
    bool has_marquee_frame() const { return marquee_frame_texture_id_ != 0; }
    
    // Set content viewport dimensions for Modern TV mode (4:3 pillarboxing)
    // This affects the projection matrix used for rendering
    void set_content_viewport(int width, int height);
    void reset_content_viewport();  // Reset to full screen dimensions
    void resize_screen(uint32_t width, uint32_t height);

    // Tell the renderer the actual default-framebuffer size (the HDMI
    // mode the kiosk is outputting at). Distinct from resize_screen(),
    // which sets the *logical* UI canvas — in CRT_NATIVE the logical
    // canvas is forced to 640×480 for chunky text/layout but the HDMI
    // framebuffer is still 1280×720 (or whatever EDID negotiated).
    //
    // Used by the enhanced CRT pipeline to (a) size the scene FBO to
    // match the framebuffer so no bilinear upscale is needed and
    // (b) composite back to the full framebuffer instead of a
    // logical-canvas-sized region in the bottom-left corner. Without
    // this call the enhanced pipeline falls back to logical-canvas
    // dimensions, which produces correct output only when logical ==
    // framebuffer (i.e., Modern TV).
    void set_framebuffer_size(uint32_t width, uint32_t height);

#ifdef MEDIA_BROWSER_ENABLED
    // Public accessor for the artwork cache. Lazy first-use init so the
    // background fetcher thread doesn't start unless the Media Browser
    // is actually used. main.cpp calls this to drive pause()/resume()
    // around movie playback (I/O contention guard for GStreamer).
    media_browser::ArtworkCache& artwork_cache();

    // True once the lazy artwork cache exists. Lets the game-launch path
    // clear poster textures without constructing a cache (and its disk
    // recount + fetcher thread) on kiosks that never opened the MB.
    bool artwork_cache_initialized() const { return artwork_cache_ != nullptr; }
#endif

private:
    // Epoch of main_menu_blink_phase(). A member (was a function-local
    // static in render_playlist_list) so the redraw gate reads the same
    // phase the renderer draws.
    std::chrono::steady_clock::time_point blink_epoch_ =
        std::chrono::steady_clock::now();
    // See set_crt_field_override(); -1 = wall clock.
    int64_t crt_field_override_ = -1;
    float crt_time_uniform(std::chrono::steady_clock::time_point now) const;

    uint32_t width_;
    uint32_t height_;
    uint32_t original_width_;   // Store original screen dimensions for reset
    uint32_t original_height_;
    // Pillarboxed menus need title-safe space inside the rounded CRT glass.
    // This is measured on the logical UI canvas, independently of HDMI resolution.
    float menu_edge_padding() const { return width_ < original_width_ ? height_ * 0.045f : 0.0f; }
    float ui_alpha_;
    
    std::unique_ptr<Theme> theme_;
    std::unique_ptr<FontManager> title_font_manager_;  // Zen Dots for title/heading
    std::unique_ptr<FontManager> body_font_manager_;   // Mono for body text
    
    // GL state
    uint32_t shader_program_;
    // Cached uniform locations for the main UI shader. Looked up once per
    // link in compile_shaders() instead of a string-keyed
    // glGetUniformLocation per draw call — draw_quad hits these per quad
    // and draw_text PER GLYPH per frame (tens of thousands of driver
    // lookups/sec on the idle menu). Locations are only stable per program
    // object, so compile_shaders() re-caches them on every (re)link — this
    // covers the RetroArch-return reset_gl() path, which recompiles the
    // shaders and would invalidate stale locations.
    int32_t u_color_loc_ = -1;
    int32_t u_use_texture_loc_ = -1;
    int32_t u_screen_size_loc_ = -1;
    uint32_t crt_shader_program_;            // Legacy: procedural alpha-blend overlay
    uint32_t crt_composite_shader_program_;  // Enhanced: samples scene FBO + applies effects
    uint32_t vao_;
    uint32_t vbo_;

    // Reused vertex scratch for draw_text — cleared (never freed) each
    // call. draw_text is on the hottest render path (100+ calls per
    // populated frame at 60 Hz); a per-call std::vector here was a
    // malloc/free every call. Not re-entrant, so one buffer is safe.
    std::vector<float> text_scratch_verts_;

    // ── UI batching (renderer_batch.cpp, ui/ui_batch.h) ──────────────
    // batch_enabled_: MDB_BATCH_UI, read once in the constructor; false =
    // the immediate path (one draw per primitive), kept for A/B.
    bool batch_enabled_ = true;
    int batch_scope_depth_ = 0;
    UiBatch batch_;
    uint32_t batch_program_ = 0;
    uint32_t batch_vao_ = 0;
    uint32_t batch_vbo_ = 0;
    uint32_t white_tex_ = 0;  // 1x1 white RGBA: solids when no atlas is current
    int32_t batch_u_screen_size_loc_ = -1;
    int32_t batch_u_tex_loc_ = -1;
    uint64_t ui_draw_calls_ = 0;
    bool init_batch_gl();
    void destroy_batch_gl();
    // Texture + UV a solid fill should sample to join the pending batch.
    uint32_t solid_texture(float& u, float& v) const;
    bool is_atlas_texture(uint32_t tex) const;
    // Before appending geometry that samples `tex`.
    void batch_reserve(uint32_t tex) {
        if (batch_.needs_flush_for(tex)) flush_ui_batch();
    }
    // After appending: outside any BatchScope a primitive is submitted at
    // once, exactly like the immediate path.
    void batch_done() {
        if (batch_scope_depth_ == 0) flush_ui_batch();
    }

    // Enhanced CRT pipeline — offscreen scene FBO state.
    //   scene_fbo_: GL framebuffer object name (0 when not yet created)
    //   scene_color_tex_: RGBA8 color attachment texture
    //   scene_fbo_width_/height_: cached creation size; if these don't
    //     match original_width_/height_ when begin_scene_fbo runs, the
    //     FBO is destroyed and recreated at the new size (handles
    //     resize_screen() after display reconnect)
    //   scene_fbo_active_: true between begin_scene_fbo and
    //     end_scene_fbo_and_composite. Read by render_crt_effects() to
    //     skip the legacy overlay pass while in enhanced mode.
    //   last_scanlines_enabled_: stashed by Renderer::render() so the
    //     deferred composite knows whether to draw scanlines (the
    //     "scanlines only when UI overlay is visible" rule).
    uint32_t scene_fbo_ = 0;
    uint32_t scene_color_tex_ = 0;
    uint32_t scene_fbo_width_ = 0;
    uint32_t scene_fbo_height_ = 0;
    bool scene_fbo_active_ = false;

    // The Tube engine (see set_tube_picture). Both null unless enable_tube() made
    // them (never on a box that is not offered the engine); every tube path below
    // starts with `if (!tube_)`.
    //   tube_scene_: the last begin_scene_fbo() began a Tube scene (called
    //     TubeRenderer::begin_scene); read by this frame's composite and, at the
    //     next begin_scene_fbo(), to notice the tube stopped (end_tube_scene).
    //   tube_engine_was_tube_: the engine was Tube on the last Tube scene and no
    //     drawn frame since had another engine (Media Browser frames do not
    //     count) - the first Tube scene after another engine starts the driver.
    //   tube_degauss_resync_: the tube stopped drawing with the engine still Tube
    //     (the Media Browser); the next iteration that would draw it skips any
    //     degauss asked for meanwhile (skip_missed_tube_degauss). Cleared there,
    //     and by start().
    //   tube_driver_ is declared BEFORE tube_ so it is destroyed AFTER it: the
    //     TubeRenderer's mean sink holds a raw pointer to the driver.
    std::unique_ptr<tube::FrameDriver> tube_driver_;
    std::unique_ptr<TubeRenderer> tube_;
    video::IRect tube_picture_{};
    bool tube_crt_native_ = false;
    double tube_now_ = 0.0;
    bool tube_scene_ = false;
    bool tube_engine_was_tube_ = false;
    bool tube_degauss_resync_ = false;
    // MDB_TUBE_VALIDATE=1 (developer switch, never on a customer's box): the
    // validation passes still owed, ONE per Tube frame so the loop pings the
    // watchdog between them - Shader decode, then Hardware decode when the context
    // has it. None: nothing owed (always, without the switch).
    enum class TubeValidate { None, Shader, Hardware };
    TubeValidate tube_validate_next_ = TubeValidate::None;
    bool tube_gl_live_ = false;            // the tube touched GL since its last release_gl()
    bool tube_frame_wanted(const app::AppState& state) const;
    // tube_frame_wanted() but for the yield: every other condition of a Tube frame.
    bool tube_engine_frame(const app::AppState& state) const;
    // Whether the current setting yields the current picture (tube_picture_, an actual
    // full-screen film) to Enhanced: tube::YieldDecision, the pure decision cached on
    // (setting, picture, film).
    bool tube_yields_now(const app::AppState& state) const;
    mutable tube::YieldDecision tube_yield_;
    bool tube_full_screen_film_ = false;
    bool tube_composite(const app::AppState& state);
    void release_tube_gl();
    bool last_scanlines_enabled_ = true;

    // Actual HDMI default-framebuffer size, set by set_framebuffer_size().
    // Defaults to 0/0 (unset) — if main.cpp ever fails to call the setter,
    // begin_scene_fbo / end_scene_fbo_and_composite fall back to using
    // original_width_/original_height_ (the pre-fix behavior, correct for
    // Modern TV, broken in bottom-left-corner way for CRT_NATIVE).
    uint32_t framebuffer_width_ = 0;
    uint32_t framebuffer_height_ = 0;

    // Phase 5 — halation/bloom downsample chain. Two intermediate
    // FBOs at 1/2 and 1/4 resolution feed a Kawase-style soft blur
    // that the main composite shader samples to add wide-radius
    // halation around bright pixels (modeling phosphor light bleed
    // on a real CRT).
    //
    // Lifecycle:
    //   - Lazily created on first use when bloomIntensity > 0.
    //   - Skipped entirely (no FBOs allocated, no passes run) when
    //     bloomIntensity == 0 — slider-OFF stays free.
    //   - Recreated on resize_screen() and reset_gl() through the
    //     same destroy/ensure pattern as the scene FBO.
    uint32_t bloom_a_fbo_ = 0;          // half-res FBO (1/2 in each axis)
    uint32_t bloom_a_tex_ = 0;
    uint32_t bloom_b_fbo_ = 0;          // quarter-res FBO (1/4 in each axis)
    uint32_t bloom_b_tex_ = 0;
    uint32_t bloom_a_width_ = 0;
    uint32_t bloom_a_height_ = 0;
    uint32_t bloom_b_width_ = 0;
    uint32_t bloom_b_height_ = 0;
    uint32_t bloom_downsample_shader_program_ = 0;
    
    // Logo
    uint32_t logo_texture_id_;
    int logo_width_;
    int logo_height_;
    
    // Bezel overlay
    uint32_t bezel_texture_id_ = 0;
    uint32_t marquee_frame_texture_id_ = 0;
    std::string marquee_frame_loaded_path_;
    int marquee_frame_tile_w_ = 0;
    int marquee_frame_tile_h_ = 0;
    int bezel_width_ = 0;
    int bezel_height_ = 0;
    std::string current_bezel_path_;
    // Paths whose last load FAILED. The success dedupe above requires a
    // live texture, so a missing bezel/marquee file used to re-probe the
    // disk (3 stat+open attempts) and print a stderr line on EVERY
    // frame, forever. Failure is sticky per path; cleared in reset_gl()
    // so a file that appears later (asset sync) gets one retry per
    // context rebuild.
    std::string failed_bezel_path_;
    std::string failed_marquee_path_;

    // Game thumbnail
    uint32_t thumbnail_texture_id_ = 0;

    // Async thumbnail decode. The PNG used to be stbi_load'ed (disk read
    // + full decode, tens of ms on a Pi 4) ON THE RENDER THREAD on every
    // game-browser selection change — a visible hitch while scrolling
    // the list. One tracked worker decodes into a pixel buffer; the
    // pump at the top of load_thumbnail (called every frame by the draw
    // site) uploads on the render thread when the result lands, and
    // respawns if the selection moved on mid-decode. Result fields are
    // written by the worker BEFORE the release store to thumb_done_ and
    // read only after the acquire exchange — that pair is the ordering.
    void spawn_thumbnail_decode(const std::string& thumb_path);
    std::thread thumb_worker_;
    std::atomic<bool> thumb_in_flight_{false};
    std::atomic<bool> thumb_done_{false};
    std::string thumb_result_path_;
    unsigned char* thumb_result_pixels_ = nullptr;  // stbi buffer; null = not found
    int thumb_result_w_ = 0;
    int thumb_result_h_ = 0;
    int thumbnail_width_ = 0;
    int thumbnail_height_ = 0;
    std::string current_thumbnail_path_;
    bool load_thumbnail(const std::string& rom_path);

#ifdef MEDIA_BROWSER_ENABLED
    // Async poster/artwork cache (main thread API, background-thread
    // fetcher). Owned by the Renderer so its lifetime tracks the GL
    // context lifetime. Pointer keeps the artwork_cache.h include out
    // of this header.
    std::unique_ptr<media_browser::ArtworkCache> artwork_cache_;
#endif

    // Textured-quad drawing helper. Generic GL (no MB types) — used by
    // mb_draw_poster_or_tint AND the QR texture cache below, so it lives
    // outside the MEDIA_BROWSER_ENABLED gate.
    void draw_textured_quad(uint32_t tex_id, float x, float y, float w, float h,
                            float alpha_multiplier, video::TexRect uv = {0, 0, 1, 1});

    // Uniform-location cache for the per-frame shader passes (CRT,
    // composite, bloom, logo draws). glGetUniformLocation is a
    // string-lookup round-trip into the GL driver; these passes issued
    // ~20 of them EVERY frame. Keyed by (program id, name literal) —
    // and cleared wherever programs are deleted (cleanup/reset_gl),
    // because GL recycles program ids and a stale entry would silently
    // point at the wrong uniform in the recompiled program.
    std::map<std::pair<uint32_t, const char*>, int> uniform_loc_cache_;
    int cached_uniform(uint32_t program, const char* name);

    // QR texture cache. render_qr_code used to re-encode the payload and
    // draw ~500 individual module quads EVERY FRAME on the "Connect a
    // Device" pairing screen. Now: one GL_NEAREST texture per payload,
    // rebuilt only when the URL changes; freed with the other texture
    // caches in cleanup()/reset_gl().
    std::string qr_cache_url_;
    uint32_t    qr_cache_tex_ = 0;
    int         qr_cache_modules_ = 0;

    // System logo cache (white-on-transparent logos for each console)
    struct CachedLogo {
        uint32_t texture_id = 0;
        int width = 0;
        int height = 0;
    };
    std::unordered_map<std::string, CachedLogo> system_logo_cache_;
    const CachedLogo* get_system_logo(const std::string& system_key);
    std::string get_system_key(const app::Playlist& playlist) const;
    
    // Helper methods
    void draw_quad(float x, float y, float w, float h, const ui::Color& color, float alpha_multiplier = 1.0f);
    void draw_text(const std::string& text, float x, float y, int font_size, const ui::Color& color, bool use_title_font = false, float alpha_multiplier = 1.0f);
    void draw_line(float x1, float y1, float x2, float y2, float width, const ui::Color& color, float alpha_multiplier = 1.0f);
    
    // Component renderers
    void render_title(float text_alpha = 1.0f, bool video_active = false, bool ui_visible_when_playing = false);
    // picture_focus: the cursor is on the Picture (CROP) control, not a row —
    // no row is drawn selected (no highlight bar, no blinking indicator).
    void render_playlist_list(const std::vector<app::Playlist>& playlists, int selected_index, int scroll_offset, bool video_active, bool ui_visible_when_playing, int current_playlist_index = -1, bool picture_focus = false);
    void render_footer(const app::AppState& state, float text_alpha = 1.0f, bool video_active = false, bool ui_visible_when_playing = false);
    // The Channel Guide (renderer_channel_guide.cpp): `view` at `alpha` (the
    // overlay's fade); `window_dark` fills the video window black (no video
    // in it). Batched primitives only. GuidePainter holds one frame's
    // painting (its sections and shared helpers); guide_fit_ keeps the
    // strings and widths it measures with the fonts, redone only when the
    // view's revision changes (a new layout), not every frame.
    const GuideView* channel_guide_ = nullptr;
    void render_channel_guide(const GuideView& view, float alpha, bool window_dark);
    void render_channel_ident(const app::AppState& state, float opacity);
    void render_channel_snow(float age, int channel);
    uint32_t channel_snow_texture_ = 0;
    bool channel_ident_locked_ = false;
    struct ChannelIdentLine {
        std::string text;
        float x, baseline;
        int size;
        bool station;
    };
    // Fit and right-align once per tune/viewport, including long movie titles.
    std::vector<ChannelIdentLine> channel_ident_lines_;
    std::chrono::steady_clock::time_point channel_ident_start_{};
    uint32_t channel_ident_width_ = 0, channel_ident_height_ = 0;
    class GuidePainter;
    // A letter-spaced label (the mockup's eyebrow, NEXT, PICTURE, CROP, ...)
    // as measured once per layout: each code point, and its x from the
    // label's left edge. Painting it measures nothing and builds no string.
    struct GuideSpacedLabel {
        std::vector<std::string> glyphs;
        std::vector<float> x;
        float w = 0;  // the whole label's width
    };
    struct GuideFitCache {
        bool valid = false;
        uint64_t revision = 0;  // GuideView::revision these were made for
        float ap_w = 0, hm_w = 0;        // clock AM/PM, clock
        float num_w = 0, box_w = 0;      // CH number, CH box
        float title_x = 0;               // playlist title's left edge
        std::vector<std::string> title_lines;
        std::string item_title, artist;  // fitted to the panel
        float start_w = 0, end_w = 0;    // progress row times
        std::string next_label, next_title;
        float next_title_x = 0;
        float pic_box_x = 0, pic_crop_x = 0, pic_desc_x = 0, pic_end = 0;
        float source_w = 0, join_w = 0;
        std::string date;  // fitted to the channel column
        std::vector<float> hint_key_x, hint_label_x;
        // The letter-spaced labels, ready to paint.
        GuideSpacedLabel eyebrow, ch_caption, next_spaced, picture, crop, press_to_watch,
            source, date_spaced;
        std::vector<GuideSpacedLabel> hint_keys;
    };
    GuideFitCache guide_fit_;
    void render_volume_overlay(const app::AppState& state);
    void render_seek_bar(const app::AppState& state);
    void render_scanlines(); // Deprecated, replaced by render_crt_effects
    void render_settings_menu(SettingsMenuManager* menu, const std::vector<app::Playlist>& game_playlists, bool video_active, bool ui_visible_when_playing);
    void render_game_browser(SettingsMenuManager* menu, const std::vector<app::Playlist>& game_playlists, float menu_x, uint32_t menu_width, const ui::Color& section_color, float text_alpha, float background_alpha);
    void render_virtual_keyboard(const VirtualKeyboard& keyboard);
    void render_qr_code(const std::string& url, float x, float y, float size, float alpha_multiplier = 1.0f);

    // Phone Remote pairing screen — implemented in pairing_screen_renderer.cpp.
    // Draws QR code, 6-digit code, expiry countdown, and paired-devices list
    // on a full-screen overlay that replaces the regular settings panel.
    // lan_ip/hostname decide the QR target — see ui/pairing_url.h for why
    // this is passed in rather than hardcoded.
    void render_pairing_screen(const PairingScreen& ps,
                               const std::vector<PairedDevice>& paired_devices,
                               const std::string& lan_ip,
                               const std::string& hostname);

    // Controller Setup wizard — implemented in controller_wizard_renderer.cpp.
    // Full-screen overlay that replaces the regular settings panel, same as
    // the pairing screen above. Layout is per-phase; see that file.
    void render_controller_wizard(const ControllerWizard& wiz);
    
    // Helper: format time as MM:SS
    std::string format_time(double seconds);
    
    // Shader compilation
    bool compile_shaders();
    bool compile_crt_shader();             // Legacy procedural-overlay shader
    bool compile_crt_composite_shader();   // Enhanced scene-sampling shader
    bool compile_bloom_downsample_shader();// Phase 5 Kawase-blur downsample
    uint32_t compile_shader(const std::string& source, uint32_t type);

    // Enhanced CRT pipeline helpers.
    //   ensure_scene_fbo: lazily create or recreate the scene FBO at
    //     the current screen size. Sets scene_fbo_=0 on failure.
    //   destroy_scene_fbo: free FBO + color texture. Safe to call on
    //     an already-empty FBO. Used by cleanup() and reset_gl().
    //   ensure_bloom_fbos / destroy_bloom_fbos: same pattern for the
    //     1/2-res and 1/4-res halation downsample chain (Phase 5).
    //     Only allocated when bloomIntensity > 0.
    void ensure_scene_fbo(uint32_t fb_width, uint32_t fb_height);
    void destroy_scene_fbo();
    void ensure_bloom_fbos(uint32_t base_w, uint32_t base_h);
    void destroy_bloom_fbos();
};

} // namespace ui

