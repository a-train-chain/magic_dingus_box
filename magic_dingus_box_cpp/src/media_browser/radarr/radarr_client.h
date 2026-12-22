#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <optional>
#include <json/json.h>
#include "media_browser/saved_lists.h"
#include "media_browser/radarr/radarr_types.h"

namespace media_browser {

// What a manual release grab did.
//   Grabbed — Radarr answered 2xx: the release is queued.
//   Refused — Radarr answered with an error status, or the request provably
//             never left the box: nothing was queued; picking again is safe.
//   Unknown — sent, but no answer (timeout / dropped connection): Radarr may
//             well have queued it. The UI must say "may have started —
//             check Queue", never "failed", or the user grabs twice.
enum class GrabOutcome { Grabbed, Refused, Unknown };

class RadarrClient {
public:
    struct Config {
        std::string base_url = "http://localhost:7878";
        std::string api_key;
        // HTTP timeout for all Radarr requests. Kept short so a stalled
        // Radarr instance doesn't freeze the kiosk main render thread while
        // get_queue() / is_reachable() are in-flight.
        int timeout_secs = 5;
        // Movie adds begin with a safe metadata GET through Gluetun. Let that
        // GET span one normal healthcheck/reconnect cycle without retrying the
        // POST that mutates the Radarr library. Tests set the delay to zero.
        int metadata_lookup_retry_window_ms = 45000;
        int metadata_lookup_retry_delay_ms = 1000;
        // Path translation for movie files: Radarr returns container-internal
        // paths and the kiosk runs on the host. The docker-compose repoints
        // Radarr's root folder to /data/library (with /downloads hardlink
        // support), so movieFile.path is "/data/library/...". Default the
        // container prefix to match; resolve_host_path also falls back to
        // the legacy "/library/" mount (the compose maps both to the same
        // host dir). Both prefixes are normalized to end in '/' by the
        // constructor (defense against /library2 false-matches).
        std::string container_library_prefix = "/data/library/";
        std::string host_library_prefix      = "/mnt/ssd/library/";
    };

    explicit RadarrClient(Config config);
    virtual ~RadarrClient();

    RadarrClient(const RadarrClient&) = delete;
    RadarrClient& operator=(const RadarrClient&) = delete;

    // Service health
    virtual bool is_reachable();
    virtual std::optional<SystemStatus> get_status();

    // Movie discovery
    virtual std::vector<MovieSearchHit> lookup(const std::string& query);
    virtual std::vector<Movie> get_library();
    // Library fetch with an explicit success signal (spec 1c): nullopt on
    // HTTP failure, a possibly-empty vector on success. get_library() keeps
    // its old bare-vector shape as a wrapper — an empty library and a failed
    // fetch were previously indistinguishable, which would have made For You
    // show "add movies to your library" on a full box whenever the GET
    // failed after a successful ping.
    virtual std::optional<std::vector<Movie>> get_library_checked();
    // The newest library Radarr gave any screen, from this run or an
    // earlier one (saved_lists.h); never null, empty when there is none. NOT
    // an answer: use it only where an old list is better than nothing, and
    // say it may be old. Any thread, no I/O.
    LastKnownList<Movie>::Ptr last_known_library() const { return last_known_.get(); }
    // Borrowed; outlives the client. Once, at startup, before any thread
    // calls this client: it reads the saved library back.
    void set_saved_lists(SavedLists* saved);
    virtual std::optional<Movie> get_movie(int radarr_id);

    // Library management
    // `cancelled` (optional) is polled between metadata-lookup attempts:
    // the lookup may retry for up to metadata_lookup_retry_window_ms
    // (45 s) waiting out a VPN reconnect, and a worker whose owner is
    // shutting down must not sit that out (the destructor joins it, and
    // the unit's TimeoutStopSec is 20 s). Cancelled = false, no POST.
    virtual bool add_movie(int tmdb_id, int quality_profile_id,
                           bool monitor = true,
                           const std::function<bool()>& cancelled = {});
    virtual bool remove_movie(int radarr_id, bool delete_files = false);
    virtual bool trigger_search(int radarr_id);

