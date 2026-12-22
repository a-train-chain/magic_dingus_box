#include "media_browser/radarr/radarr_client.h"
#include "media_browser/radarr/radarr_parsers.h"
#include "media_browser/saved_lists.h"
#include "media_browser/http/http_request.h"

#include <curl/curl.h>
#include <json/json.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <thread>

namespace media_browser {

namespace {
// Radarr is a localhost service (127.0.0.1:7878, published from Gluetun's
// netns). Connect bound matches ProwlarrClient's — the same kind of *arr
// endpoint on the same netns — so a dead Radarr fails in 3 s instead of
// burning the whole request budget; the total timeouts are unchanged.
constexpr long kConnectTimeoutSecs = 3;

http::Request radarr_request(http::Method m, const std::string& url,
                             const std::string& api_key, long timeout_secs) {
    http::Request r;
    r.method = m;
    r.url = url;
    r.headers = {"X-Api-Key: " + api_key};
    r.timeout_secs = timeout_secs;
    r.connect_timeout_secs = kConnectTimeoutSecs;
    return r;
}
}  // namespace

RadarrClient::RadarrClient(Config config) : cfg_(std::move(config)) {
    // Normalize prefixes so prefix matching can't fall for /library2/foo.
    cfg_.container_library_prefix =
        RadarrClient::normalize_prefix(cfg_.container_library_prefix);
    cfg_.host_library_prefix =
        RadarrClient::normalize_prefix(cfg_.host_library_prefix);

    curl_global_init(CURL_GLOBAL_DEFAULT);
}

RadarrClient::~RadarrClient() {
    curl_global_cleanup();
}

std::string RadarrClient::http_get(const std::string& path) {
    return http_get_long(path, cfg_.timeout_secs);
}

std::string RadarrClient::http_get_long(const std::string& path, int timeout_secs) {
    return http_get_result(path, timeout_secs).body;
}

RadarrClient::HttpGetResult
RadarrClient::http_get_result(const std::string& path, int timeout_secs) {
    auto resp = http::request(radarr_request(
        http::Method::Get, cfg_.base_url + path, cfg_.api_key, timeout_secs));
    if (!resp.transport_ok()) {
        set_error(resp.error);
        return {{}, std::move(resp.error)};
    }
    if (resp.status >= 400) {
        std::ostringstream os; os << "HTTP " << resp.status;
        std::string error = os.str();
        set_error(error);
        return {{}, std::move(error)};
    }
    return {std::move(resp.body), {}};
}

std::chrono::steady_clock::time_point RadarrClient::metadata_retry_now() const {
    return std::chrono::steady_clock::now();
}

void RadarrClient::wait_for_metadata_retry(std::chrono::milliseconds delay) {
    std::this_thread::sleep_for(delay);
}

std::string RadarrClient::http_post(const std::string& path, const std::string& body) {
    auto r = http_post_result(path, body);
    return (r.http_code > 0 && r.http_code < 400) ? std::move(r.body)
                                                  : std::string{};
}

RadarrClient::HttpPostResult
RadarrClient::http_post_result(const std::string& path, const std::string& body) {
    HttpPostResult out;
    auto req = radarr_request(http::Method::Post, cfg_.base_url + path,
                              cfg_.api_key, cfg_.timeout_secs);
    req.headers.push_back("Content-Type: application/json");
    req.body = body;
    auto resp = http::request(req);
    if (!resp.transport_ok()) {
        set_error(resp.error);
        // No complete answer: report no status even if headers arrived
        // (a dropped body after a 2xx is still "we don't know").
        // never_sent only for failures that happen before a single byte
        // can reach Radarr — everything else may have been acted on.
        const CURLcode rc = resp.curl_code;
        out.never_sent = rc == CURLE_FAILED_INIT ||
                         rc == CURLE_COULDNT_RESOLVE_HOST ||
                         rc == CURLE_COULDNT_RESOLVE_PROXY ||
                         rc == CURLE_COULDNT_CONNECT ||
                         rc == CURLE_UNSUPPORTED_PROTOCOL ||
                         rc == CURLE_URL_MALFORMAT;
        return out;
    }
    out.http_code = resp.status;
    if (resp.status >= 400) {
        std::ostringstream os; os << "HTTP " << resp.status << ": " << resp.body;
        set_error(os.str());
    }
    out.body = std::move(resp.body);
    return out;
}

long RadarrClient::http_delete(const std::string& path) {
    auto resp = http::request(radarr_request(
        http::Method::Delete, cfg_.base_url + path, cfg_.api_key,
        cfg_.timeout_secs));
    // 0 = transport failure (no status line); any real code is returned
    // as-is, including >=400, so the caller's verdict never depends on a
    // cross-thread read of last_error_.
    if (!resp.transport_ok()) { set_error(resp.error); return 0; }
    if (resp.status >= 400) {
        std::ostringstream os; os << "HTTP " << resp.status;
        set_error(os.str());
    }
    return resp.status;
}

bool RadarrClient::is_reachable() {
    return !http_get("/ping").empty();
}

std::optional<SystemStatus> RadarrClient::get_status() try {
    auto resp = http_get("/api/v3/system/status");
    if (resp.empty()) return std::nullopt;
    return RadarrParsers::parse_system_status(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_status: unexpected response shape: {}", e.what());
    return {};
}

std::vector<MovieSearchHit> RadarrClient::lookup(const std::string& query) try {
    // URL-encode query (minimal)
    std::string encoded;
    for (char c : query) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            encoded += c;
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned char>(c));
            encoded += buf;
        }
    }
    auto resp = http_get("/api/v3/movie/lookup?term=" + encoded);
    if (resp.empty()) return {};
    return RadarrParsers::parse_movie_lookup(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] lookup: unexpected response shape: {}", e.what());
    return {};
}

