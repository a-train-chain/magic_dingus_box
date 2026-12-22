#include "media_browser/tmdb_client.h"
#include "media_browser/http/http_request.h"
#include "media_browser/saved_lists.h"

#include <curl/curl.h>
#include <json/json.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <sstream>
#include <thread>

namespace media_browser {

namespace {
constexpr const char* kApiBase = "https://api.themoviedb.org/3";
// Poster image size. w500 is ~500px wide — plenty of quality for the
// poster grid and far lighter on Pi SD-card IO / bandwidth than "original".
constexpr const char* kImageBase = "https://image.tmdb.org/t/p/w500";

// Percent-encode an arbitrary UTF-8 string for safe embedding in a URL
// query value. RFC 3986 unreserved characters pass through unchanged;
// everything else is %HH-encoded.
//
// Why hand-rolled instead of curl_easy_escape: the prior implementation
// allocated and destroyed a CURL handle on every call, which (a) is
// surprisingly expensive for what's logically a string transformation,
// and (b) silently fell through to passing the unencoded string when
// curl_easy_init() returned nullptr — producing a malformed URL that
// TMDB would reject with a 400, indistinguishable from a network error
// for the caller. This loop has no failure mode beyond OOM and is
// branch-predictable enough that the Pi's branch predictor handles it
// without measurable overhead in the search path.
static std::string url_encode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 3 / 2);  // Generous upper bound: ~50% growth.
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned char c : s) {
        const bool unreserved = (c >= 'A' && c <= 'Z')
                              || (c >= 'a' && c <= 'z')
                              || (c >= '0' && c <= '9')
                              || c == '-' || c == '_'
                              || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

// Converts a "/abc123.jpg" relative poster_path into a full URL. Handles
// empty paths (returns empty — the artwork cache treats that as "no art").
static std::string resolve_poster_url(const std::string& path) {
    if (path.empty()) return {};
    // TMDB consistently returns leading-slash paths; concatenating is safe.
    return std::string(kImageBase) + path;
}

// Year from an ISO "YYYY-MM-DD". 0 when absent or unparseable. Moved out of
// TmdbClient's private section so fill_list_row (below) can use it — it had
// no callers outside this translation unit.
static int extract_year(const std::string& date) {
    if (date.size() < 4) return 0;
    try { return std::stoi(date.substr(0, 4)); }
    catch (...) { return 0; }
}

// One row of any TMDB "results[]" payload. Movie and TV rows are the same
// shape except for three key names, so the parsers differ only in what they
// pass here. Returns false when the row must be dropped (family-safe gate):
// `adult` is read as optional-default-false because /tv/popular and
// /tv/top_rated omit the field entirely, and include_adult does not exist on
// those endpoints — the parser is the only gate there.
static bool fill_list_row(const Json::Value& r, TmdbSearchHit& h,
                          const char* title_key, const char* original_key,
                          const char* date_key, MediaKind kind) {
    if (!r.isObject()) return false;  // .get() on a non-object throws
    if (r.get("adult", false).asBool()) return false;
    h.tmdb_id        = r.get("id", 0).asInt();
    h.title          = r.get(title_key, "").asString();
    h.original_title = r.get(original_key, "").asString();
    h.overview       = r.get("overview", "").asString();
    h.poster_path    = resolve_poster_url(r.get("poster_path", "").asString());
    h.year           = extract_year(r.get(date_key, "").asString());
    h.rating         = r.get("vote_average", 0.0).asDouble();
    h.kind           = kind;
    return true;
}
// The calling thread's cancel flag (see TmdbClient::ScopedCancel).
thread_local const std::atomic<bool>* t_cancel_flag = nullptr;

bool cancel_requested() {
    return t_cancel_flag && t_cancel_flag->load(std::memory_order_relaxed);
}

}  // namespace

TmdbClient::ScopedCancel::ScopedCancel(const std::atomic<bool>* flag)
    : prev_(t_cancel_flag) {
    t_cancel_flag = flag;
}

TmdbClient::ScopedCancel::~ScopedCancel() {
    t_cancel_flag = prev_;
}

TmdbClient::TmdbClient(std::string api_key)
    : api_key_(std::move(api_key)) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

TmdbClient::~TmdbClient() {
    curl_global_cleanup();
}