    // Queue / downloads. The checked shape distinguishes a successful empty
    // queue from an HTTP/transport failure; reachability-sensitive callers
    // must use it instead of consulting the shared last_error() afterward.
    virtual std::optional<std::vector<QueueItem>> get_queue_checked();
    virtual std::vector<QueueItem> get_queue();
    virtual bool cancel_queue_item(int queue_id);

    // Which movies Radarr is actively searching indexers for right now
    // (running MoviesSearch / MissingMoviesSearch commands). Powers the
    // "Searching indexers now…" state in the awaiting-release list.
    virtual ActiveSearches get_active_searches();

    // Grab a specific release picked by the user. The `release` JSON
    // must be an object previously returned from /api/v3/release?movieId=X
    // (or constructed with the same shape — at minimum guid + indexerId).
    // Classified in-band (see GrabOutcome): a POST that times out after
    // being sent may still have queued the download, and must not be
    // reported as a refusal the user answers with a second grab.
    virtual GrabOutcome grab_release(const Json::Value& release);

    // Fetch /api/v3/release?movieId=X — the list of releases Radarr would
    // consider for an interactive search of this movie. Each entry has
    // guid, indexerId, title, seeders, size, quality, customFormatScore, etc.
    // nullopt = no usable answer, which is not "none found". Up to 100 s.
    virtual std::optional<std::vector<Json::Value>>
    get_releases_for_movie(int radarr_movie_id);

    // Returns the distinct downloadId values (qBit info_hash) from
    // every "grabbed" event in this movie's Radarr history. Used by
    // DetailScreen::do_remove_confirm() to find torrents that may
    // still be seeding in qBittorrent for a movie the user is
    // deleting — the active-queue cancel path only catches downloads
    // currently in progress; finished+seeding torrents don't appear
    // there. Hashes are returned in lowercase for direct comparison with
    // QbittorrentClient (which normalizes to lowercase internally).
    //
    // CHECKED shape (SonarrClient::get_series_download_hashes_checked's
    // twin): nullopt on transport/HTTP failure or an unparseable body; an
    // engaged empty vector means Radarr answered and the movie has no
    // grab history. The Remove flow MUST use this one — "failed" and
    // "nothing to purge" were indistinguishable in the bare shape, and the
    // remove went on to delete the library record, orphaning every seeding
    // torrent with nothing left to find them by.
    virtual std::optional<std::vector<std::string>>
    get_movie_download_hashes_checked(int movie_id);
    // Bare-vector wrapper (empty on error). Do NOT use it to decide whether
    // anything is left to clean up; see the checked shape above.
    virtual std::vector<std::string> get_movie_download_hashes(int movie_id);

    struct HistoryEvent {
        int         id = 0;
        int         movie_id = 0;
        std::string event_type;       // grabbed, downloadFailed, downloadFolderImported, etc.
        std::string source_title;     // release title
        std::string date_iso;         // ISO 8601
    };

    // Recent history events for one movie. Returns most-recent-first.
    virtual std::vector<HistoryEvent> get_history(int radarr_movie_id, int page_size = 20);

    // Profiles
    virtual std::vector<QualityProfile> get_quality_profiles();
    virtual std::vector<RootFolder> get_root_folders();

    // Path translation for the movie file Radarr reports. Returns the host
    // path that GStreamer can open, given a container-internal path.
    // Unrecognized paths pass through unchanged with a warn-level log.
    std::string resolve_host_path(const std::string& container_path) const;

    const std::string& host_library_prefix() const { return cfg_.host_library_prefix; }

