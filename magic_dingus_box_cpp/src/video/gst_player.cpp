#include "gst_player.h"
#include "audio_track.h"
#include "decoder_policy.h"
#include "gst_helpers.h"
#include "../utils/logger.h"
#include "../utils/malloc_tuning.h"
#include <iostream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <chrono>

namespace video {

GstPlayer::GstPlayer()
    : pipeline_(nullptr)
    , playbin_(nullptr)
    , appsink_(nullptr)
    , initialized_(false)
    , is_playing_(false)
    , is_paused_(false)
    , duration_(0.0)
    , position_(0.0)
    , decoder_inspect_frames_(0)
{
}

GstPlayer::~GstPlayer() {
    cleanup();
}

bool GstPlayer::initialize(const std::string& /*hwdec*/) {
    if (initialized_) return true;

    LOG_DEBUG("Initializing GStreamer...");

    // Initialize GStreamer with RAII error handling
    GError* init_error = nullptr;
    if (!gst_init_check(nullptr, nullptr, &init_error)) {
        GErrorPtr error(init_error);  // RAII cleanup
        LOG_ERROR("Failed to initialize GStreamer: {}", error ? error->message : "unknown error");
        return false;
    }

    // Helper to promote hardware decoders
    auto promote_decoder = [](const char* name, [[maybe_unused]] const char* friendly) {
        GstRegistry* registry = gst_registry_get();
        GstPluginFeature* feature = gst_registry_lookup_feature(registry, name);
        if (feature) {
            gst_plugin_feature_set_rank(feature, GST_RANK_PRIMARY + 100);
            LOG_DEBUG("Promoted decoder: {} ({})", friendly, name);
            gst_object_unref(feature);
        } else {
            LOG_DEBUG("Decoder not found: {} ({})", friendly, name);
        }
    };

    // Helper to disable a decoder by setting its rank to NONE so
    // playbin skips it during auto-plugging. Used for known-broken
    // hardware decoders that advertise support but fail at negotiation.
    auto disable_decoder = [](const char* name, const char* reason) {
        GstRegistry* registry = gst_registry_get();
        GstPluginFeature* feature = gst_registry_lookup_feature(registry, name);
        if (feature) {
            gst_plugin_feature_set_rank(feature, GST_RANK_NONE);
            LOG_INFO("Disabled decoder '{}' ({})", name, reason);
            gst_object_unref(feature);
        }
    };

    // Prefer hardware accelerated decoders when available.
    //
    // Pi 4 only: the BCM2711 has the legacy VideoCore H.264/VP8/VP9
    // decode blocks these elements front. The Pi 5 (BCM2712) dropped
    // them entirely — none of these elements exist there, so every
    // promote below is a harmless no-op and playbin falls through to
    // avdec_h264 (libav software). That's by design: RPi's position is
    // that the Cortex-A76s software-decode H.264 faster than the old
    // hardware block (~20% CPU for 1080p), and MDB's Media Browser
    // quality pipeline only admits 720p/1080p 8-bit x264 anyway.
    promote_decoder("v4l2h264dec", "V4L2 H.264");
    promote_decoder("v4l2h265dec", "V4L2 H.265");
    promote_decoder("v4l2vp8dec", "V4L2 VP8");
    promote_decoder("v4l2vp9dec", "V4L2 VP9");

    // Pi 4 hardware HEVC decode exists and works — the VideoCore VI
    // has a dedicated HEVC block (Main/Main10 up to 4096x4096) and
    // FFmpeg's `-hwaccel drm` path uses it successfully (~16x realtime
    // on 1080p content). VLC, Kodi, and mpv all reach it.
    //
    // GStreamer cannot. The Pi's `rpivid` kernel driver only outputs
    // proprietary tiled pixel formats — `NC12` (8-bit) and `NC30`
    // (10-bit), Broadcom's "SAND" layout — and mainline GStreamer's
    // v4l2codecs element doesn't understand them. When playbin auto-
    // plugs v4l2slh265dec, the driver responds with NC12, downstream
    // elements report "format UNKNOWN," and the negotiation fails.
    // Symptoms: "Driver does not support the selected stream" /
    // "Unsupported pixel format" / "GstPlayer::play() - state change
    // to PLAYING failed."
    //
    // The fix is in flight upstream:
    //   - GStreamer MR gstreamer/gstreamer#9247 adds SAND format
    //     support to v4l2codecs. Targets GStreamer 1.26 in Debian
    //     Trixie. Will NOT be backported to 1.22 in Bookworm.
    //   - Confirmed by GStreamer maintainer Nicolas Dufresne (Feb 2026).
    //   - See raspberrypi/linux#7137 for our specific failure mode.
    //
    // Until that lands and the kiosk is on a Trixie-based image, we
    // can't reach hardware HEVC through GStreamer at all — there's
    // no dtoverlay or kernel config that solves it for our pipeline.
    // Disabling v4l2slh265dec here forces playbin to fall back to
    // avdec_h265 (libav, software-decoded). For our typical content
    // (720p/1080p 8-bit Main profile at ~3-5 Mbps) software decode
    // uses ~30-50% of one A72 core — sustainable. The frame-rate
    // limiter in main.cpp drops kiosk render to 30 FPS during MB
    // movie playback, which gives the libav decode threads more
    // headroom on the shared 4 cores.
    //
    // Reaching hardware HEVC would require shelling out to FFmpeg
    // (LibreELEC's path) and piping decoded frames into our existing
    // GL renderer — significant refactor for a feature that becomes
    // free when GStreamer 1.26 lands. Not worth the complexity.
    // The same disable is correct on the Pi 5: its HEVC block (the only
    // hardware decoder the BCM2712 kept) is also driven through the
    // V4L2 stateless API with SAND output formats, so GStreamer 1.22
    // hits the same negotiation failure there.
    // ...and that fix HAS now landed — but it does NOT make hardware
    // HEVC worth using. GStreamer 1.26.2 (Trixie) negotiates
    // v4l2slh265dec fine, yet the decoder's SAND tiled output must be
    // detiled by videoconvert on the CPU, costing ~2x software decode
    // end-to-end (RGBA: 87% vs 41% of 400%; I420: 73% vs 38%, measured
    // 2026-07-26 on this bench, same file). So the disable stays, now
    // for a performance reason rather than a negotiation failure.
    // Full measurements and the revisit criteria are in
    // video/decoder_policy.h — read that before re-enabling this.
    static_assert(!video::hw_hevc_beneficial(),
                  "see decoder_policy.h: hardware HEVC is 2x more "
                  "expensive on this pipeline due to SAND detiling");
    disable_decoder("v4l2slh265dec",
                    "V4L2 stateless HEVC: negotiates on GStreamer 1.26+ but SAND "
                    "detiling costs ~2x software decode (see decoder_policy.h)");

    // Create playbin with RAII wrapper
    auto playbin = make_element("playbin", "playbin");
    if (!playbin) {
        LOG_ERROR("Failed to create playbin element");
        return false;
    }

    // Configure audio sink (playbin takes ownership)
    auto audio_sink = make_element("pulsesink", "audio-sink");
    if (audio_sink) {
        // Set specific PulseAudio device if configured (bypasses default sink)
        if (!pulse_device_.empty()) {
            g_object_set(G_OBJECT(audio_sink.get()), "device", pulse_device_.c_str(), nullptr);
            LOG_DEBUG("Set pulsesink device to: {}", pulse_device_);
        }
        g_object_set(G_OBJECT(playbin.get()), "audio-sink", audio_sink.release(), nullptr);
        LOG_DEBUG("Configured pulsesink for audio");
    } else {
        LOG_WARN("Failed to create pulsesink, trying autoaudiosink");
        audio_sink = make_element("autoaudiosink", "audio-sink");
        if (audio_sink) {
            g_object_set(G_OBJECT(playbin.get()), "audio-sink", audio_sink.release(), nullptr);
        }
    }

    // Create video sink bin with RAII wrapper
    auto video_sink_bin = make_bin("video-sink-bin");
    if (!video_sink_bin) {
        LOG_ERROR("Failed to create video sink bin");
        return false;
    }

    // Create videoconvert element
    auto videoconvert = make_element("videoconvert", "videoconvert");
    if (!videoconvert) {
        LOG_ERROR("Failed to create videoconvert");
        return false;
    }

    // Create appsink element
    auto appsink = make_element("appsink", "video-sink");
    if (!appsink) {
        LOG_ERROR("Failed to create appsink");
        return false;
    }

    // Store raw pointers before transferring ownership to bin
    GstElement* videoconvert_raw = videoconvert.get();
    GstElement* appsink_raw = appsink.get();

    // Add elements to the sink bin (bin takes ownership)
    gst_bin_add_many(GST_BIN(video_sink_bin.get()),
                     videoconvert.release(),
                     appsink.release(),
                     nullptr);

    // Link videoconvert to appsink
    if (!gst_element_link(videoconvert_raw, appsink_raw)) {
        LOG_ERROR("Failed to link videoconvert to appsink");
        return false;  // video_sink_bin will clean up its children
    }

    // Create ghost pad for the sink bin
    auto sink_pad = get_static_pad(videoconvert_raw, "sink");
    if (!sink_pad) {
        LOG_ERROR("Failed to get sink pad from videoconvert");
        return false;
    }
    gst_element_add_pad(video_sink_bin.get(), gst_ghost_pad_new("sink", sink_pad.get()));
    // sink_pad is auto-released by RAII

    // Configure appsink caps - prefer YUV for performance, fallback to RGBA
    GstCaps* caps = gst_caps_new_simple("video/x-raw",
        "format", G_TYPE_STRING, "I420",
        nullptr);
    gst_caps_append(caps, gst_caps_new_simple("video/x-raw",
        "format", G_TYPE_STRING, "NV12",
        nullptr));
    gst_caps_append(caps, gst_caps_new_simple("video/x-raw",
        "format", G_TYPE_STRING, "RGBA",
        nullptr));

    g_object_set(G_OBJECT(appsink_raw), "caps", caps, nullptr);
    gst_caps_unref(caps);

    // Set appsink properties.
    //
    // max-buffers tuning (1 → 5): the appsink is the leaf consumer of
    // the GStreamer pipeline; its buffer queue acts as a small reservoir
    // between the v4l2h264dec decoder thread and the kiosk's render
    // loop. With max-buffers=1 the decoder had to produce in lockstep
    // with the renderer — any render-thread preemption (a Docker
    // container waking up, a poster-cache GL upload, a window-manager
    // tick on a debug build) stalled the decoder for one frame interval
    // and surfaced as visible stutter. Bumping to 5 gives ~200 ms of
    // absorbing capacity at 24 fps; well below human-perceptible
    // latency for movie playback (no interactive feedback to be off-by)
    // but enough to smooth over typical scheduling jitter on the Pi 4B.
    //
    // drop=TRUE retained: if the renderer falls behind by MORE than
    // 200 ms (catastrophic stall, not normal jitter), drop the oldest
    // frames rather than backpressure the decoder into stalling. Pairs
    // with the systemd Nice=-10 + cgroup priority — together those
    // make >200 ms preemption near-impossible in practice.
    //
    // sync=TRUE retained: clock-synced rendering so audio + video stay
    // in lockstep. Without this, the appsink would deliver frames as
    // fast as the decoder produced them and audio would drift.
    g_object_set(G_OBJECT(appsink_raw),
        "emit-signals", TRUE,
        "sync", TRUE,
        "max-buffers", 5,
        "drop", TRUE,
        nullptr);

    // playbin buffer-size / buffer-duration tuning. These properties
    // only take effect when the source URI is a streaming protocol
    // (HTTP/RTSP/etc.) — playbin then inserts a queue2 between the
    // source and the demuxer, sized by these. For local file:// URIs
    // they're inert (the file source is naturally low-latency). Set
    // here as future-proofing for any later streaming-source path:
    //   - 16 MB byte budget (default -1 = "use queue2 default" which
    //     varies but is typically 2 MB — too small for sustained
    //     1080p over flaky residential links)
    //   - 5 s duration budget (default -1 = unlimited; capping at 5s
    //     bounds memory growth on long streams)
    constexpr gint kPlaybinBufferBytes = 16 * 1024 * 1024;     // 16 MB
    constexpr gint64 kPlaybinBufferNs  = 5LL * GST_SECOND;     // 5 s
    g_object_set(G_OBJECT(playbin.get()),
        "buffer-size",     kPlaybinBufferBytes,
        "buffer-duration", kPlaybinBufferNs,
        nullptr);

    // Set the sink bin as playbin's video-sink (playbin takes ownership)
    g_object_set(G_OBJECT(playbin.get()), "video-sink", video_sink_bin.release(), nullptr);

    // No gst_bus_add_watch — that requires a running GLib main loop, which
    // the kiosk doesn't have. Bus messages (EOS / ERROR / state-changed /
    // duration-changed / QoS) are drained from update_state() each frame
    // via gst_bus_pop, then dispatched through bus_call(). See update_state()
    // for the polling site and the rationale block there.

    // Transfer ownership to class members
    playbin_ = playbin.release();
    pipeline_ = playbin_;  // pipeline acts as the playbin
    appsink_ = appsink_raw;
    volume_pct_ = 100.0;  // a new playbin starts at volume 1.0

    initialized_ = true;
    LOG_DEBUG("GStreamer initialization complete");
    return true;
}

gboolean GstPlayer::bus_call(GstBus* /*bus*/, GstMessage* msg, gpointer data) {
    GstPlayer* player = static_cast<GstPlayer*>(data);

    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_EOS:
            LOG_DEBUG("End of stream");
            player->at_eos_ = true;
            player->is_playing_ = false;
            player->is_paused_ = false;
            if (player->eos_callback_) {
                player->eos_callback_();
            }
            break;

        case GST_MESSAGE_ASYNC_DONE:
            // A FLUSH seek (or the initial preroll) finished its async
            // state change. This is the completion signal the seek
            // coalescer waits on: if the user kept scrubbing while the
            // seek was in flight, fire the latest coalesced target now;
            // otherwise mark the pipeline idle so the next scrub fires
            // immediately. Only act on messages from the pipeline itself
            // (child elements post their own ASYNC_DONE during preroll).
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(player->pipeline_)) {
                if (player->has_pending_seek_) {
                    player->fire_seek();
                } else {
                    player->seek_in_progress_ = false;
                }
            }
            break;