std::string TmdbClient::http_get(const std::string& url) {
    // Up to 3 attempts with backoff. Observed in production:
    //   1. TMDB calls through ProtonVPN's NL exit occasionally fail TLS
    //      handshake with CURLE_SSL_CONNECT_ERROR (35) — typically a
    //      transient VPN-egress issue or Cloudflare rate-limit on the
    //      exit IP.
    //   2. Under concurrent artwork-cache pressure (a Browse page can
    //      enqueue 18+ poster downloads while DetailScreen also fires a
    //      JSON fetch), the JSON call can stall behind in-flight image
    //      transfers and exceed the prior 10s timeout — which surfaced
    //      as "couldn't fetch movie info" toasts after exiting playback.
    // A 250ms first retry handles the SSL flake; a 1s second retry
    // gives the connection time to drain after artwork bursts.
    constexpr int kMaxAttempts = 3;
    std::string body;
    long http_code = 0;
    CURLcode rc = CURLE_OK;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (cancel_requested()) {
            set_error("cancelled");
            return {};
        }
        // Privacy gap (accepted): this HTTPS call exits via the host
        // network, NOT via Gluetun, because the kiosk binary runs outside
        // Docker. ISPs see the SNI cleartext (api.themoviedb.org) on every
        // call. Metadata only — never reveals torrent activity. Documented
        // in magic_dingus_box_cpp/docs/MEDIA_BROWSER_VPN_SETUP.md "Privacy
        // notes". Future work: route through Radarr's metadata proxy.
        http::Request req;
        req.url = url;
        req.user_agent = "MagicDingusBox/1.0";
        req.follow_redirects = true;
        // Force HTTP/1.1 — we observed TMDB's CDN occasionally negotiating
        // HTTP/2 and then failing the stream over the VPN tunnel (SSL
        // connect errors mid-handshake). HTTP/1.1 is rock-solid through
        // Gluetun's WireGuard interface and the keepalive savings of
        // HTTP/2 are irrelevant here (one HTTP request per movie open).
        req.force_http_1_1 = true;
        // NOSIGNAL (always set by the transport) is required when called
        // from non-main threads (libcurl uses SIGALRM in its DNS resolver
        // otherwise — a SIGSEGV in the signal handler).
        //
        // Separate connect-timeout from total-timeout so a slow first
        // packet (TLS handshake) is bounded independently of the
        // overall budget. 8s connect handles a slow VPN-tunnel TLS
        // handshake; 25s total gives the request room to complete even
        // when concurrent artwork transfers are saturating the link
        // (the prior 10s budget was tripping under that load).
        req.connect_timeout_secs = 8;
        req.timeout_secs = 25;
        req.tcp_keepalive = true;
        // The calling thread's cancel flag, if any (ScopedCancel): aborts
        // the transfer with CURLE_ABORTED_BY_CALLBACK.
        req.abort_flag = t_cancel_flag;

        auto resp = http::request(req);
        if (resp.curl_code == CURLE_FAILED_INIT) {
            set_error(resp.error);
            return {};
        }
        rc = resp.curl_code;
        http_code = resp.status;
        body = std::move(resp.body);

        if (rc == CURLE_OK && http_code < 500) break;  // success or 4xx (don't retry)
        if (rc == CURLE_ABORTED_BY_CALLBACK || cancel_requested()) {
            set_error("cancelled");
            return {};
        }

        if (attempt + 1 < kMaxAttempts) {
            spdlog::warn("[media_browser] TMDB HTTP attempt {} failed ({}), retrying",
                         attempt + 1,
                         rc != CURLE_OK ? curl_easy_strerror(rc)
                                        : ("HTTP " + std::to_string(http_code)).c_str());
            // Backoff: 250ms after first failure (handles SSL/TLS flake);
            // 1000ms after second failure (lets the link drain if it was
            // congested by concurrent transfers).
            const int backoff_ms = (attempt == 0) ? 250 : 1000;
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        }
    }

    if (rc != CURLE_OK) {
        const std::string err = curl_easy_strerror(rc);
        set_error(err);
        spdlog::error("[media_browser] TMDB HTTP failed after retries: {}", err);
        return {};
    }
    if (http_code >= 400) {
        std::ostringstream os;
        os << "TMDB HTTP " << http_code;
        set_error(os.str());
        spdlog::error("[media_browser] {} body={}", os.str(), body);
        return {};
    }
    return body;
}

