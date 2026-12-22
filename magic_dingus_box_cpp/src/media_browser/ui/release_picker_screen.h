#pragma once

// ReleasePickerScreen — manual override of Radarr's auto-pick.
//
// Data flow: Detail screen (or the StallPromptModal "Pick another" branch)
// invokes `load_async()` with the Radarr movie id. The picker spawns a
// worker thread that calls RadarrClient::get_releases_for_movie (Radarr's
// /api/v3/release?movieId=X — a 14-25s indexer round-trip), then drains
// the parsed candidates into the rendered state on a future update()
// tick. While the load is in flight render() shows a "Loading releases…"
// state with a dot animation; SELECT/DPad are gated until results land
// so the user can't grab a non-existent row. The synchronous
// set_candidates() entry point is preserved for unit tests + any future
// caller that already has Json results in hand.

#include "media_browser/ui/mb_screen.h"
#include "platform/input_manager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

#include <json/json.h>

#include "media_browser/radarr/radarr_client.h"  // GrabOutcome
#include "media_browser/release_playability.h"
#include "media_browser/ui/worker_pool.h"
#include <vector>

namespace media_browser {
class RadarrClient;
class DownloadWatchdog;
}

namespace ui { class Renderer; }

namespace media_browser::ui {

class ReleasePickerScreen : public MbScreen {
public:
    // One row in the picker. Built from a Prowlarr ReleaseRecord (and
    // optionally enriched with Radarr's own scoring once we wire that in).
    using Playability = ::media_browser::Playability;

    struct ReleaseCandidate {
        std::string title;
        std::string indexer;
        int         indexer_id = 0;   // Radarr's indexerId — required to grab
        std::string guid;
        std::string download_url;
        int         seeders   = 0;
        int         leechers  = 0;
        long long   size_bytes = 0;
        std::string codec;       // "x264" / "x265" / "AV1" / "" (parsed from title)
        std::string resolution;  // "720p" / "1080p" / "2160p" / ""
        std::string source;      // "BluRay" / "WEB-DL" / "WEBRip" / "HDTV" / ""
        int         score        = 0;     // Radarr custom-format score, if known
        bool        would_auto_pick = false;  // gold-border highlight
        bool        below_threshold = false;  // dim red — score < minFormatScore
        bool        rejected = false;  // Radarr's own verdict: it won't take it
        // Display-compatibility verdict + a short human reason (e.g.
        // "HDR", "10-bit", "AV1 — no decoder"). Populated by
        // classify_playability() in set_candidates(). Unplayable rows
        // are sorted to the bottom and can't be SELECTed.
        Playability playability = Playability::Ideal;
        std::string playability_reason;
    };

    explicit ReleasePickerScreen(::media_browser::RadarrClient& radarr);
    ~ReleasePickerScreen();

    // Set the candidates to display. Caller passes raw rows; the screen
    // sorts (seeders desc, score desc) and decorates (would_auto_pick on
    // the highest-scoring above-threshold row, below_threshold on each
    // sub-floor row) before storing. Resets focus + scroll.
    //
    // Called by the load_async() worker drain in update(); also exposed
    // as a public entry point for unit tests + any future caller that
    // already has parsed candidates in hand.
    void set_candidates(std::string movie_title,
                        std::vector<ReleaseCandidate> rows);

    // Async-load state. The picker tracks whether a worker thread is
    // currently fetching releases from Radarr; render() branches on this
    // to show a "Loading…" state vs the populated row list, and
    // handle_input() gates SELECT/DPad while loading so the user can't
    // grab a non-existent row.
    enum class LoadState { Idle, Loading, Ready, Failed };

    // Kicks off a worker thread that calls
    // radarr_.get_releases_for_movie(radarr_movie_id) and parses the
    // JSON into ReleaseCandidate rows. Returns immediately. The picker
    // shows its Loading state until update() drains the worker's
    // result. Subsequent calls cancel any in-flight load via the
    // generation counter (the older worker runs to completion in the
    // background and silently discards its result).
    //
    // Required because Radarr's interactive search across the indexer
    // pool blocks for 14-25s. Running it on the UI thread froze the
    // kiosk render loop long enough to trip systemd's watchdog (was
    // 10s, bumped to 30s as a band-aid in v1.7.x — this commit reverts
    // that). Mirrors ProwlarrClient::search_async + BrowseScreen +
    // DetailScreen's worker patterns: detached worker, generation
    // counter, mutex-guarded result slot drained by update().
    void load_async(int radarr_movie_id, std::string movie_title);

    LoadState load_state() const { return load_state_.load(); }