        case GST_MESSAGE_ERROR: {
            gchar* debug = nullptr;
            GError* error = nullptr;
            gst_message_parse_error(msg, &error, &debug);
            GErrorPtr error_ptr(error);  // RAII cleanup
            LOG_ERROR("GStreamer Error: {}", error ? error->message : "unknown");
            if (debug) {
                LOG_DEBUG("GStreamer debug: {}", debug);
                g_free(debug);
            }
            // Latch it: the pipeline may keep reporting PLAYING with a
            // frozen position, and update_state()'s poll must not undo
            // this. Callers (main.cpp playlist advance, the Media Browser
            // PlaybackScreen) read has_error() to leave the dead item.
            player->has_error_ = true;
            player->is_playing_ = false;
            player->is_paused_ = false;
            break;
        }

        case GST_MESSAGE_WARNING: {
            // Not acted on — logged, so a pipeline that wedges while it
            // reports playing (a frozen channel join on a Pi 5) leaves the
            // element that complained in the journal. Rate-limited per
            // source element (PerSourceLogLimit): a decoder warning on every
            // frame must not flood the SD card.
            gchar* debug = nullptr;
            GError* warning = nullptr;
            gst_message_parse_warning(msg, &warning, &debug);
            GErrorPtr warning_ptr(warning);  // RAII cleanup
            const char* src_name = GST_MESSAGE_SRC_NAME(msg);
            const std::string source = src_name ? src_name : "(unnamed)";
            const auto verdict = player->warning_log_limit_.admit(
                source, std::chrono::steady_clock::now());
            if (verdict.log) {
                LOG_WARN("GStreamer warning from {}: {} | {}{}", source,
                         warning ? warning->message : "unknown",
                         debug ? debug : "",
                         verdict.suppressed > 0
                             ? " (+" + std::to_string(verdict.suppressed) +
                                   " more from it held back)"
                             : std::string());
            }
            g_free(debug);
            break;
        }