std::vector<TmdbSearchHit> TmdbClient::search_movie(const std::string& query) {
    std::ostringstream url;
    // include_adult=false: belt for the kiosk's family-safe stance. TMDB's
    // 'adult' field is conservative (porn only, not edgy R-rated content),
    // and parse_search_response strips any item with adult==true as a
    // suspenders — so even if a future endpoint forgets the param, the
    // parser drops anything that slips through.
    url << kApiBase << "/search/movie?api_key=" << api_key_
        << "&include_adult=false"
        << "&query=" << url_encode(query);
    auto body = http_get(url.str());
    if (body.empty()) return {};
    return parse_search_response(body);
}

std::string TmdbClient::build_movie_detail_url(const std::string& api_key,
                                               int tmdb_id) {
    // append_to_response gets cast + crew (actors and directors on Detail)
    // and the per-country release dates (whether the film is out at home) in
    // the same HTTP round-trip.
    // /movie/{id} doesn't accept include_adult; instead parse_movie_detail
    // returns nullopt when the movie's adult flag is true (defense in depth
    // — a user shouldn't be able to land on Detail for an XXX entry by
    // typing a TMDB id directly into anything we add later).
    std::ostringstream url;
    url << kApiBase << "/movie/" << tmdb_id << "?api_key=" << api_key
        << "&append_to_response=credits,release_dates";
    return url.str();
}

std::optional<TmdbMovieDetail> TmdbClient::get_movie(int tmdb_id) {
    auto body = http_get(build_movie_detail_url(api_key_, tmdb_id));
    if (body.empty()) return std::nullopt;
    return parse_movie_detail(body);
}

namespace {
const char* saved_chart_key(MediaKind kind, TmdbChart chart) {
    const bool popular = chart == TmdbChart::Popular;
    if (kind == MediaKind::Tv) {
        return popular ? SavedLists::kPopularShows : SavedLists::kTopRatedShows;
    }
    return popular ? SavedLists::kPopularMovies : SavedLists::kTopRatedMovies;
}
}  // namespace

TmdbList TmdbClient::fetch_chart(const std::string& url, int page,
                                 MediaKind kind, TmdbChart chart) {
    auto body = http_get(url);
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    TmdbList list = kind == MediaKind::Tv ? parse_tv_list(body) : parse_list(body);
    if (saved_lists_ != nullptr && page == 1 && list.ok && !list.hits.empty()) {
        saved_lists_->save(saved_chart_key(kind, chart), std::move(body));
    }
    return list;
}

TmdbList TmdbClient::saved_chart(MediaKind kind, TmdbChart chart) const {
    if (saved_lists_ == nullptr) return {};
    const std::string body = saved_lists_->get(saved_chart_key(kind, chart));
    if (body.empty()) return {};
    return kind == MediaKind::Tv ? parse_tv_list(body) : parse_list(body);
}

TmdbList TmdbClient::get_popular(int page) {
    std::ostringstream url;
    url << kApiBase << "/movie/popular?api_key=" << api_key_
        << "&include_adult=false"
        << "&page=" << page;
    return fetch_chart(url.str(), page, MediaKind::Movie, TmdbChart::Popular);
}

TmdbList TmdbClient::get_now_playing(int page) {
    std::ostringstream url;
    url << kApiBase << "/movie/now_playing?api_key=" << api_key_
        << "&include_adult=false"
        << "&page=" << page;
    auto body = http_get(url.str());
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_list(body);
}

TmdbList TmdbClient::get_top_rated(int page) {
    std::ostringstream url;
    url << kApiBase << "/movie/top_rated?api_key=" << api_key_
        << "&include_adult=false"
        << "&page=" << page;
    return fetch_chart(url.str(), page, MediaKind::Movie, TmdbChart::TopRated);
}

TmdbList TmdbClient::get_upcoming(int page) {
    std::ostringstream url;
    url << kApiBase << "/movie/upcoming?api_key=" << api_key_
        << "&include_adult=false"
        << "&page=" << page;
    auto body = http_get(url.str());
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_list(body);
}

TmdbList TmdbClient::get_similar(int tmdb_id, int page) {
    std::ostringstream url;
    url << kApiBase << "/movie/" << tmdb_id << "/similar"
        << "?api_key=" << url_encode(api_key_)
        << "&language=en-US"
        << "&include_adult=false"
        << "&page=" << page;
    auto body = http_get(url.str());
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_list(body);
}