std::optional<std::vector<Movie>> RadarrClient::get_library_checked() try {
    auto resp = http_get("/api/v3/movie");
    if (resp.empty()) return std::nullopt;
    auto library = RadarrParsers::parse_movie_list(resp);
    if (library.empty() && !is_empty_json_array(resp)) {
        // A 200 with an error page or object in it. Not an empty library.
        spdlog::warn("[radarr] get_library_checked: the answer is not a list");
        return std::nullopt;
    }
    last_known_.set(library);
    if (saved_lists_ != nullptr) saved_lists_->save(SavedLists::kMovies, std::move(resp));
    return library;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_library_checked: unexpected response shape: {}", e.what());
    return {};
}

void RadarrClient::set_saved_lists(SavedLists* saved) try {
    saved_lists_ = saved;
    if (saved == nullptr) return;
    const std::string body = saved->get(SavedLists::kMovies);
    if (!body.empty()) last_known_.set(RadarrParsers::parse_movie_list(body));
} catch (const std::exception& e) {
    spdlog::error("[radarr] saved library: unexpected shape: {}", e.what());
}

std::vector<Movie> RadarrClient::get_library() {
    return get_library_checked().value_or(std::vector<Movie>{});
}

std::optional<Movie> RadarrClient::get_movie(int radarr_id) try {
    auto resp = http_get("/api/v3/movie/" + std::to_string(radarr_id));
    if (resp.empty()) return std::nullopt;
    auto movie = RadarrParsers::parse_movie(resp);
    if (movie) {
        // A download landed (or its file went): the film page polls one film,
        // and the last known library must not say otherwise.
        last_known_.edit([&](std::vector<Movie>& all) {
            for (auto& x : all) {
                if (x.radarr_id != movie->radarr_id) continue;
                if (x.has_file == movie->has_file &&
                    x.file_container_path == movie->file_container_path) {
                    return false;
                }
                x = *movie;
                return true;
            }
            return false;
        });
    }
    return movie;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_movie: unexpected response shape: {}", e.what());
    return {};
}