        case GST_MESSAGE_STATE_CHANGED: {
            GstState old_state, new_state, pending_state;
            gst_message_parse_state_changed(msg, &old_state, &new_state, &pending_state);
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(player->pipeline_)) {
                LOG_DEBUG("Pipeline state: {} -> {}",
                          gst_element_state_get_name(old_state),
                          gst_element_state_get_name(new_state));

                if (new_state == GST_STATE_PLAYING) {
                    LOG_DEBUG("Pipeline entering PLAYING state");
                    // Same gate as update_state(): a latched error/EOS
                    // wins over a late state-change message.
                    player->is_playing_ = !player->has_error_.load()
                                          && !player->at_eos_.load();
                    player->is_paused_ = false;

                    // An audio-only station has no picture to release the tuner mute.
                    gint audio_tracks = 0, video_tracks = 0;
                    g_object_get(player->playbin_, "n-audio", &audio_tracks,
                                 "n-video", &video_tracks, nullptr);
                    player->audio_only_stream_ = audio_tracks > 0 && video_tracks == 0;
                    if (audio_tracks > 1 && !player->audio_track_chosen_) {
                        player->choose_audio_track(audio_tracks);
                    }
                    player->audio_track_chosen_ = true;

                    // Inspect pipeline to see what decoder is used (only once per pipeline)
                    if (!player->decoder_inspected_) {
                        player->decoder_inspected_ = true;
                        GstIterator* it = gst_bin_iterate_recurse(GST_BIN(player->pipeline_));
                        GValue item = G_VALUE_INIT;
                        bool done = false;
                        while (!done) {
                            switch (gst_iterator_next(it, &item)) {
                                case GST_ITERATOR_OK: {
                                    GstElement* element = GST_ELEMENT(g_value_get_object(&item));
                                    gchar* name = gst_element_get_name(element);
                                    GstElementFactory* factory = gst_element_get_factory(element);

                                    if (factory) {
                                        const gchar* factory_name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
                                        if (factory_name && (strstr(factory_name, "dec") || strstr(factory_name, "avdec"))) {
                                            LOG_DEBUG("  Decoder: {} ({})", name, factory_name);
                                        }
                                    }

                                    g_free(name);
                                    g_value_reset(&item);
                                    break;
                                }
                                case GST_ITERATOR_RESYNC:
                                    gst_iterator_resync(it);
                                    break;
                                case GST_ITERATOR_ERROR:
                                case GST_ITERATOR_DONE:
                                    done = true;
                                    break;
                            }
                        }
                        gst_iterator_free(it);
                    }

                } else if (new_state == GST_STATE_PAUSED) {
                    player->is_paused_ = true;
                } else if (new_state == GST_STATE_READY || new_state == GST_STATE_NULL) {
                    player->is_playing_ = false;
                    player->is_paused_ = false;
                }
            }
            break;
        }
        
        case GST_MESSAGE_DURATION_CHANGED: {
            gint64 duration = 0;
            if (gst_element_query_duration(player->pipeline_, GST_FORMAT_TIME, &duration)) {
                player->duration_ = static_cast<double>(duration) / GST_SECOND;
            }
            break;
        }

        case GST_MESSAGE_QOS: {
            gint64 jitter;
            gdouble proportion;
            gint quality;
            GstFormat format;
            guint64 processed, dropped;
            (void)processed; // Unused

            gst_message_parse_qos_stats(msg, &format, &processed, &dropped);
            gst_message_parse_qos_values(msg, &jitter, &proportion, &quality);

            // Rate-limit QoS-drop warnings so file switches don't spam the
            // log. GStreamer emits one QOS message per "late" frame and each
            // one carries the RUNNING TOTAL of dropped frames in the
            // session, so without rate-limiting a playlist auto-advance
            // produces 5000-10000 log lines all in the same millisecond
            // (the new file's clock interprets every old timestamp as
            // "in the past" and dumps them as drops).
            //
            // Strategy:
            //   - Only log when the delta since the last logged value is
            //     >= 30 frames (~1 second @ 30 fps). Real cold-start
            //     drops accumulate slowly enough to surface; pipeline
            //     rebasing bursts collapse into 1-2 lines instead of
            //     thousands.
            //   - AND only log at most once per 5 s wall clock. Belt
            //     and suspenders against any other GStreamer behavior
            //     that wants to emit messages at full pipeline tick rate.
            //     Was 500 ms: content the board cannot decode in time
            //     (software HEVC on a Pi 4B) drops frames continuously,
            //     which held this at two journald lines a second for
            //     the whole film. Nothing is lost by the wider window —
            //     the line carries the running total AND the delta.
            constexpr guint64 kDropDeltaThreshold = 30;
            constexpr int kMinIntervalMs = 5000;
            const auto now = std::chrono::steady_clock::now();
            const auto since_last_ms = std::chrono::duration_cast<
                std::chrono::milliseconds>(
                    now - player->last_qos_log_time_).count();
            const guint64 delta = (dropped > player->last_qos_logged_dropped_)
                ? (dropped - player->last_qos_logged_dropped_)
                : 0;
            if (delta >= kDropDeltaThreshold &&
                since_last_ms >= kMinIntervalMs) {
                LOG_WARN("QoS: Dropped frames: {} (+{} since last), Jitter: {}",
                         dropped, delta, jitter);
                player->last_qos_logged_dropped_ = dropped;
                player->last_qos_log_time_ = now;
            }
            break;
        }

        default:
            break;
    }
    return TRUE;
}