TmdbList TmdbClient::get_recommendations(int tmdb_id, int page) {
    // /movie/{id}/recommendations returns an algorithmic mix of similar films
    // and trending content — generally more useful than /similar, which is
    // a pure genre-mechanical match. Falls back to get_similar at the call
    // site when this returns empty hits (some films have no recommendations data).
    std::ostringstream url;
    url << kApiBase << "/movie/" << tmdb_id << "/recommendations"
        << "?api_key=" << url_encode(api_key_)
        << "&language=en-US"
        << "&include_adult=false"
        << "&page=" << page;
    auto body = http_get(url.str());
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_list(body);
}

std::string TmdbClient::build_tv_list_url(const std::string& api_key,
                                          const std::string& endpoint_path,
                                          int page) {
    std::ostringstream url;
    url << kApiBase << endpoint_path
        << "?api_key=" << url_encode(api_key)
        << "&language=en-US"
        << "&page=" << page;
    // No include_adult: /tv/popular, /tv/top_rated, /tv/{id}/similar and
    // /tv/{id}/recommendations do not accept it. parse_tv_list drops
    // adult==true rows client-side instead.
    return url.str();
}

TmdbList TmdbClient::get_tv_popular(int page) {
    return fetch_chart(build_tv_list_url(api_key_, "/tv/popular", page), page,
                       MediaKind::Tv, TmdbChart::Popular);
}

TmdbList TmdbClient::get_tv_top_rated(int page) {
    return fetch_chart(build_tv_list_url(api_key_, "/tv/top_rated", page), page,
                       MediaKind::Tv, TmdbChart::TopRated);
}

TmdbList TmdbClient::get_tv_recommendations(int tmdb_id, int page) {
    // Algorithmic mix; callers fall back to get_tv_similar when hits is empty
    // — the same documented contract the movie For You path already uses.
    const std::string path =
        "/tv/" + std::to_string(tmdb_id) + "/recommendations";
    auto body = http_get(build_tv_list_url(api_key_, path, page));
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_tv_list(body);
}

TmdbList TmdbClient::get_tv_similar(int tmdb_id, int page) {
    const std::string path = "/tv/" + std::to_string(tmdb_id) + "/similar";
    auto body = http_get(build_tv_list_url(api_key_, path, page));
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_tv_list(body);
}

std::string TmdbClient::build_tv_discover_url(const std::string& api_key,
                                              const TvDiscoverFilter& filter,
                                              int page) {
    std::ostringstream url;
    url << kApiBase << "/discover/tv"
        << "?api_key=" << url_encode(api_key)
        << "&include_adult=false"   // exists on /discover/tv (unlike the list endpoints)
        << "&language=en-US"
        << "&page=" << page;
    if (!filter.sort_by.empty()) {
        url << "&sort_by=" << url_encode(filter.sort_by);
    }
    if (!filter.genre_ids.empty()) {
        url << "&with_genres=";
        for (size_t i = 0; i < filter.genre_ids.size(); ++i) {
            if (i > 0) url << "%7C";  // URL-encoded pipe → OR (comma would mean AND)
            url << filter.genre_ids[i];
        }
    }
    // first_air_date.* = the SERIES premiere. air_date.* (which also exists)
    // matches any episode's air date and would let a 1960s show through a
    // "2020s" filter — never use it here.
    if (filter.first_air_date_year_gte) {
        url << "&first_air_date.gte=" << *filter.first_air_date_year_gte << "-01-01";
    }
    if (filter.first_air_date_year_lte) {
        url << "&first_air_date.lte=" << *filter.first_air_date_year_lte << "-12-31";
    }
    if (filter.vote_average_gte) {
        url << "&vote_average.gte=" << *filter.vote_average_gte;
    }
    if (filter.vote_count_gte) {
        url << "&vote_count.gte=" << *filter.vote_count_gte;
    }
    if (filter.with_runtime_gte) {
        url << "&with_runtime.gte=" << *filter.with_runtime_gte;
    }
    if (filter.with_runtime_lte) {
        url << "&with_runtime.lte=" << *filter.with_runtime_lte;
    }
    if (filter.with_original_language) {
        url << "&with_original_language=" << url_encode(*filter.with_original_language);
    }
    return url.str();
}

TmdbList TmdbClient::discover_tv(const TvDiscoverFilter& filter, int page) {
    auto body = http_get(build_tv_discover_url(api_key_, filter, page));
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_tv_list(body);
}