    // Optional download-stall watchdog. Set by main.cpp at startup; if
    // null the screen skips watchdog registration (e.g. unit-test builds
    // that don't construct one). The SELECT branch of handle_input()
    // registers a watch on a successful grab so a stalled torrent can
    // later surface the StallPromptModal.
    void set_watchdog(::media_browser::DownloadWatchdog* w) { watchdog_ = w; }

    // The tmdb_id of the movie whose releases are being picked. Set by
    // main.cpp's picker callback (which fires from DetailScreen) just
    // before the dispatcher transitions us in. Required so a successful
    // grab can register a watch keyed on the movie.
    void set_movie_tmdb_id(int tmdb_id) { tmdb_id_ = tmdb_id; }

    // MbScreen overrides.
    Screen handle_input(const std::vector<platform::InputEvent>& events) override;
    void   render(::ui::Renderer& r, int screen_w, int screen_h) override;
    // Drains a finished worker's result into rows_ when load_state_ ==
    // Ready. Cheap atomic load most frames. Defined out-of-line in the
    // .cpp — the test binary doesn't link release_picker_screen.cpp.
    void   update() override;

    // Static helpers — defined inline so the unit-test binary (which
    // does NOT link release_picker_screen.cpp because that would pull
    // in Renderer + Toast symbols) can exercise them directly.
    static Playability classify_playability(const std::string& title,
                                            std::string* reason_out = nullptr) {
        return ::media_browser::classify_playability(title, reason_out);
    }

    // One entry of Radarr's /api/v3/release. Throws on a wrong-typed field.
    static ReleaseCandidate candidate_from_json(const Json::Value& r) {
        ReleaseCandidate c;
        c.title        = r.get("title", "").asString();
        c.indexer      = r.get("indexer", "").asString();
        c.indexer_id   = r.get("indexerId", 0).asInt();
        c.guid         = r.get("guid", "").asString();
        c.download_url = r.get("downloadUrl", "").asString();
        c.seeders      = r.get("seeders", 0).asInt();
        c.leechers     = r.get("leechers", 0).asInt();
        c.size_bytes   = r.get("size", 0).asInt64();
        c.score        = r.get("customFormatScore", 0).asInt();
        c.rejected     = r.get("rejected", false).asBool();
        // Cheap title-based parsing for the picker's column badges. Radarr's
        // /api/v3/release response also carries a structured `quality` block
        // we could plumb through, but the picker columns only need short
        // string tags and the title regex covers ~95% of releases without
        // wiring up a new parser.
        auto match_first = [](const std::string& h,
                              std::initializer_list<const char*> ns) {
            for (auto* n : ns) {
                if (h.find(n) != std::string::npos) return std::string(n);
            }
            return std::string{};
        };
        c.codec      = match_first(c.title,
            {"x264", "x265", "h264", "h265", "AV1", "HEVC"});
        c.resolution = match_first(c.title,
            {"720p", "1080p", "2160p", "4K"});
        c.source     = match_first(c.title,
            {"BluRay", "WEB-DL", "WEBRip", "HDTV", "BDRip"});
        return c;
    }

    // What the screen says when it has no rows to show. Idle = Radarr
    // answered and there was nothing in it.
    struct StatusText {
        std::string message;
        std::string hint;
    };
    static StatusText status_text(LoadState state) {
        switch (state) {
            case LoadState::Loading:
                return {"Looking for downloads",
                        "This asks every download site, so it can take a "
                        "minute or more."};
            case LoadState::Failed:
                return {"Couldn't get the list of downloads",
                        "The download sites took too long or didn't answer. "
                        "Go back and try again."};
            case LoadState::Idle:
            case LoadState::Ready:
                break;
        }
        // Owned films can be picked for too, and nothing searches again for
        // those, so this promises nothing.
        return {"No downloads found",
                "Nothing turned up this time. Try again later."};
    }

    static void sort_candidates(std::vector<ReleaseCandidate>& rows) {
        std::sort(rows.begin(), rows.end(),
                  [](const ReleaseCandidate& a, const ReleaseCandidate& b) {
                      // Unplayable always sinks below playable. Within the
                      // playable set, Ideal (hardware H.264) outranks
                      // Degraded (HEVC) so the smooth options float up
                      // even when an HEVC release has more seeders.
                      auto tier = [](const ReleaseCandidate& c) {
                          switch (c.playability) {
                              case Playability::Ideal:      return 0;
                              case Playability::Degraded:   return 1;
                              case Playability::Unplayable: return 2;
                          }
                          return 1;
                      };
                      int ta = tier(a), tb = tier(b);
                      if (ta != tb) return ta < tb;
                      if (a.seeders != b.seeders) return a.seeders > b.seeders;
                      return a.score > b.score;
                  });
    }