bool GstPlayer::load_file(const std::string& path, double start, double /*end*/, bool /*loop*/) {
    if (!initialized_) return false;

    // Whatever was playing is forgotten NOW (as the old synchronous stop()
    // did); the control thread takes the pipeline through NULL as the first
    // step of the load.
    forget_stream();
    decoder_inspected_ = false;  // Re-inspect decoder for new media

    // New stream boundary. The renderer pulls nothing until the control
    // thread has emptied the appsink through NULL for THIS generation
    // (frames_current()), so the first sample it pulls after this bump
    // belongs to the new stream. Bumped even if the load later fails — the
    // previous stream's frame must not linger over an error state either.
    ++stream_generation_;

    // Reset the QoS rate-limiter — the new file's pipeline starts with
    // a fresh dropped-frames counter (running total starts at 0), so
    // any "dropped" reading after this is genuinely from the new media.
    // Without this reset, a transient cold-start drop on the new file
    // would be hidden if the previous file's last-logged dropped count
    // was already higher.
    last_qos_logged_dropped_ = 0;
    last_qos_log_time_ = std::chrono::steady_clock::time_point{};
    // Likewise the warning limiter: the new stream's elements may each log
    // their first warning.
    warning_log_limit_.clear();

    std::string uri = "file://" + path;
    // Handle absolute paths
    if (path.find("://") != std::string::npos) {
        uri = path;
    } else if (path[0] != '/') {
        // Relative path - make absolute (GStreamer needs absolute URI usually)
        char* real_path = realpath(path.c_str(), nullptr);
        if (real_path) {
            uri = "file://" + std::string(real_path);
            free(real_path);
        }
    }

    LOG_DEBUG("GstPlayer::load_file() - queueing URI: {}", uri);
    // NULL, the URI, PLAYING — on the control thread (pipeline_control.h):
    // each of those can wait on the SD card, NULL for the old stream's read
    // in flight and PLAYING for the new file's open()s.
    PipelineCommand cmd;
    cmd.op = PipelineOp::Load;
    cmd.uri = uri;
    cmd.generation = stream_generation_;
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));

    // A seek issued before preroll can be dropped by some demuxers, so the
    // start offset waits for it — but NOT here. This used to block up to 3 s
    // in gst_element_get_state on the render thread, which became every
    // trimmed playlist item and every Media Browser resume once callers
    // started passing start > 0. update_state()'s per-frame poll fires it.
    deferred_start_.arm(start);

    return true;
}

void GstPlayer::play() {
    if (!initialized_) return;
    // Queued, not run here: a state change takes the pipeline's state lock,
    // which the control thread holds through a stop or load that is waiting
    // on the card. Preroll completion is observed asynchronously as before:
    // update_state() polls with a 0 timeout each frame and treats
    // ASYNC+pending==PLAYING as playing, and the bus handler sees
    // ASYNC_DONE. Callers that need playback confirmation poll is_playing()
    // (see Controller::load_playlist_item).
    LOG_DEBUG("GstPlayer::play() - queueing PLAYING");
    PipelineCommand cmd;
    cmd.op = PipelineOp::Play;
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));
}

std::string GstPlayer::describe_state() const {
    if (!initialized_ || !pipeline_) return "no pipeline";
    GstState current = GST_STATE_VOID_PENDING;
    GstState pending = GST_STATE_VOID_PENDING;
    // Zero timeout: never waits for an async change to finish.
    const GstStateChangeReturn ret = gst_element_get_state(pipeline_, &current, &pending, 0);
    std::string out = gst_element_state_get_name(current);
    if (pending != GST_STATE_VOID_PENDING) {
        out += " -> ";
        out += gst_element_state_get_name(pending);
    }
    out += " (";
    out += gst_element_state_change_return_get_name(ret);
    out += ")";
    const auto control = control_.status();
    if (control.running) {
        char took[32];
        std::snprintf(took, sizeof took, "%.1f", control.running_for_s);
        out += std::string("; control: ") + pipeline_op_name(*control.running) +
               " running " + took + " s";
    }
    if (control.queued > 0) out += "; " + std::to_string(control.queued) + " queued";
    return out;
}