std::string TmdbClient::build_tv_detail_url(const std::string& api_key,
                                            int tmdb_id) {
    // append_to_response=credits gets cast in the same HTTP round-trip, the
    // same way get_movie does.
    //
    // Deliberately NOT appending content_ratings. The kiosk applies no TV
    // certification gate at all (spec decision), so the US rating would be
    // fetched and discarded. Be clear about what that means: parse_tv_detail's
    // `adult` check is a PORNOGRAPHY-only filter — TMDB staff are explicit
    // that the flag does not mean "mature" or "suggestive" — and /discover/tv
    // has no certification.* params, so there is no server-side rating filter
    // for TV either. TV-MA series will appear in the grids. This is a weaker
    // posture than the movie path, accepted knowingly; it is not parity.
    std::ostringstream url;
    url << kApiBase << "/tv/" << tmdb_id
        << "?api_key=" << url_encode(api_key)
        << "&language=en-US"
        << "&append_to_response=credits";
    return url.str();
}

std::string TmdbClient::build_tv_genres_url(const std::string& api_key) {
    return std::string(kApiBase) + "/genre/tv/list?api_key=" + url_encode(api_key);
}

std::optional<TmdbTvDetail> TmdbClient::get_tv_detail(int tmdb_id) {
    auto body = http_get(build_tv_detail_url(api_key_, tmdb_id));
    if (body.empty()) return std::nullopt;
    return parse_tv_detail(body);
}

std::vector<Genre> TmdbClient::get_tv_genres() {
    auto body = http_get(build_tv_genres_url(api_key_));
    if (body.empty()) return {};
    // Response shape is {genres:[{id,name}]} — identical to /genre/movie/list,
    // so the parser is shared. The RESULT must not be: TV and movie genre ids
    // are different spaces (see TvDiscoverFilter).
    return parse_genres_response(body);
}

std::string TmdbClient::build_discover_url(const std::string& api_key,
                                           const DiscoverFilter& filter,
                                           int page) {
    std::ostringstream url;
    url << "https://api.themoviedb.org/3/discover/movie"
        << "?api_key=" << url_encode(api_key)
        << "&include_adult=false"
        << "&language=en-US"
        << "&page=" << page;
    if (!filter.sort_by.empty()) {
        url << "&sort_by=" << url_encode(filter.sort_by);
    }

    if (!filter.genre_ids.empty()) {
        url << "&with_genres=";
        for (size_t i = 0; i < filter.genre_ids.size(); ++i) {
            if (i > 0) url << "%7C";  // URL-encoded pipe → OR semantics (TMDB comma = AND)
            url << filter.genre_ids[i];
        }
    }
    if (filter.primary_release_year_gte) {
        url << "&primary_release_date.gte=" << *filter.primary_release_year_gte << "-01-01";
    }
    if (filter.primary_release_year_lte) {
        url << "&primary_release_date.lte=" << *filter.primary_release_year_lte << "-12-31";
    }
    if (filter.vote_average_gte) {
        url << "&vote_average.gte=" << *filter.vote_average_gte;
    }
    if (filter.vote_count_gte) {
        url << "&vote_count.gte=" << *filter.vote_count_gte;
    }
    if (filter.with_runtime_gte) {
        url << "&with_runtime.gte=" << *filter.with_runtime_gte;
    }
    if (filter.with_runtime_lte) {
        url << "&with_runtime.lte=" << *filter.with_runtime_lte;
    }
    if (filter.with_original_language) {
        url << "&with_original_language=" << url_encode(*filter.with_original_language);
    }
    return url.str();
}

TmdbList TmdbClient::discover(const DiscoverFilter& filter, int page) {
    auto body = http_get(build_discover_url(api_key_, filter, page));
    if (body.empty()) return {};  // ok=false — network/HTTP failure
    return parse_list(body);
}

std::vector<Genre> TmdbClient::get_genres() {
    std::ostringstream url;
    url << kApiBase << "/genre/movie/list?api_key=" << api_key_;
    auto body = http_get(url.str());
    if (body.empty()) return {};
    return parse_genres_response(body);
}