bool RadarrClient::add_movie(int tmdb_id, int quality_profile_id, bool monitor,
                             const std::function<bool()>& cancelled) try {
    set_error({});

    // Radarr v3 requires the full movie record (title, year, slug, images,
    // minimumAvailability, etc.) when POSTing to /api/v3/movie. The minimum
    // {tmdbId, qualityProfileId} payload that older Radarr versions accepted
    // now returns 400 Validation failed. Pattern: lookup the movie via TMDB
    // first to get the full object, then mutate the bits we control.
    std::string lookup_path = "/api/v3/movie/lookup?term=tmdb:"
                            + std::to_string(tmdb_id);
    std::string lookup_resp;
    std::string lookup_failure;
    const auto retry_window = std::chrono::milliseconds(
        std::max(0, cfg_.metadata_lookup_retry_window_ms));
    const auto retry_deadline = metadata_retry_now() + retry_window;
    int attempt = 0;
    for (;;) {
        ++attempt;
        HttpGetResult lookup = http_get_result(lookup_path, cfg_.timeout_secs);
        lookup_resp = std::move(lookup.body);
        if (!lookup_resp.empty()) {
            // An earlier attempt may have recorded HTTP 503. The operation
            // recovered, so do not leave that transient error behind.
            set_error({});
            break;
        }

        lookup_failure = std::move(lookup.error);
        if (cancelled && cancelled()) {
            set_error("Radarr add cancelled for tmdb:" +
                      std::to_string(tmdb_id));
            spdlog::info("[radarr] add_movie: metadata retry for tmdb:{} "
                         "cancelled after {} attempt(s)", tmdb_id, attempt);
            return false;
        }
        const auto now = metadata_retry_now();
        if (now >= retry_deadline) break;

        auto delay = std::chrono::milliseconds(
            std::max(1, cfg_.metadata_lookup_retry_delay_ms));
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            retry_deadline - now);
        if (delay > remaining) delay = remaining;
        spdlog::warn("[radarr] metadata lookup tmdb:{} failed ({}, attempt "
                     "{}); waiting {}ms for VPN recovery",
                     tmdb_id,
                     lookup_failure.empty() ? "no response" : lookup_failure,
                     attempt, delay.count());
        wait_for_metadata_retry(delay);
    }
    if (lookup_resp.empty()) {
        std::string message = "Radarr metadata lookup unavailable for tmdb:"
                            + std::to_string(tmdb_id);
        if (!lookup_failure.empty()) message += " (" + lookup_failure + ")";
        set_error(std::move(message));
        spdlog::error("[radarr] add_movie: {}", last_error_on_this_thread());
        return false;
    }

    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(lookup_resp);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        set_error("Radarr lookup parse failed: " + err);
        spdlog::error("[radarr] add_movie: {}", last_error_on_this_thread());
        return false;
    }

    // Lookup endpoint returns either a single object or an array depending
    // on the Radarr version. Normalize to single object.
    Json::Value movie;
    if (root.isArray()) {
        if (root.size() == 0) {
            set_error("Radarr lookup returned no results");
            spdlog::error("[radarr] add_movie: {}", last_error_on_this_thread());
            return false;
        }
        movie = root[0u];
    } else if (root.isObject()) {
        movie = root;
    } else {
        set_error("Radarr lookup returned unexpected JSON shape");
        spdlog::error("[radarr] add_movie: {}", last_error_on_this_thread());
        return false;
    }

    // Mutate the bits we own. Pick the first registered root folder so
    // we don't have to hardcode a path that might not exist on every
    // install.
    //
    // minimumAvailability=announced — let Radarr search/grab the moment
    // a release surfaces, regardless of TMDB's release-status string.
    // The original "released" default left users staring at "Awaiting
    // Release" forever for movies still in their theatrical window
    // (TMDB doesn't flip status to Released until digital/physical
    // home release dates land, which can lag theatrical by months —
    // verified in production with The Super Mario Galaxy Movie 2026).
    // The kiosk's quality scoring already filters out junk releases
    // (telesync, CAM, low-seeder, oversized) so flipping to
    // "announced" doesn't degrade the grab quality — it just
    // unblocks the search gate. Users who add a movie are
    // intentionally requesting it; they'd rather have a Webrip
    // grabbed today than wait three months for a Bluray.
    auto roots = get_root_folders();
    if (roots.empty()) {
        set_error("No root folder configured in Radarr");
        spdlog::error("[radarr] add_movie: {}", last_error_on_this_thread());
        return false;
    }
    movie["qualityProfileId"]    = quality_profile_id;
    movie["rootFolderPath"]      = roots.front().path;
    movie["monitored"]           = monitor;
    movie["minimumAvailability"] = "announced";
    Json::Value addOptions;
    addOptions["searchForMovie"] = monitor;
    addOptions["monitor"]        = "movieOnly";
    addOptions["addMethod"]      = "manual";
    movie["addOptions"]          = addOptions;

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    std::string body = Json::writeString(wb, movie);

    auto resp = http_post("/api/v3/movie", body);
    if (resp.empty()) {
        // last_error_ already set by http_post on failure.
        spdlog::error("[radarr] add_movie POST failed: {}", last_error_on_this_thread());
        return false;
    }
    spdlog::info("[radarr] add_movie ok: tmdb_id={} title='{}' rootFolder='{}'",
                 tmdb_id,
                 movie.get("title", "?").asString(),
                 roots.front().path);
    return true;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] add_movie: unexpected response shape: {}", e.what());
    return {};
}