void GstPlayer::pause() {
    if (!initialized_) return;
    PipelineCommand cmd;
    cmd.op = PipelineOp::Pause;
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));
}

void GstPlayer::toggle_pause() {
    if (is_paused_) play();
    else pause();
}

void GstPlayer::seek(double seconds) {
    if (!initialized_) return;
    // Base position the relative delta applies to. If a seek is already
    // in flight or queued, chain off the last requested target rather
    // than querying the pipeline: a position query mid-seek returns the
    // in-flight seek's target (or a stale value), so querying would make
    // a burst of scrub deltas accumulate against the wrong base. Chaining
    // off pending_seek_target_ns_ makes N rapid "+5s" ticks correctly add
    // up to +5N s, which is what the user expects from a fast scrub.
    gint64 base;
    if (deferred_start_.armed()) {
        // Not prerolled yet: the stream is logically at its start offset,
        // and the user's scrub supersedes the deferred seek.
        base = static_cast<gint64>(*deferred_start_.position_override() * GST_SECOND);
        deferred_start_.cancel();
    } else if (seek_in_progress_ || has_pending_seek_) {
        base = pending_seek_target_ns_;
    } else if (control_.busy()) {
        // The pipeline is the control thread's for now; the last position
        // this thread saw is the base.
        base = static_cast<gint64>(position_.load() * GST_SECOND);
    } else if (!gst_element_query_position(pipeline_, GST_FORMAT_TIME, &base)) {
        return;  // can't establish a base position; drop this scrub tick
    }
    gint64 target = base + static_cast<gint64>(seconds * GST_SECOND);
    // KEY_UNIT + direction-aware snap (preserved from the prior fix):
    // SNAP_AFTER on a forward scrub lands on the next keyframe forward,
    // SNAP_BEFORE on a backward scrub lands on the previous keyframe —
    // so scrub direction always matches input direction, without paying
    // ACCURATE's per-seek decode hitch on 1080p H.264.
    GstSeekFlags snap = (seconds >= 0)
        ? GST_SEEK_FLAG_SNAP_AFTER
        : GST_SEEK_FLAG_SNAP_BEFORE;
    request_seek(target, snap);
}

void GstPlayer::seek_absolute(double timestamp) {
    if (!initialized_) return;
    deferred_start_.cancel();  // an explicit target supersedes load's start
    gint64 target = static_cast<gint64>(timestamp * GST_SECOND);
    // Absolute seeks (UI "go to position" / phone-remote scrub) carry no
    // intrinsic direction — SNAP_NEAREST lands on whichever keyframe is
    // visually closest to the requested timestamp.
    request_seek(target, GST_SEEK_FLAG_SNAP_NEAREST);
}

void GstPlayer::request_seek(gint64 target_ns, GstSeekFlags snap) {
    if (target_ns < 0) target_ns = 0;
    // Clamp upper bound to (duration - 1s) so a high-velocity scrub can't
    // push past the last frame and fire EOS (which PlaybackScreen treats
    // as natural end-of-stream and exits to Detail — looks like a crash).
    // duration_ <= 1 means "unknown" — skip the upper clamp then.
    double dur = duration_.load();
    if (dur > 1.0) {
        gint64 max_pos = static_cast<gint64>((dur - 1.0) * GST_SECOND);
        if (target_ns > max_pos) target_ns = max_pos;
    }
    pending_seek_target_ns_ = target_ns;
    pending_seek_snap_ = snap;

    if (seek_in_progress_) {
        // A FLUSH seek is still draining the decoder. Firing another now
        // would flush the v4l2 hardware decoder mid-flush and risk the
        // deadlock that froze playback. Just remember the latest target;
        // the ASYNC_DONE handler fires it once the current seek finishes,
        // collapsing a rapid burst into a single trailing seek.
        has_pending_seek_ = true;
        return;
    }
    fire_seek();
}

void GstPlayer::fire_seek() {
    // Never serve a pre-seek position from the per-frame memo.
    position_query_.invalidate();
    seek_in_progress_ = true;
    has_pending_seek_ = false;
    // A FLUSH seek out of EOS resumes playback — the stream is no longer
    // at its end, so the latch must release or is_playing_ stays false.
    at_eos_ = false;
    seek_started_at_ = std::chrono::steady_clock::now();
    // The seek itself runs on the control thread: a FLUSH seek on the
    // demuxer takes its streaming lock, i.e. waits for the read in flight.
    // If it is rejected outright (seek_simple returns FALSE, e.g. the
    // pipeline isn't in a seekable state this instant), no async operation
    // started — so no ASYNC_DONE will ever arrive to clear
    // seek_in_progress_. Left as-is, that would swallow every scrub until
    // the 2s watchdog fires (the same freeze this coalescer exists to
    // prevent): the control thread records the seek's serial and the next
    // update_state() clears the flag so the next scrub retries without the
    // 2s dead window.
    PipelineCommand cmd;
    cmd.op = PipelineOp::Seek;
    cmd.generation = ++seek_serial_;  // a Seek's generation is its serial
    cmd.seek_target_ns = pending_seek_target_ns_;
    cmd.seek_flags = static_cast<int>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT |
                                      pending_seek_snap_);
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));
}

void GstPlayer::choose_audio_track(int count) {
    std::vector<AudioTrack> tracks;
    for (int i = 0; i < count; ++i) {
        AudioTrack t;
        GstTagList* tags = nullptr;
        g_signal_emit_by_name(playbin_, "get-audio-tags", i, &tags);
        if (tags) {
            const auto text = [tags](const char* tag) {
                gchar* value = nullptr;
                std::string out;
                if (gst_tag_list_get_string(tags, tag, &value)) out = value;
                g_free(value);
                return out;
            };
            t.language = text(GST_TAG_LANGUAGE_CODE);
            t.title = text(GST_TAG_TITLE);
            gst_tag_list_unref(tags);
        }
        tracks.push_back(std::move(t));
    }
    // Compared with what is playing, not assumed to be the first: playbin keeps
    // the track number chosen for the file before this one.
    const int wanted = audio_track_to_play(tracks);
    gint current = -1;
    g_object_get(playbin_, "current-audio", &current, nullptr);
    if (current == wanted || (current < 0 && wanted == 0)) return;
    LOG_INFO("Audio: playing track {} of {} ('{}')", wanted + 1, count,
             tracks[wanted].language);
    PipelineCommand cmd;
    cmd.op = PipelineOp::Audio;
    cmd.audio_track = wanted;
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));
}