std::vector<TmdbSearchHit> TmdbClient::parse_search_response(const std::string& json) try {
    // Kept distinct from parse_list_response so search_movie() can preserve
    // the pre-Phase-2 behaviour (raw relative poster_path — unused callers
    // read the bare path). Tests still exercise both code paths.
    std::vector<TmdbSearchHit> hits;
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB parse error: {}", err);
        return hits;
    }
    if (!root.isObject()) return {};  // root["results"] would throw
    const auto& results = root["results"];
    if (!results.isArray()) return hits;
    for (const auto& r : results) {
        // Defense-in-depth: drop any item TMDB flags as adult, regardless
        // of the URL-side include_adult filter. Two reasons: (1) keeps the
        // parser usable on cached/saved responses where the request param
        // can't be re-asserted, (2) covers the rare case where TMDB
        // mis-tags an item that we'd want to drop anyway.
        if (!r.isObject()) continue;
        if (r.get("adult", false).asBool()) continue;
        TmdbSearchHit h;
        h.tmdb_id = r.get("id", 0).asInt();
        h.title = r.get("title", "").asString();
        h.original_title = r.get("original_title", "").asString();
        h.overview = r.get("overview", "").asString();
        h.poster_path = r.get("poster_path", "").asString();
        h.year = extract_year(r.get("release_date", "").asString());
        h.rating = r.get("vote_average", 0.0).asDouble();
        hits.push_back(std::move(h));
    }
    return hits;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_search_response: unexpected JSON shape: {}", e.what());
    return {};
}

std::vector<TmdbSearchHit> TmdbClient::parse_list_response(const std::string& json) try {
    std::vector<TmdbSearchHit> hits;
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB list parse error: {}", err);
        return hits;
    }
    if (!root.isObject()) return {};  // root["results"] would throw
    const auto& results = root["results"];
    if (!results.isArray()) return hits;
    for (const auto& r : results) {
        // Same family-safe drop as parse_search_response — see comment there.
        if (!r.isObject()) continue;
        if (r.get("adult", false).asBool()) continue;
        TmdbSearchHit h;
        h.tmdb_id = r.get("id", 0).asInt();
        h.title = r.get("title", "").asString();
        h.original_title = r.get("original_title", "").asString();
        h.overview = r.get("overview", "").asString();
        // Full URL, prefixed with the TMDB image base — this is the
        // key difference from parse_search_response: callers can hand
        // this straight to the artwork cache.
        h.poster_path = resolve_poster_url(r.get("poster_path", "").asString());
        h.year = extract_year(r.get("release_date", "").asString());
        h.rating = r.get("vote_average", 0.0).asDouble();
        hits.push_back(std::move(h));
    }
    return hits;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_list_response: unexpected JSON shape: {}", e.what());
    return {};
}

TmdbList TmdbClient::parse_list(const std::string& json) try {
    TmdbList list;
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB list parse error: {}", err);
        return list;  // ok=false
    }
    if (!root.isObject()) return {};  // root["results"] would throw
    const auto& results = root["results"];
    if (!results.isArray()) return list;  // TMDB error payload — ok=false
    list.ok = true;
    list.total_pages = root.get("total_pages", 0).asInt();
    for (const auto& r : results) {
        TmdbSearchHit h;
        if (!fill_list_row(r, h, "title", "original_title", "release_date",
                           MediaKind::Movie)) {
            continue;  // family-safe drop
        }
        list.hits.push_back(std::move(h));
    }
    return list;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_list: unexpected JSON shape: {}", e.what());
    return {};
}

TmdbList TmdbClient::parse_tv_list(const std::string& json) try {
    TmdbList list;
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB TV list parse error: {}", err);
        return list;  // ok=false
    }
    if (!root.isObject()) return {};  // root["results"] would throw
    const auto& results = root["results"];
    if (!results.isArray()) return list;  // TMDB error payload — ok=false
    list.ok = true;
    list.total_pages = root.get("total_pages", 0).asInt();
    for (const auto& r : results) {
        TmdbSearchHit h;
        if (!fill_list_row(r, h, "name", "original_name", "first_air_date",
                           MediaKind::Tv)) {
            continue;  // family-safe drop
        }
        list.hits.push_back(std::move(h));
    }
    return list;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_tv_list: unexpected JSON shape: {}", e.what());
    return {};
}

std::vector<Genre> TmdbClient::parse_genres_response(const std::string& json) try {
    std::vector<Genre> genres;
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB genres parse error: {}", err);
        return genres;
    }
    if (!root.isObject()) return genres;
    const auto& arr = root["genres"];
    if (!arr.isArray()) return genres;
    for (const auto& g : arr) {
        if (!g.isObject()) continue;
        Genre gg;
        gg.id = g.get("id", 0).asInt();
        gg.name = g.get("name", "").asString();
        if (gg.id != 0) genres.push_back(std::move(gg));
    }
    return genres;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_genres_response: unexpected JSON shape: {}", e.what());
    return {};
}