    static void flag_auto_pick_and_threshold(
        std::vector<ReleaseCandidate>& rows, int min_format_score) {
        int best_idx   = -1;
        int best_score = std::numeric_limits<int>::min();
        for (size_t i = 0; i < rows.size(); ++i) {
            rows[i].below_threshold = (rows[i].score < min_format_score);
            rows[i].would_auto_pick = false;
            // The "Radarr's pick" gold highlight must only ever land on a
            // release the kiosk can actually display. An Unplayable row
            // (HDR/4K/AV1/etc.) is never a valid auto-pick even if its
            // raw score is highest — skip it here so the highlight goes
            // to the best PLAYABLE above-threshold row instead. Nor one Radarr
            // rejected (too few seeders, wrong film, ...): it never picks those.
            if (rows[i].playability == Playability::Unplayable) continue;
            if (rows[i].rejected) continue;
            if (!rows[i].below_threshold && rows[i].score > best_score) {
                best_score = rows[i].score;
                best_idx   = static_cast<int>(i);
            }
        }
        if (best_idx >= 0) rows[best_idx].would_auto_pick = true;
    }

private:
    ::media_browser::RadarrClient& radarr_;
    std::string                    movie_title_;
    std::vector<ReleaseCandidate>  rows_;
    int                            focus_ = 0;
    int                            scroll_top_ = 0;
    static constexpr int           kVisibleRows = 6;

    // See setters above. Both default to "not wired" so unit tests that
    // construct the screen with just a RadarrClient still compile + run.
    ::media_browser::DownloadWatchdog* watchdog_ = nullptr;
    int                                tmdb_id_ = 0;

    // --- Async load state ------------------------------------------------
    // Mirrors the pattern in ProwlarrClient::search_async + DetailScreen
    // run_fetch: generation counter for cancellable loads, atomic state
    // flag for the UI's branch, mutex-protected pending result slot,
    // and a vector of every spawned worker for clean teardown.
    std::atomic<LoadState>            load_state_{LoadState::Idle};
    std::atomic<int>                  load_generation_{0};
    // The Radarr movie id of the in-flight (or most-recently-completed)
    // load. Stored separately from rows_/movie_title_ so the SELECT
    // grab path can also feed it to watchdog_->watch() — the watchdog
    // needs the radarr_movie_id to power the deep-link from the stall
    // modal "Pick another" button back into the picker.
    int                               loading_movie_id_ = 0;
    mutable std::mutex                load_mu_;
    std::vector<ReleaseCandidate>     pending_rows_;       // guarded by load_mu_
    std::string                       loading_title_;      // guarded by load_mu_
    std::chrono::steady_clock::time_point loading_started_at_{};

    // --- Async grab ------------------------------------------------------
    // grab_release is a 5 s-timeout POST and ran on the render thread
    // (WatchdogSec=10). One grab at a time on grab_worker_. While it runs
    // every input is swallowed, BTN4 included: the outcome decides where
    // the user goes and the watchdog registration (not thread-safe) must
    // happen on this thread — the wait is bounded by the client timeout.
    // drain_grab_result() runs at the top of handle_input (every frame).
    // grab_outcome_ is written before the release store to grab_done_ and
    // read only after the acquire exchange — that pair is the ordering.
    Screen drain_grab_result();
    std::thread                       grab_worker_;
    std::atomic<bool>                 grab_in_flight_{false};
    std::atomic<bool>                 grab_done_{false};
    GrabOutcome                       grab_outcome_ = GrabOutcome::Unknown;

    // Worker threads spawned during this screen's lifetime. Finished ones
    // are reaped (instant join, done flag) from load_async()/update();
    // the destructor joins the rest so a worker mid-CURL doesn't outlive
    // the screen and segfault on result publication. NEVER a blocking
    // join on the render thread: the old ">4 workers -> join the oldest"
    // reap could wait out a 45 s interactive search. Declared after every
    // member the workers touch (members destruct in reverse order).
    WorkerPool                        load_workers_;

    // Worker entry — runs on a background thread spawned by load_async.
    // Captures gen at spawn time and compares against load_generation_
    // before publishing so a stale worker (load_async called again
    // before this one returned) silently drops its result rather than
    // overwriting the new load's pending state.
    void run_load(int gen, int radarr_movie_id);
};

}  // namespace media_browser::ui