void GstPlayer::stop() {
    if (!initialized_) return;

    // The pipeline goes to NULL on the control thread: NULL joins the
    // demuxer's streaming thread, which can be inside a read() the SD card
    // holds for seconds (pipeline_control.h). This thread only forgets the
    // stream, at once, as it always did.
    PipelineCommand cmd;
    cmd.op = PipelineOp::Stop;
    cmd.target = pipeline_ref();
    control_.submit(std::move(cmd));

    // Force update of our internal state immediately
    forget_stream();
}

void GstPlayer::forget_stream() {
    audio_only_stream_ = false;
    audio_track_chosen_ = false;
    is_playing_ = false;
    is_paused_ = false;
    at_eos_ = false;
    has_error_ = false;
    position_ = 0.0;
    duration_ = 0.0;
    position_query_.invalidate();
    duration_query_.invalidate();

    // Reset seek-coalescing state so the next stream starts clean — a
    // leftover seek_in_progress_ from the prior file would block its
    // first scrub until the watchdog timed out.
    seek_in_progress_ = false;
    has_pending_seek_ = false;
    pending_seek_target_ns_ = 0;
    ++seek_serial_;  // a rejection of a seek issued before this never matches
    deferred_start_.cancel();
}

bool GstPlayer::is_playing() const {
    return is_playing_;
}

bool GstPlayer::is_paused() const {
    return is_paused_;
}

double GstPlayer::get_position() const {
    if (!initialized_) return 0.0;
    // Until the deferred start seek lands, report its target (the old
    // blocking load returned already there). Not on error: the playback
    // error policy treats position as proof of healthy play, and a broken
    // file must not look like it reached its start offset.
    if (auto start = deferred_start_.position_override(); start && !has_error_.load()) {
        return *start;
    }
    // This frame's update_position() already asked the pipeline.
    if (position_query_.fresh(QueryCache::now_ns())) return position_;
    // The control thread is changing the pipeline: ask it nothing.
    if (control_.busy()) return position_;
    gint64 pos = 0;
    if (gst_element_query_position(pipeline_, GST_FORMAT_TIME, &pos)) {
        return static_cast<double>(pos) / GST_SECOND;
    }
    // Position queries fail intermittently during seek/state transitions.
    // Returning 0 here would feed back into Controller::update_state and
    // flip state.video_active to false (since should_be_active checks
    // position > 0), causing the seek bar to disappear during scrubbing
    // and the renderer to skip frames. Fall back to the last cached
    // value (mirrors get_duration()'s behavior).
    return position_;
}

double GstPlayer::get_duration() const {
    if (!initialized_) return 0.0;
    if (duration_query_.fresh(QueryCache::now_ns())) return duration_;
    if (control_.busy()) return duration_;
    gint64 dur = 0;
    if (gst_element_query_duration(pipeline_, GST_FORMAT_TIME, &dur)) {
        return static_cast<double>(dur) / GST_SECOND;
    }
    return duration_;
}

void GstPlayer::set_tuner_muted(bool muted) {
    if (tuner_muted_.load() == muted) return;
    tuner_muted_ = muted;
    if (initialized_) control_.set_volume(muted ? 0.0 : volume_pct_.load(), pipeline_ref());
}

void GstPlayer::set_volume(double volume) {
    if (!initialized_) return;
    volume_pct_ = volume;
    // Applied on the control thread: playbin hands it to pulsesink, which
    // takes its PulseAudio lock (and playsink's), and the render thread must
    // not queue behind a state change holding them.
    control_.set_volume(tuner_muted_ ? 0.0 : volume, pipeline_ref());
}

double GstPlayer::get_volume() const {
    if (!initialized_) return 0.0;
    // What was last asked for — not a read-back: playbin's getter asks
    // pulsesink, which waits for a PulseAudio round trip.
    return volume_pct_.load();
}

std::shared_ptr<void> GstPlayer::pipeline_ref() const {
    if (!pipeline_) return {};
    return std::shared_ptr<void>(gst_object_ref(pipeline_),
                                 [](void* p) { gst_object_unref(p); });
}

void GstPlayer::apply_volume(double volume, const std::shared_ptr<void>& target) {
    if (!target) return;
    // GStreamer volume is 0.0 to 1.0 (or more for boost)
    g_object_set(G_OBJECT(target.get()), "volume", volume / 100.0, nullptr);
}