std::optional<TmdbMovieDetail> TmdbClient::parse_movie_detail(const std::string& json) try {
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB detail parse error: {}", err);
        return std::nullopt;
    }
    if (!root.isObject() || !root.isMember("id")) return std::nullopt;

    // Family-safe gate: drop XXX entries even when the caller hits
    // /movie/{id} directly with a known TMDB id. The Detail screen treats
    // this as a "couldn't fetch movie" condition and shows the error
    // state, which is the right UX (the alternative — silently rendering
    // a blank Detail — would be confusing). Tied to the same `adult`
    // flag the search/list parsers check for consistency.
    if (root.get("adult", false).asBool()) {
        spdlog::warn("[media_browser] TMDB detail: dropping adult entry id={}",
                     root.get("id", 0).asInt());
        return std::nullopt;
    }

    TmdbMovieDetail d;
    d.tmdb_id = root.get("id", 0).asInt();
    d.title = root.get("title", "").asString();
    d.original_title = root.get("original_title", "").asString();
    d.overview = root.get("overview", "").asString();
    d.tagline = root.get("tagline", "").asString();
    // Prefix poster/backdrop with the image base URL so DetailScreen and the
    // artwork cache can consume them directly — same convention as
    // parse_list_response. Empty strings stay empty (artwork cache treats
    // those as "no art" and falls back to the tint placeholder).
    d.poster_path = resolve_poster_url(root.get("poster_path", "").asString());
    d.backdrop_path = resolve_poster_url(root.get("backdrop_path", "").asString());
    d.runtime_minutes = root.get("runtime", 0).asInt();
    d.rating = root.get("vote_average", 0.0).asDouble();
    d.vote_count = root.get("vote_count", 0).asInt();
    d.release_date = root.get("release_date", "").asString();
    d.year = extract_year(d.release_date);
    d.original_language = root.get("original_language", "").asString();

    // release_dates.results[].release_dates[]: one list per country. Type 4 is
    // digital, 5 disc, 6 TV; 1-3 are the premiere and cinemas.
    const auto& by_country = root["release_dates"];
    if (by_country.isObject() && by_country["results"].isArray()) {
        for (const auto& country : by_country["results"]) {
            if (!country.isObject() || !country["release_dates"].isArray()) continue;
            for (const auto& release : country["release_dates"]) {
                if (!release.isObject()) continue;
                const int type = release.get("type", 0).asInt();
                if (type < 4 || type > 6) continue;
                const std::string day =
                    release.get("release_date", "").asString().substr(0, 10);
                if (day.empty()) continue;
                if (d.home_release_date.empty() || day < d.home_release_date) {
                    d.home_release_date = day;
                }
            }
        }
    }

    // Genres: array of {id, name}. We only need names for display.
    const auto& genres = root["genres"];
    if (genres.isArray()) {
        for (const auto& g : genres) {
            if (!g.isObject()) continue;
            std::string name = g.get("name", "").asString();
            if (!name.empty()) d.genres.push_back(std::move(name));
        }
    }

    // credits.cast: pre-sorted by "order" (lowest first = top-billed).
    // Take up to 6 names. Each entry has both `name` (real name) and
    // `character` (role); the spec asks for `name`.
    const auto& credits = root["credits"];
    if (credits.isObject()) {
        const auto& cast = credits["cast"];
        if (cast.isArray()) {
            constexpr int kMaxCast = 6;
            int taken = 0;
            for (const auto& c : cast) {
                if (taken >= kMaxCast) break;
                if (!c.isObject()) continue;
                std::string name = c.get("name", "").asString();
                if (!name.empty()) {
                    d.cast_top.push_back(std::move(name));
                    ++taken;
                }
            }
        }
        // credits.crew: filter to job=="Director". Most films have one,
        // but some (e.g. Wachowskis) have multiple — preserve them all.
        const auto& crew = credits["crew"];
        if (crew.isArray()) {
            for (const auto& c : crew) {
                if (!c.isObject()) continue;
                std::string job = c.get("job", "").asString();
                if (job == "Director") {
                    std::string name = c.get("name", "").asString();
                    if (!name.empty()) d.directors.push_back(std::move(name));
                }
            }
        }
    }

    return d;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_movie_detail: unexpected JSON shape: {}", e.what());
    return {};
}