    // Trailing-slash normalization for path prefixes — exposed so main.cpp
    // can normalize env-var-supplied overrides at the same boundary the
    // constructor uses internally. Empty input passes through unchanged
    // (treated as "use default"); otherwise we ensure exactly one '/' at
    // the end. Defense against /library2/foo falsely matching /library.
    static std::string normalize_prefix(std::string s);

    // Diagnostics. Returns a COPY under the error mutex: screens read
    // this on the render thread while their workers run client calls
    // that write it — the old by-reference accessor was a data race on
    // std::string (torn reads, use-after-free of the old buffer).
    std::string last_error() const {
        std::lock_guard<std::mutex> lk(err_mtx_);
        return last_error_;
    }
    // The last error set on the CALLING thread (by any RadarrClient; ""
    // until one is set, and cleared by set_error({}) on this thread). A
    // worker that turns its own failed call into a message reads THIS:
    // last_error() is one member shared with every background poll, so
    // reading it after a failure can report another worker's error.
    std::string last_error_on_this_thread() const { return thread_error_slot(); }

    // POST outcome with the transport facts kept apart, for callers that
    // must classify a failure (grab_release). Public so tests can script it.
    struct HttpPostResult {
        std::string body;
        long http_code = 0;       // 0 = no HTTP status (transport failure)
        // True only when the request provably never reached Radarr (curl
        // init failure, unresolvable host, connection refused). A timeout
        // or a dropped connection AFTER sending is NOT never_sent.
        bool never_sent = false;
    };

protected:
    struct HttpGetResult {
        std::string body;
        std::string error;
    };

    void set_error(std::string msg) {
        thread_error_slot() = msg;
        std::lock_guard<std::mutex> lk(err_mtx_);
        last_error_ = std::move(msg);
    }
    static std::string& thread_error_slot() {
        thread_local std::string slot;
        return slot;
    }
    // Virtual for mocking (see radarr_mock.h)
    virtual std::string http_get(const std::string& path);
    // Body and failure cause travel together so a concurrent Radarr call
    // cannot overwrite the cause between the request and its caller's read.
    virtual HttpGetResult http_get_result(const std::string& path,
                                          int timeout_secs);
    virtual std::string http_post(const std::string& path, const std::string& body);
    // The transport behind http_post, keeping the status and the
    // never-sent fact. last_error side effects are unchanged.
    virtual HttpPostResult http_post_result(const std::string& path,
                                            const std::string& body);
    // Returns the HTTP status code; 0 is the ONE reserved "no answer" value
    // (transport failure — no status line). Callers branch on the code
    // IN-BAND (code > 0 && code < 400) instead of reading last_error()
    // afterwards: that read is a cross-thread split on the shared error
    // string once any background poll runs Radarr HTTP concurrently
    // (DetailScreen's library poll does). last_error side effects are
    // unchanged — the message is still set for diagnostics. Ported from
    // SonarrClient's identical fix.
    virtual long http_delete(const std::string& path);

    // Long-timeout GET for endpoints that do synchronous work upstream
    // (notably /api/v3/release?movieId=X, which kicks off an interactive
    // search across every Prowlarr-synced indexer and can take 10-30s).
    // Other endpoints use http_get() with the default cfg_.timeout_secs
    // (5s) so a stalled Radarr doesn't freeze the UI on routine calls.
    virtual std::string http_get_long(const std::string& path, int timeout_secs);

    // Time boundary for the safe metadata-GET retry loop. Virtualizing the
    // clock and wait keeps the production deadline deterministic in tests.
    virtual std::chrono::steady_clock::time_point metadata_retry_now() const;
    virtual void wait_for_metadata_retry(std::chrono::milliseconds delay);

    Config cfg_;

private:
    mutable std::mutex err_mtx_;
    std::string last_error_;  // guarded by err_mtx_ — set_error()/last_error()
    SavedLists* saved_lists_ = nullptr;
    LastKnownList<Movie> last_known_;
};

}  // namespace media_browser