void GstPlayer::execute(const PipelineCommand& cmd) {
    // CONTROL THREAD. Logs go to std::cerr (the journal), never spdlog: its
    // file sink is on the SD card and has one mutex, so a write stuck here
    // would hold the render thread's next log call too (utils/logger.h).
    if (!cmd.target) return;
    auto* pipeline = static_cast<GstElement*>(cmd.target.get());
    const auto started = std::chrono::steady_clock::now();
    auto to_null = [pipeline](const char* what) {
        if (gst_element_set_state(pipeline, GST_STATE_NULL) == GST_STATE_CHANGE_FAILURE) {
            std::cerr << "GstPlayer: failed to set the pipeline to NULL (" << what << ")"
                      << std::endl;
        }
        // NULL is synchronous; kept from the old stop() for a pipeline that
        // still reports a pending change.
        GstState current, pending;
        if (gst_element_get_state(pipeline, &current, &pending, GST_SECOND) ==
            GST_STATE_CHANGE_FAILURE) {
            std::cerr << "GstPlayer: pipeline did not reach NULL within 1 s (" << what
                      << ")" << std::endl;
        }
    };
    switch (cmd.op) {
        case PipelineOp::Stop:
            to_null("stop");
            // The decoder just let go of tens of MB; this thread can spare the
            // few ms. Not on a load: the next stream wants it straight back.
            utils::release_free_memory();
            if (!cmd.uri.empty()) {
                // It superseded a load that never ran: end where the old
                // synchronous load-then-stop ended (pipeline_control.h).
                flushed_generation_ = cmd.generation;
                g_object_set(G_OBJECT(pipeline), "uri", cmd.uri.c_str(), nullptr);
            }
            break;
        case PipelineOp::Load:
            to_null("load");
            // The appsink is empty now: what it receives from here on is
            // this load's stream (frames_current()).
            flushed_generation_ = cmd.generation;
            // Loads run ahead of queued volume changes. Apply the squelch
            // before PLAYING so the new station cannot leak a syllable.
            if (tuner_muted_) apply_volume(0.0, cmd.target);
            g_object_set(G_OBJECT(pipeline), "uri", cmd.uri.c_str(), nullptr);
            if (gst_element_set_state(pipeline, GST_STATE_PLAYING) ==
                GST_STATE_CHANGE_FAILURE) {
                std::cerr << "GstPlayer: state change to PLAYING failed for " << cmd.uri
                          << std::endl;
            }
            break;
        case PipelineOp::Play:
            if (gst_element_set_state(pipeline, GST_STATE_PLAYING) ==
                GST_STATE_CHANGE_FAILURE) {
                std::cerr << "GstPlayer: state change to PLAYING failed" << std::endl;
            }
            break;
        case PipelineOp::Pause:
            gst_element_set_state(pipeline, GST_STATE_PAUSED);
            break;
        case PipelineOp::Seek:
            if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                         static_cast<GstSeekFlags>(cmd.seek_flags),
                                         cmd.seek_target_ns)) {
                // Which seek: a rejection that lands after forget_stream()
                // must not clear the NEXT stream's seek (update_state()).
                rejected_seek_serial_ = cmd.generation;
            }
            break;
        case PipelineOp::Audio:
            g_object_set(G_OBJECT(pipeline), "current-audio", cmd.audio_track, nullptr);
            break;
    }
    const double took =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (took >= 1.0) {
        // The render loop kept running meanwhile; before the control thread
        // this was a frozen screen, and past 10 s a watchdog kill.
        std::cerr << "GstPlayer: pipeline " << pipeline_op_name(cmd.op) << " took " << took
                  << " s (render loop unaffected)" << std::endl;
    }
}

void GstPlayer::update_state() {
    if (!initialized_ || !pipeline_) return;

    // The control thread has a command in hand or queued: the pipeline's
    // state, bus and queries describe a stream that is being replaced (or a
    // change in progress), and a stop/load holds the state lock. Leave it
    // alone; the stream was already forgotten, so nothing reads stale.
    if (control_.busy()) return;

    if (seek_in_progress_ && rejected_seek_serial_.load() == seek_serial_) {
        LOG_WARN("Seek was rejected by the pipeline; clearing in-flight flag");
        seek_in_progress_ = false;
    }

    // Drain the GStreamer bus. Historically we used gst_bus_add_watch, which
    // dispatches messages via the default GLib main context. The kiosk has
    // no g_main_loop_run on the render thread, so the watch never fired and
    // EOS / ERROR / state-changed / duration-changed messages were silently
    // swallowed — symptoms included intro EOS callbacks not firing on the
    // bus path (the controller compensated via position polling) and
    // mid-playback errors logging nothing. Polling here every frame on the
    // render thread delivers all the same messages without needing a main
    // loop. The bus_call() handler is unchanged; it's just dispatched from
    // a polling site now instead of GLib's watch system.
    GstBus* bus = gst_element_get_bus(pipeline_);
    if (bus) {
        GstMessage* msg;
        // A message handler can queue a command (ASYNC_DONE fires the next
        // coalesced seek): from then on the pipeline is the control
        // thread's, and the rest waits for the next frame.
        while (!control_.busy() && (msg = gst_bus_pop(bus)) != nullptr) {
            // bus_call returns gboolean for GLib main-loop convention; ignored here.
            (void)bus_call(bus, msg, this);
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
    }

    // Seek watchdog. If a FLUSH seek's ASYNC_DONE never arrives (a wedged
    // v4l2 decoder, a dropped bus message), seek_in_progress_ would stay
    // stuck true and silently swallow every future scrub — a different
    // flavor of the freeze we're fixing. After 2s with no completion,
    // recover: fire the latest pending target if the user is still
    // scrubbing (a fresh FLUSH frequently un-sticks the decoder), else
    // clear the flag so the next input fires normally. Note this only
    // re-fires when there's genuinely new input pending, so a truly idle
    // wedged decoder clears the flag once and then stops — it never busy-
    // loops FLUSH seeks on its own.
    if (seek_in_progress_) {
        auto elapsed = std::chrono::steady_clock::now() - seek_started_at_;
        if (elapsed > std::chrono::seconds(2)) {
            LOG_WARN("Seek did not complete within 2s; recovering");
            seek_in_progress_ = false;
            if (has_pending_seek_) fire_seek();
        }
    }
    if (control_.busy()) return;  // a seek queued above, or by the drain

    // Poll current pipeline state (non-blocking to avoid stalling render loop)
    GstState current_state, pending_state;
    GstStateChangeReturn ret = gst_element_get_state(pipeline_, &current_state, &pending_state, 0);

    // load_file(start > 0): fire the start seek on the first poll that sees
    // the pipeline prerolled (reached PAUSED, even if still heading to
    // PLAYING). Goes through request_seek so the coalescer serializes it
    // with any scrub and the seek watchdog covers it.
    {
        const bool prerolled = ret != GST_STATE_CHANGE_FAILURE &&
                               (current_state == GST_STATE_PAUSED ||
                                current_state == GST_STATE_PLAYING);
        if (auto start = deferred_start_.take_if_prerolled(prerolled)) {
            LOG_DEBUG("GstPlayer: prerolled, seeking to start offset {}s", *start);
            request_seek(static_cast<gint64>(*start * GST_SECOND),
                         GST_SEEK_FLAG_SNAP_NEAREST);
        }
    }

    if (ret == GST_STATE_CHANGE_SUCCESS || ret == GST_STATE_CHANGE_NO_PREROLL || ret == GST_STATE_CHANGE_ASYNC) {
        // Update our cached state
        bool was_playing = is_playing_;
        bool now_playing = (current_state == GST_STATE_PLAYING);

        // Hold is_playing_ steady through seek transitions. A FLUSH seek
        // takes the pipeline PLAYING → PAUSED → PLAYING, and during the
        // brief PAUSED window this poll would report not-playing. With
        // ret=ASYNC and pending=PLAYING, GStreamer is telling us "I'm
        // mid-transition back to PLAYING" — treat that as still playing
        // so state.video_active doesn't flicker (which would hide the
        // seek bar and skip video render frames).
        if (!now_playing && ret == GST_STATE_CHANGE_ASYNC
            && pending_state == GST_STATE_PLAYING) {
            now_playing = true;
        }

        // After EOS the pipeline legitimately REMAINS in PLAYING, so
        // without this gate the poll would overwrite bus_call's
        // is_playing_=false within the same update_state() call and the
        // player could never report "stopped" at natural end-of-stream
        // (Media Browser playback froze on the last frame forever). The
        // latch clears on stop()/load_file()/fire_seek().
        if (at_eos_.load()) {
            now_playing = false;
        }
        // Same for a fatal error: the pipeline can stay PLAYING (frozen
        // position) after posting GST_MESSAGE_ERROR. Before this gate the
        // poll re-set is_playing_=true every frame, so neither the
        // playlist auto-advance nor the stall watchdog could ever leave a
        // corrupt file. The latch clears only on stop()/load_file().
        if (has_error_.load()) {
            now_playing = false;
        }

        is_playing_ = now_playing;
        is_paused_ = (current_state == GST_STATE_PAUSED && !now_playing
                      && !has_error_.load());

        // Log when playback starts (decoder inspection deferred to avoid blocking render loop)
        if (!was_playing && now_playing) {
            LOG_DEBUG("Pipeline now playing");
            decoder_inspect_frames_ = 30; // Inspect after ~30 frames to let decoders settle
        }

        // Deferred decoder inspection (non-blocking, runs after pipeline has settled)
        // Guarded by decoder_inspected_ to avoid duplicate inspection (bus_call also inspects)
        if (decoder_inspect_frames_ > 0 && !decoder_inspected_) {
            decoder_inspect_frames_--;
            if (decoder_inspect_frames_ == 0) {
                decoder_inspected_ = true;
                GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipeline_));
                GValue item = G_VALUE_INIT;
                bool done = false;
                while (!done) {
                    switch (gst_iterator_next(it, &item)) {
                        case GST_ITERATOR_OK: {
                            GstElement* element = GST_ELEMENT(g_value_get_object(&item));
                            gchar* name = gst_element_get_name(element);
                            GstElementFactory* factory = gst_element_get_factory(element);

                            if (factory) {
                                const gchar* factory_name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
                                if (factory_name && (strstr(factory_name, "dec") || strstr(factory_name, "avdec") ||
                                                   strstr(factory_name, "v4l2") || strstr(factory_name, "omx") ||
                                                   strstr(factory_name, "mmal"))) {
                                    LOG_DEBUG("  Decoder: {} ({})", name, factory_name);
                                }
                            }

                            g_free(name);
                            g_value_reset(&item);
                            break;
                        }
                        case GST_ITERATOR_RESYNC:
                            gst_iterator_resync(it);
                            break;
                        case GST_ITERATOR_ERROR:
                        case GST_ITERATOR_DONE:
                            done = true;
                            break;
                    }
                }
                gst_iterator_free(it);
            }
        }
    }

    // Update position/duration periodically — unless a seek this call
    // queued (the ASYNC_DONE handler, the seek watchdog, the deferred start)
    // is being carried out right now: the next frame asks.
    if (!control_.busy()) update_position();
}