bool RadarrClient::remove_movie(int radarr_id, bool delete_files) {
    std::string path = "/api/v3/movie/" + std::to_string(radarr_id)
                     + "?deleteFiles=" + (delete_files ? "true" : "false");
    set_error({});
    const long code = http_delete(path);
    // In-band verdict: this call's own status line, nothing shared. The
    // old last_error().empty() read could be false-failed by a concurrent
    // library-poll error landing in the window after a successful DELETE.
    const bool removed = code > 0 && code < 400;
    if (removed) {
        last_known_.edit([&](std::vector<Movie>& all) {
            all.erase(std::remove_if(all.begin(), all.end(),
                                     [&](const Movie& x) { return x.radarr_id == radarr_id; }),
                      all.end());
            return true;
        });
        if (saved_lists_ != nullptr) saved_lists_->drop_entry(SavedLists::kMovies, radarr_id);
    }
    return removed;
}

bool RadarrClient::trigger_search(int radarr_id) {
    std::ostringstream body;
    body << R"({"name":"MoviesSearch","movieIds":[)" << radarr_id << R"(]})";
    auto resp = http_post("/api/v3/command", body.str());
    return !resp.empty();
}

std::optional<std::vector<QueueItem>> RadarrClient::get_queue_checked() try {
    auto resp = http_get("/api/v3/queue?pageSize=100");
    if (resp.empty()) return std::nullopt;

    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string parse_error;
    std::istringstream input(resp);
    if (!Json::parseFromStream(rb, input, &root, &parse_error) ||
        !root.isObject() || !root["records"].isArray()) {
        set_error("Invalid Radarr queue response");
        return std::nullopt;
    }
    return RadarrParsers::parse_queue(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_queue_checked: unexpected response shape: {}", e.what());
    return {};
}

std::vector<QueueItem> RadarrClient::get_queue() {
    return get_queue_checked().value_or(std::vector<QueueItem>{});
}

ActiveSearches RadarrClient::get_active_searches() try {
    auto resp = http_get("/api/v3/command");
    if (resp.empty()) return {};
    return RadarrParsers::parse_active_searches(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_active_searches: unexpected response shape: {}", e.what());
    return {};
}

bool RadarrClient::cancel_queue_item(int queue_id) {
    set_error({});
    const long code = http_delete("/api/v3/queue/" + std::to_string(queue_id)
                                  + "?removeFromClient=true&blocklist=false");
    return code > 0 && code < 400;
}

GrabOutcome RadarrClient::grab_release(const Json::Value& release) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    std::string body = Json::writeString(w, release);
    // Classified from THIS call's transport result, not a later
    // last_error() read (shared with every background poll).
    const HttpPostResult r = http_post_result("/api/v3/release", body);
    if (r.http_code > 0 && r.http_code < 400) return GrabOutcome::Grabbed;
    if (r.http_code >= 400 || r.never_sent) return GrabOutcome::Refused;
    return GrabOutcome::Unknown;
}

std::vector<Json::Value>
RadarrClient::get_releases_for_movie(int radarr_movie_id) try {
    // Interactive search — Radarr hits every Prowlarr-synced indexer
    // synchronously and merges results. Empirically takes 10-30s on a
    // 5-indexer pool; the standard 5s http_get timeout truncates the
    // call and returns empty (manifesting as "No releases found" in the
    // picker UI).
    std::string resp = http_get_long(
        "/api/v3/release?movieId=" + std::to_string(radarr_movie_id),
        /*timeout_secs=*/45);
    std::vector<Json::Value> out;
    if (resp.empty()) return out;
    Json::CharReaderBuilder b;
    Json::Value root;
    std::string err;
    std::istringstream is(resp);
    if (!Json::parseFromStream(b, is, &root, &err)) return out;
    if (!root.isArray()) return out;
    for (const auto& r : root) {
        if (r.isObject()) out.push_back(r);  // callers .get() on each
    }
    return out;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_releases_for_movie: unexpected response shape: {}", e.what());
    return {};
}

std::vector<std::string>
RadarrClient::get_movie_download_hashes(int movie_id) {
    return get_movie_download_hashes_checked(movie_id)
        .value_or(std::vector<std::string>{});
}

std::optional<std::vector<std::string>>
RadarrClient::get_movie_download_hashes_checked(int movie_id) try {
    // /history/movie, NOT the paged /history: the paged endpoint's filter is
    // `movieIds`, and it silently ignores `movieId` — so until 2026-12 this
    // returned the last 50 events of EVERY movie, and Confirm Remove deleted
    // other movies' torrents with their data (22-24 of 24 per removal,
    // measured on hardware). /history/movie is unpaged: a bare array of all
    // this movie's events, newest first.
    auto resp = http_get("/api/v3/history/movie?movieId="
                         + std::to_string(movie_id));
    if (resp.empty()) return std::nullopt;

    // Parse manually rather than going through RadarrParsers — we only
    // need one specific field (downloadId) and the history shape is
    // not used elsewhere, so adding a HistoryEntry type to radarr_types
    // would be over-engineering.
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(resp);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        set_error("history parse error");
        spdlog::warn("[radarr] history parse failed for movie {}: {}",
                     movie_id, err);
        return std::nullopt;
    }
    const Json::Value* records = nullptr;
    if (root.isObject() && root.isMember("records")) {
        records = &root["records"];
    } else if (root.isArray()) {
        records = &root;  // what /history/movie returns
    }
    if (!records || !records->isArray()) return std::nullopt;  // unknown shape = no answer

    // Collect distinct hashes; preserve insertion order so the most-
    // recent grab gets cleaned up first (small UX win — qBit's delete
    // is essentially synchronous from our perspective so this is
    // mostly cosmetic in the spdlog output).
    std::vector<std::string> out;
    out.reserve(4);  // realistically 1-2 per movie
    for (const auto& r : *records) {
        if (!r.isObject()) continue;
        // The caller deletes these torrents WITH their data, so a record is
        // used only when it names this movie — never on the filter's word.
        if (r.get("movieId", 0).asInt() != movie_id) continue;
        std::string id = r.get("downloadId", "").asString();
        if (id.empty()) continue;
        // Lowercase normalize — Radarr emits uppercase hex, qBit hash
        // comparison is case-insensitive in practice but we match
        // QbittorrentClient's lowercase storage convention.
        std::transform(id.begin(), id.end(), id.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (std::find(out.begin(), out.end(), id) == out.end()) {
            out.push_back(std::move(id));
        }
    }
    return out;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_movie_download_hashes_checked: unexpected response shape: {}", e.what());
    return std::nullopt;
}

std::vector<RadarrClient::HistoryEvent>
RadarrClient::get_history(int radarr_movie_id, int page_size) try {
    std::vector<HistoryEvent> out;
    // `movieIds`, plural: the paged endpoint silently ignores `movieId`.
    std::string path = "/api/v3/history?movieIds=" + std::to_string(radarr_movie_id) +
                       "&pageSize=" + std::to_string(page_size) +
                       "&sortKey=date&sortDirection=descending";
    std::string resp = http_get(path);
    if (resp.empty()) return out;
    Json::CharReaderBuilder b;
    Json::Value root;
    std::string err;
    std::istringstream is(resp);
    // A non-object root (array / string) would throw on root["records"].
    if (!Json::parseFromStream(b, is, &root, &err) || !root.isObject()) return out;
    const auto& recs = root["records"];
    if (!recs.isArray()) return out;
    for (const auto& r : recs) {
        if (!r.isObject()) continue;
        HistoryEvent e;
        e.id           = r.get("id", 0).asInt();
        e.movie_id     = r.get("movieId", 0).asInt();
        e.event_type   = r.get("eventType", "").asString();
        e.source_title = r.get("sourceTitle", "").asString();
        e.date_iso     = r.get("date", "").asString();
        out.push_back(std::move(e));
    }
    return out;
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_history: unexpected response shape: {}", e.what());
    return {};
}

std::vector<QualityProfile> RadarrClient::get_quality_profiles() try {
    auto resp = http_get("/api/v3/qualityprofile");
    if (resp.empty()) return {};
    return RadarrParsers::parse_quality_profiles(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_quality_profiles: unexpected response shape: {}", e.what());
    return {};
}

std::vector<RootFolder> RadarrClient::get_root_folders() try {
    auto resp = http_get("/api/v3/rootfolder");
    if (resp.empty()) return {};
    return RadarrParsers::parse_root_folders(resp);
} catch (const std::exception& e) {
    // Unexpected JSON shape/type (Json::LogicError): report failure — the
    // empty/nullopt/false this returns is each method's normal failure
    // value — instead of letting it escape into a worker and terminate.
    spdlog::error("[radarr] get_root_folders: unexpected response shape: {}", e.what());
    return {};
}

std::string RadarrClient::resolve_host_path(const std::string& container_path) const {
    if (container_path.empty()) return container_path;
    // Primary: the configured container prefix.
    if (container_path.rfind(cfg_.container_library_prefix, 0) == 0) {
        return cfg_.host_library_prefix +
               container_path.substr(cfg_.container_library_prefix.size());
    }
    // Fallback: the compose mounts BOTH /data/library and /library into the
    // container at the same host library dir, and an install may store
    // either style in radarr.db depending on when its root folder was
    // migrated. Try the known alternates (each normalized to end in '/' so
    // /library2 can't false-match) so Play works regardless of which one
    // Radarr recorded, without an env override on every box.
    for (const std::string& alt : {std::string("/data/library/"),
                                   std::string("/library/")}) {
        if (alt != cfg_.container_library_prefix &&
            container_path.rfind(alt, 0) == 0) {
            return cfg_.host_library_prefix +
                   container_path.substr(alt.size());
        }
    }
    spdlog::warn("[radarr] resolve_host_path: '{}' does not match prefix "
                 "'{}'; passing through unchanged",
                 container_path, cfg_.container_library_prefix);
    return container_path;
}

std::string RadarrClient::normalize_prefix(std::string s) {
    if (s.empty()) return s;
    if (s.back() != '/') s.push_back('/');
    return s;
}

}  // namespace media_browser