std::optional<TmdbTvDetail> TmdbClient::parse_tv_detail(const std::string& json) try {
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string err;
    std::istringstream is(json);
    if (!Json::parseFromStream(rb, is, &root, &err)) {
        spdlog::error("[media_browser] TMDB TV detail parse error: {}", err);
        return std::nullopt;
    }
    if (!root.isObject() || !root.isMember("id")) return std::nullopt;

    // Family-safe gate, mirroring parse_movie_detail: /tv/{id} does document
    // `adult`, so a caller reaching Detail with a raw id can't land on porn.
    if (root.get("adult", false).asBool()) {
        spdlog::warn("[media_browser] TMDB TV detail: dropping adult entry id={}",
                     root.get("id", 0).asInt());
        return std::nullopt;
    }

    TmdbTvDetail d;
    d.tmdb_id            = root.get("id", 0).asInt();
    d.title              = root.get("name", "").asString();
    d.original_title     = root.get("original_name", "").asString();
    d.overview           = root.get("overview", "").asString();
    d.tagline            = root.get("tagline", "").asString();
    d.poster_path        = resolve_poster_url(root.get("poster_path", "").asString());
    d.backdrop_path      = resolve_poster_url(root.get("backdrop_path", "").asString());
    d.rating             = root.get("vote_average", 0.0).asDouble();
    d.vote_count         = root.get("vote_count", 0).asInt();
    d.first_air_date     = root.get("first_air_date", "").asString();
    d.last_air_date      = root.get("last_air_date", "").asString();
    d.year               = extract_year(d.first_air_date);
    d.original_language  = root.get("original_language", "").asString();
    d.status             = root.get("status", "").asString();
    d.in_production      = root.get("in_production", false).asBool();
    d.number_of_seasons  = root.get("number_of_seasons", 0).asInt();
    d.number_of_episodes = root.get("number_of_episodes", 0).asInt();

    const auto& genres = root["genres"];
    if (genres.isArray()) {
        for (const auto& g : genres) {
            if (!g.isObject()) continue;
            std::string name = g.get("name", "").asString();
            if (!name.empty()) d.genres.push_back(std::move(name));
        }
    }

    const auto& created_by = root["created_by"];
    if (created_by.isArray()) {
        for (const auto& c : created_by) {
            if (!c.isObject()) continue;
            std::string name = c.get("name", "").asString();
            if (!name.empty()) d.creators.push_back(std::move(name));
        }
    }

    const auto& seasons = root["seasons"];
    if (seasons.isArray()) {
        for (const auto& s : seasons) {
            if (!s.isObject()) continue;
            TmdbTvSeason ts;
            ts.season_number = s.get("season_number", 0).asInt();
            ts.name          = s.get("name", "").asString();
            ts.overview      = s.get("overview", "").asString();
            ts.air_date      = s.get("air_date", "").asString();
            ts.episode_count = s.get("episode_count", 0).asInt();
            ts.poster_path   = resolve_poster_url(s.get("poster_path", "").asString());
            d.seasons.push_back(std::move(ts));
        }
    }

    // credits.cast is pre-sorted by "order" (lowest = top-billed). Cap at 6,
    // matching parse_movie_detail so the two detail layouts stay identical.
    //
    // NOTE: /tv/{id}/credits (and this appended form) is LATEST-SEASON cast.
    // /tv/{id}/aggregate_credits is series-wide but has a different row shape
    // (roles[] instead of character) — out of scope for Phase 2b.
    const auto& credits = root["credits"];
    if (credits.isObject()) {
        const auto& cast = credits["cast"];
        if (cast.isArray()) {
            constexpr int kMaxCast = 6;
            int taken = 0;
            for (const auto& c : cast) {
                if (taken >= kMaxCast) break;
                if (!c.isObject()) continue;
                std::string name = c.get("name", "").asString();
                if (!name.empty()) {
                    d.cast_top.push_back(std::move(name));
                    ++taken;
                }
            }
        }
    }

    return d;
} catch (const std::exception& e) {
    // Wrong-typed field (e.g. asInt() on a string): Json::LogicError. A
    // parser must degrade to "no data", never take a worker (and with it
    // the process) down.
    spdlog::error("[media_browser] TMDB parse_tv_detail: unexpected JSON shape: {}", e.what());
    return {};
}

}  // namespace media_browser