void GstPlayer::update_position() {
    if (!initialized_ || !pipeline_) return;

    // Update position and duration — the frame's one real query of each;
    // the getters reuse these for the rest of the frame (query_cache.h).
    // A failed query leaves its memo stale so the getters retry.
    const std::int64_t now = QueryCache::now_ns();
    gint64 pos, dur;
    if (gst_element_query_position(pipeline_, GST_FORMAT_TIME, &pos)) {
        position_ = static_cast<double>(pos) / GST_SECOND;
        position_query_.store(now);
    } else {
        position_query_.invalidate();
    }
    if (gst_element_query_duration(pipeline_, GST_FORMAT_TIME, &dur)) {
        duration_ = static_cast<double>(dur) / GST_SECOND;
        duration_query_.store(now);
    } else {
        duration_query_.invalidate();
    }
}

void GstPlayer::set_audio_device(const std::string& pulse_device) {
    pulse_device_ = pulse_device;

    // If pipeline is already running, update the pulsesink device property
    if (initialized_ && playbin_) {
        GstElement* audio_sink = nullptr;
        g_object_get(G_OBJECT(playbin_), "audio-sink", &audio_sink, nullptr);
        if (audio_sink) {
            g_object_set(G_OBJECT(audio_sink), "device", pulse_device.c_str(), nullptr);
            gst_object_unref(audio_sink);
            LOG_DEBUG("Updated pulsesink device to: {}", pulse_device);
        }
    }
}

void GstPlayer::cleanup() {
    // No bus watch to remove — bus messages are now drained via polling
    // in update_state(). When the render loop stops calling update_state(),
    // any remaining bus messages will be dropped with the bus when the
    // pipeline is set to GST_STATE_NULL below.
    if (pipeline_) {
        // The control thread may still be acting on this pipeline: drop what
        // it has not started (a queued load would only start a stream to be
        // torn down) and wait for the command in hand. Callers are the game
        // launch (watchdog disarmed by the session bracket) and shutdown —
        // never the playing loop — so waiting here is allowed; the old
        // synchronous teardown waited on the same read.
        const auto waited_from = std::chrono::steady_clock::now();
        control_.cancel_pending();
        control_.wait_idle();
        const double waited = std::chrono::duration<double>(
                                  std::chrono::steady_clock::now() - waited_from).count();
        if (waited >= 1.0) {
            std::cerr << "GstPlayer::cleanup waited " << waited
                      << " s for the pipeline's control thread" << std::endl;
        }
        gst_element_set_state(pipeline_, GST_STATE_NULL);
        gst_object_unref(pipeline_);
        pipeline_ = nullptr;
        playbin_ = nullptr;
        appsink_ = nullptr;
    }
    initialized_ = false;
    flushed_generation_ = stream_generation_;  // nothing of it can be pulled
    // The stream went with the pipeline. stop() is a no-op from here on (not
    // initialized) and initialize() builds an empty playbin whose queries
    // all fail, so nothing else would ever clear this: see forget_stream().
    forget_stream();
}

} // namespace video
