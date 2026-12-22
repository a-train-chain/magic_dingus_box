#pragma once

// The movie Detail screen's decisions, Renderer-free and I/O-free so
// test_media_browser_unit can assert on them
// (tests/media_browser/test_detail_logic.cpp): the page modes and their
// button rows, the quality-profile pick, the fetch / library-poll / worker
// drain verdicts, and every piece of text the page composes (meta line,
// availability readout, the in-library banners, header sub-info, footer).
// DetailScreen keeps the thread plumbing, the I/O (filesystem probes, the
// clients) and the drawing calls — the same split as
// series_detail_logic.h / series_detail_view.h for the TV page.
//
// Everything here was moved out of detail_screen.cpp verbatim in behaviour:
// same strings, same precedence, same float arithmetic order.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "media_browser/prowlarr/prowlarr_client.h"
#include "media_browser/radarr/radarr_types.h"
#include "media_browser/tmdb_client.h"
#include "media_browser/ui/known_movie.h"
#include "media_browser/ui/mb_chrome.h"
#include "media_browser/ui/mb_tone.h"
#include "media_browser/ui/mb_ui_utils.h"

namespace media_browser::ui {

// ---------- Modes and the action row ----------

// What the Detail screen is currently showing. Drives which action buttons
// are rendered and how SELECT resolves. (DetailScreen::Mode aliases this.)
enum class DetailMode {
    Loading,                // Fetching movie + profiles.
    Error,                  // Lookup failed — show Retry.
    NoTmdb,                 // tmdb_id == 0; no movie selected.
    LibraryUnknown,         // Radarr hasn't answered; owned or not is unknown.
    NotInLibrary,           // [Add to Library]
    InLibraryNoFile,        // [Search Again] [Remove]
    InLibraryWithFile,      // [Play] [Remove]
};

// Abstract button id — one enum covers all modes. Only a subset is present
// in the button row at a time, determined by the current mode.
// (DetailScreen::Action aliases this.)
enum class DetailAction {
    AddToLibrary,
    SearchAgain,
    Remove,
    ConfirmRemove,   // Transient — Remove's second stage.
    Play,
    Retry,
    MoreInfo,        // Placeholder — future sub-screen with full trivia.
    PickSource,      // Manual release-picker (only when in library).
};

struct DetailButton {
    DetailAction action;
    std::string label;
};

// enter()'s cache test: a page that got past Loading/Error/NoTmdb holds
// real data, so re-entering the same movie reuses it instead of refetching.
inline bool detail_has_loaded_data(DetailMode mode) {
    return mode != DetailMode::Loading && mode != DetailMode::Error &&
           mode != DetailMode::NoTmdb;
}

// The button row for a mode. play_ready is the TRUE readiness predicate
// (file resolvable AND present on the host) — the screen evaluates it only
// for InLibraryWithFile, since it stats the disk. "Pick a source" is gated
// on the movie being in the library because Radarr's POST /api/v3/release
// needs an indexerId that only get_releases_for_movie(radarr_id) yields.
inline std::vector<DetailButton> decide_detail_buttons(DetailMode mode,
                                                       bool remove_pending,
                                                       bool play_ready) {
    std::vector<DetailButton> b;
    const DetailButton remove =
        remove_pending ? DetailButton{DetailAction::ConfirmRemove, "Confirm Remove"}
                       : DetailButton{DetailAction::Remove, "Remove"};
    switch (mode) {
        case DetailMode::Loading:
        case DetailMode::NoTmdb:
        case DetailMode::LibraryUnknown:  // Add would be a guess; see below.
            break;  // No actions available.
        case DetailMode::Error:
            b.push_back({DetailAction::Retry, "Retry"});
            break;
        case DetailMode::NotInLibrary:
            b.push_back({DetailAction::AddToLibrary, "Add to Library"});
            b.push_back({DetailAction::MoreInfo, "More Info"});
            break;
        case DetailMode::InLibraryNoFile:
            b.push_back({DetailAction::SearchAgain, "Search Again"});
            b.push_back({DetailAction::PickSource, "Pick a source"});
            b.push_back(remove);
            break;
        case DetailMode::InLibraryWithFile:
            // Only offer Play when the file is TRULY ready — during the
            // brief import-copy window (or a mount hiccup) hasFile can be
            // true before the file is actually playable.
            if (play_ready) b.push_back({DetailAction::Play, "Play"});
            b.push_back({DetailAction::PickSource, "Pick a source"});
            b.push_back(remove);
            break;
    }
    return b;
}

// rebuild_buttons' focus clamp: never negative, never past the last button
// (an empty row leaves a non-negative focus alone).
inline int clamp_detail_focus(int focus, int button_count) {
    if (focus < 0) focus = 0;
    if (button_count > 0 && focus >= button_count) focus = button_count - 1;
    return focus;
}

// Color-coded bordered buttons: Play / Add → Ok (green); Search Again /
// Retry / Pick a source → Action (steel blue); Remove / Confirm → Warn
// (red); More Info → Neutral (dim).
inline chrome::ButtonKind detail_button_kind(DetailAction a) {
    switch (a) {
        case DetailAction::Play:
        case DetailAction::AddToLibrary:
            return chrome::ButtonKind::Ok;
        case DetailAction::SearchAgain:
        case DetailAction::Retry:
        case DetailAction::PickSource:
            return chrome::ButtonKind::Action;
        case DetailAction::Remove:
        case DetailAction::ConfirmRemove:
            return chrome::ButtonKind::Warn;
        case DetailAction::MoreInfo:
            break;
    }
    return chrome::ButtonKind::Neutral;
}

// SELECT's gate, ahead of the per-action dispatch. While a remove runs every
// action is a no-op (acting on a movie mid-deletion can only produce
// inconsistent state); likewise while an add runs.
enum class DetailActivateGate { Removing, Adding, Nothing, Dispatch };

inline DetailActivateGate decide_detail_activate(bool remove_in_flight,
                                                 bool add_in_flight,
                                                 int button_count, int focus) {
    if (remove_in_flight) return DetailActivateGate::Removing;
    if (add_in_flight) return DetailActivateGate::Adding;
    if (button_count == 0) return DetailActivateGate::Nothing;
    if (focus < 0 || focus >= button_count) return DetailActivateGate::Nothing;
    return DetailActivateGate::Dispatch;
}

// ---------- Profiles / preflight ----------

// Default to "Any" — most permissive profile, accepts whatever the indexer
// ships (popular older / public-domain titles only available as
// Bluray-720p on YTS otherwise silently fail to grab). Fallback order:
// "HD - 720p/1080p", "HD-1080p", any name containing "1080p", the first
// profile, else 0 (none available).
inline int pick_movie_quality_profile_id(const std::vector<QualityProfile>& profiles) {
    for (const auto& p : profiles) {
        if (p.name == "Any") return p.id;
    }
    for (const auto& p : profiles) {
        if (p.name == "HD - 720p/1080p") return p.id;
    }
    for (const auto& p : profiles) {
        if (p.name == "HD-1080p") return p.id;
    }
    for (const auto& p : profiles) {
        if (p.name.find("1080p") != std::string::npos) return p.id;
    }
    if (!profiles.empty()) return profiles.front().id;
    return 0;
}

// Add-to-Library disk preflight: WARN (never block) under 15 GB free on the
// library mount. available is nullopt when the stat failed (silently
// ignored — the kiosk doesn't own the mount lifecycle) and a 0 reading is
// ignored too, as before.
inline std::optional<std::string> low_space_warning(std::optional<std::uintmax_t> available) {
    constexpr int64_t kWarnFreeBytes = 15LL * 1024 * 1024 * 1024;  // 15 GB
    if (!available.has_value() || *available == 0) return std::nullopt;
    if (static_cast<int64_t>(*available) >= kWarnFreeBytes) return std::nullopt;
    const int gb_free = static_cast<int>(*available / (1024 * 1024 * 1024));
    return "Warning: only " + std::to_string(gb_free) +
           " GB free \xE2\x80\x94 large releases may fail to import";
}

// ---------- Fetch / poll / worker drains ----------

// The library record for this tmdb id, or nullptr.
inline const Movie* find_movie_by_tmdb(const std::vector<Movie>& library, int tmdb_id) {
    for (const auto& m : library) {
        if (m.tmdb_id == tmdb_id) return &m;
    }
    return nullptr;
}

// The page mode once TMDB answered: by the library match, if any.
inline DetailMode mode_for_library_match(const Movie* found) {
    if (found == nullptr) return DetailMode::NotInLibrary;
    return found->has_file ? DetailMode::InLibraryWithFile
                           : DetailMode::InLibraryNoFile;
}

// What the page may claim about ownership. An unanswered read is NOT "not in
// your library": Radarr is stopped for every FullPause movie and takes
// 20-40 s to come back, so a film opened right after one offered Add to
// Library even when owned, and Radarr refused the add (hardware, 2026-12-21).
// Unanswered: use the last list Radarr did give this page if it holds the
// film, else LibraryUnknown, which offers nothing and polls until answered.
// Absence from the OLD list proves nothing (it may have been added since).
// `movie` points into whichever list was used; nullptr = no record.
struct LibraryVerdict {
    DetailMode mode = DetailMode::LibraryUnknown;
    const Movie* movie = nullptr;
};

inline LibraryVerdict decide_library_verdict(bool library_ok,
                                             const std::vector<Movie>& library,
                                             const std::vector<Movie>& last_known,
                                             int tmdb_id) {
    const Movie* found =
        find_movie_by_tmdb(library_ok ? library : last_known, tmdb_id);
    if (!library_ok && found == nullptr) return {};
    return {mode_for_library_match(found), found};
}

// The page once both answers are in. TMDB only decorates it: a film we have a
// record of keeps its page (Play included) without the internet, drawn from
// that record. Without either there is nothing to show but Retry.
inline DetailMode detail_page_mode(bool tmdb_ok, const LibraryVerdict& v) {
    return tmdb_ok || v.movie != nullptr ? v.mode : DetailMode::Error;
}

// What the page quietly re-asks Radarr for. Library: the whole list, until it
// answers — nothing is confirmed yet, a page drawn from the last known list
// included. File: this movie's record, while a download is awaited.
// library_answered = the page's current state came from an answered read.
enum class DetailPoll { None, Library, File };

inline DetailPoll decide_detail_poll(DetailMode mode, bool library_answered) {
    switch (mode) {
        case DetailMode::LibraryUnknown:
            return DetailPoll::Library;
        case DetailMode::InLibraryNoFile:
            return library_answered ? DetailPoll::File : DetailPoll::Library;
        case DetailMode::InLibraryWithFile:
            return library_answered ? DetailPoll::None : DetailPoll::Library;
        case DetailMode::Loading:
        case DetailMode::Error:
        case DetailMode::NoTmdb:
        case DetailMode::NotInLibrary:
            break;
    }
    return DetailPoll::None;
}

inline int detail_poll_interval_ms(DetailPoll poll) {
    return poll == DetailPoll::Library ? 2000 : 9000;
}

// How far a film without a file has got, from Radarr's queue. Unknown = not
// read yet, or the read failed.
enum class QueueStage { Unknown, NotQueued, Found, Importing };

// The FIRST queue row for this movie decides — importing/importPending means
// the download finished and Radarr is copying it into the library.
inline QueueStage queue_stage(const std::vector<QueueItem>& queue, int radarr_id) {
    for (const auto& qi : queue) {
        if (qi.movie_id != radarr_id) continue;
        return qi.tracked_download_state == "importing" ||
                       qi.tracked_download_state == "importPending"
                   ? QueueStage::Importing
                   : QueueStage::Found;
    }
    return QueueStage::NotQueued;
}

// Draining a quiet library poll. Only ever acts while still awaiting a file
// (a poll that landed after Retry / a different movie must not clobber the
// new state), and only on an answered poll with a record.
enum class LibraryPollStep { Ignore, FileLanded, StillWaiting };

inline LibraryPollStep decide_library_poll(DetailMode mode, bool ok, bool has_movie,
                                           bool movie_has_file) {
    if (mode != DetailMode::InLibraryNoFile) return LibraryPollStep::Ignore;
    if (!ok || !has_movie) return LibraryPollStep::Ignore;
    return movie_has_file ? LibraryPollStep::FileLanded
                          : LibraryPollStep::StillWaiting;
}

// Radarr's refusal of an add because it already holds the film: HTTP 400 with
// a MovieExistsValidator error in the body. The page was out of date, nothing
// went wrong.
inline bool add_refused_as_owned(const std::string& error) {
    return error.find("MovieExistsValidator") != std::string::npos ||
           error.find("already been added") != std::string::npos;
}

// Add worker drained: refused because the film is already owned (re-read the
// library so the page shows it); failed; succeeded for a movie no longer on
// screen (toast only — never register a watch or navigate over the new
// record); or succeeded here (toast, watch, refetch, go to Queue).
enum class AddDrain { Failed, AlreadyOwned, OtherMovie, Success };

inline AddDrain decide_add_drain(bool ok, bool refused_as_owned,
                                 int current_tmdb_id, int add_tmdb_id) {
    if (!ok) return refused_as_owned ? AddDrain::AlreadyOwned : AddDrain::Failed;
    if (current_tmdb_id != add_tmdb_id) return AddDrain::OtherMovie;
    return AddDrain::Success;
}

// Remove worker drained: failed (banner the reason); succeeded for a movie
// no longer on screen (leave that page alone); or removed (invalidate and
// go to Library). By tmdb id: a page still loading, or waiting on Radarr,
// has no library record to compare.
enum class RemoveDrain { Failed, OtherMovie, Removed };

inline RemoveDrain decide_remove_drain(bool ok, int current_tmdb_id,
                                       int remove_tmdb_id) {
    if (!ok) return RemoveDrain::Failed;
    if (current_tmdb_id != remove_tmdb_id) return RemoveDrain::OtherMovie;
    return RemoveDrain::Removed;
}

// Search-again worker drained: the in-page banner (same movie only) and
// whether to toast — a failure is toasted even after the user moved on:
// they asked for a search and none is running.
struct SearchDrainView {
    std::optional<std::string> banner;
    bool toast = false;
};

inline SearchDrainView decide_search_drain(bool ok, bool same_movie) {
    SearchDrainView v;
    if (ok) {
        if (same_movie) v.banner = "Looking for a download now";
        return v;
    }
    if (same_movie) v.banner = "Search didn't start";
    v.toast = true;
    return v;
}

inline const char* search_failed_toast() {
    return "Search didn't start \xE2\x80\x94 the movie service didn't answer; "
           "try again";
}

// Adding starts a search, not a download: whether anything turns up isn't
// known yet, so the toast doesn't promise it.
inline std::string added_toast(bool not_out_at_home) {
    return not_out_at_home ? "Added \xE2\x80\x94 not out at home yet; early "
                             "downloads are usually fakes"
                           : "Added \xE2\x80\x94 looking for a download";
}

// error is RadarrClient's. "HTTP <code>: ..." and its own texts, which all
// name Radarr, mean it answered; the rest is curl's, meaning it didn't. Trying
// again is always safe: a film that did get added is refused as owned.
inline std::string add_failed_message(const std::string& error) {
    const bool answered = error.empty() || error.rfind("HTTP ", 0) == 0 ||
                          error.find("Radarr") != std::string::npos;
    return answered ? "Couldn't add it \xE2\x80\x94 the movie service had a "
                      "problem with it; try again later"
                    : "Couldn't add it \xE2\x80\x94 the movie service didn't "
                      "answer; try again";
}

// Add pressed before Radarr's quality profiles arrived.
inline const char* add_not_ready_message() {
    return "Can't add it yet \xE2\x80\x94 the movie service isn't answering; "
           "try again soon";
}

// ---------- Out at home? ----------

// Days since 1970-01-01 for "YYYY-MM-DD...". nullopt when it isn't a date.
inline std::optional<long> iso_day_number(const std::string& s) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3 ||
        m < 1 || m > 12 || d < 1 || d > 31) {
        return std::nullopt;
    }
    // Civil-to-days: years counted from March, so the leap day comes last.
    const long yy = m <= 2 ? y - 1 : y;
    const long era = (yy >= 0 ? yy : yy - 399) / 400;
    const long yoe = yy - era * 400;
    const long doy = (153L * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// True when a film has no home release yet, so what a torrent search finds is
// almost certainly fake (likely_prerelease_fakes_only is the same question for
// a film Radarr already holds). today = "YYYY-MM-DD". Never true on missing
// data, nor on a clock that isn't set yet: the Pi has no battery clock.
inline bool not_out_at_home(const TmdbMovieDetail& d, const std::string& today) {
    constexpr int kCinemaDays = 90;    // Radarr's own guess for "released"
    constexpr int kReissueDays = 365;  // a "first" home date this late isn't one
    const auto now = iso_day_number(today);
    if (!now || *now < *iso_day_number("2026-01-01")) return false;
    const auto cinema = iso_day_number(d.release_date);
    if (const auto home = iso_day_number(d.home_release_date)) {
        return *home > *now && (!cinema || *now - *cinema < kReissueDays);
    }
    return cinema && *now - *cinema < kCinemaDays;
}

// ---------- Text ----------

// "2h 15m", "45m" (under an hour), "2h" (no minutes), or "N/A" when
// zero/missing.
inline std::string format_runtime(int minutes) {
    if (minutes <= 0) return "N/A";
    int h = minutes / 60;
    int m = minutes % 60;
    if (h == 0) return std::to_string(m) + "m";
    std::ostringstream os;
    os << h << "h";
    if (m > 0) os << " " << m << "m";
    return os.str();
}

// One decimal ("7.4"); empty when unrated.
inline std::string format_rating(double rating) {
    if (rating <= 0.0) return "";
    char buf[16];
    snprintf(buf, sizeof(buf), "%.1f", rating);
    return buf;
}

// Compact vote count: 120 -> "120", 1234 -> "1.2k", 15000 -> "15k",
// 1500000 -> "1M".
inline std::string format_vote_count(int n) {
    if (n < 1000) return std::to_string(n);
    if (n < 10000) {
        int whole = n / 1000;
        int tenth = (n % 1000) / 100;
        std::ostringstream os;
        os << whole << "." << tenth << "k";
        return os.str();
    }
    if (n < 1000000) return std::to_string(n / 1000) + "k";
    return std::to_string(n / 1000000) + "M";
}

// Names joined with "  •  " (U+2022). Preserves order. Cast / directors.
inline std::string join_with_bullet(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += "  \xE2\x80\xA2  ";
        out += items[i];
    }
    return out;
}

// The page's display metadata: TMDB first; a page whose TMDB detail has no
// title falls back to the Radarr record (title, year, rating, runtime,
// overview, and the poster when TMDB gave none), then to what the grid it was
// picked from showed (no internet); "Untitled" last.
struct DetailDisplay {
    std::string title, tagline, overview, language;
    int year = 0, runtime = 0, vote_count = 0;
    double rating = 0.0;
    std::vector<std::string> genres, cast_top, directors;
    std::string poster_url;
};

inline DetailDisplay resolve_detail_display(const std::optional<TmdbMovieDetail>& tmdb,
                                            const std::optional<Movie>& movie,
                                            const KnownMovie& known = {}) {
    DetailDisplay d;
    if (tmdb.has_value()) {
        d.title      = tmdb->title;
        d.tagline    = tmdb->tagline;
        d.overview   = tmdb->overview;
        d.language   = tmdb->original_language;
        d.year       = tmdb->year;
        d.runtime    = tmdb->runtime_minutes;
        d.rating     = tmdb->rating;
        d.vote_count = tmdb->vote_count;
        d.genres     = tmdb->genres;
        d.cast_top   = tmdb->cast_top;
        d.directors  = tmdb->directors;
        d.poster_url = tmdb->poster_path;
    }
    if (d.title.empty() && movie.has_value()) {
        d.title    = movie->title;
        d.year     = movie->year;
        d.rating   = movie->rating;
        d.runtime  = movie->runtime_minutes;
        d.overview = movie->overview;
        if (d.poster_url.empty()) d.poster_url = movie->poster_url;
    }
    if (d.title.empty() && !known.title.empty()) {
        d.title  = known.title;
        d.year   = known.year;
        d.rating = known.rating;
        if (d.poster_url.empty()) d.poster_url = known.poster_url;
    }
    if (d.title.empty()) d.title = "Untitled";
    return d;
}

// The Playback hand-off title: the rich TMDB title when there is one, else
// the Radarr record's.
inline std::string detail_play_title(const std::optional<TmdbMovieDetail>& tmdb,
                                     const Movie& movie) {
    if (tmdb.has_value() && !tmdb->title.empty()) return tmdb->title;
    return movie.title;
}

// Header sub-info: "1999  ·  BTN4 back", or just the back hint.
inline std::string detail_header_sub_info(int year) {
    if (year > 0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%d  \xC2\xB7  BTN4 back", year);
        return buf;
    }
    return "BTN4 back";
}

// Meta line: "1999  •  2h 16m  •  EN" — each part only when known; the
// language code upper-cased for retro flair.
inline std::string detail_meta_line(int year, int runtime_minutes,
                                    const std::string& language) {
    std::ostringstream meta_os;
    bool first = true;
    if (year > 0) {
        meta_os << year;
        first = false;
    }
    std::string runtime_str = format_runtime(runtime_minutes);
    if (runtime_str != "N/A") {
        if (!first) meta_os << "  \xE2\x80\xA2  ";
        meta_os << runtime_str;
        first = false;
    }
    if (!language.empty()) {
        if (!first) meta_os << "  \xE2\x80\xA2  ";
        std::string lang_upper = language;
        for (auto& c : lang_upper) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
        }
        meta_os << lang_upper;
    }
    return meta_os.str();
}

// "(25k votes)".
inline std::string detail_votes_text(int vote_count) {
    return "(" + format_vote_count(vote_count) + " votes)";
}

// The AVAILABILITY readout (Add path only). Border and text share the tone.
struct AvailabilityView {
    std::string body;
    MbTone tone = MbTone::Dim;
    float alpha = 0.85f;
};

// summary is only read for Ready. One line: 55 characters fit a 4:3 screen.
inline AvailabilityView availability_view(ProwlarrClient::State state,
                                          const std::optional<ReleaseSummary>& summary,
                                          bool not_out_at_home) {
    AvailabilityView v;
    if (not_out_at_home) {
        // Whatever the search finds: seeders in green would sell a fake.
        v.body = "Not out at home yet  \xE2\x80\xA2  "
                 "Almost all downloads are fakes";
        v.tone = MbTone::Highlight2;
        v.alpha = 0.95f;
        return v;
    }
    switch (state) {
        case ProwlarrClient::State::Idle:
        case ProwlarrClient::State::Searching:
            v.body = availability_searching_message();
            break;
        case ProwlarrClient::State::Failed:
            v.body = "Couldn't check for downloads  \xE2\x80\xA2  "
                     "You can still add it";
            v.tone = MbTone::Highlight2;
            v.alpha = 0.95f;
            break;
        case ProwlarrClient::State::Ready:
            v.tone = MbTone::Highlight2;
            if (!summary || (summary->total_releases == 0 &&
                             summary->unplayable_releases == 0)) {
                v.body = "No downloads found  \xE2\x80\xA2  "
                         "Add it and the box keeps looking";
            } else if (summary->total_releases == 0) {
                v.body = "None found that play here  \xE2\x80\xA2  "
                         "Add it to keep looking";
            } else if (summary->best_seeders == 0) {
                v.body = std::to_string(summary->total_releases) +
                         " found, but nobody is sharing " +
                         (summary->total_releases == 1 ? "it" : "them") +
                         " right now";
            } else {
                char buf[160];
                snprintf(buf, sizeof(buf),
                         "%d seeders (best)  \xE2\x80\xA2  "
                         "%d releases  \xE2\x80\xA2  "
                         "%d total seeders",
                         summary->best_seeders, summary->total_releases,
                         summary->total_seeders);
                v.body = buf;
                v.tone = MbTone::Highlight1;  // green
            }
            v.alpha = 0.95f;
            break;
    }
    return v;
}

// The VPN-down banner rides every mode with a download path (Add,
// re-search); a page without a health provider treats the VPN as healthy.
inline bool vpn_banner_applies(bool has_provider, bool healthy, DetailMode mode) {
    return has_provider && !healthy &&
           (mode == DetailMode::NotInLibrary || mode == DetailMode::InLibraryNoFile);
}

inline const char* vpn_down_banner_text() {
    return "VPN TUNNEL DOWN  \xE2\x80\xA2  Adds will queue but torrents "
           "won't transfer until the tunnel comes back";
}

// The in-library-no-file banner: importing (green, imminent), pre-release
// (red — anything indexers surface now is a scam upload, one already in the
// queue included), a download under way (green), else still looking (dim).
// 69 characters fit a 4:3 screen.
struct BannerView {
    std::string text;
    MbTone tone = MbTone::Dim;
};

inline BannerView awaiting_file_banner(QueueStage stage, bool prerelease) {
    if (stage == QueueStage::Importing) {
        return {"DOWNLOADED  \xE2\x80\xA2  Importing to library \xE2\x80\x94 "
                "ready to play in a few seconds",
                MbTone::Highlight1};
    }
    if (prerelease) {
        return {stage == QueueStage::Found
                    ? "NOT OUT AT HOME YET  \xE2\x80\xA2  "
                      "The download in the Queue is probably fake"
                    : "NOT OUT AT HOME YET  \xE2\x80\xA2  "
                      "Downloads now are almost always fakes",
                MbTone::Highlight2};
    }
    if (stage == QueueStage::Found) {
        return {"DOWNLOAD FOUND  \xE2\x80\xA2  See Queue for how it's going",
                MbTone::Highlight1};
    }
    if (stage == QueueStage::Unknown) {
        return {"CHECKING FOR A DOWNLOAD", MbTone::Dim};
    }
    return {"STILL LOOKING  \xE2\x80\xA2  "
            "Checks for new uploads about every 30 minutes",
            MbTone::Dim};
}

// LibraryUnknown's banner, in the same slot. The VPN health flag is itself a
// Radarr ping, so a dead tunnel leaves the page here for as long as it lasts.
inline BannerView library_unknown_banner(bool vpn_healthy) {
    if (!vpn_healthy) {
        return {"VPN TUNNEL DOWN  \xE2\x80\xA2  Can't check your library until "
                "it reconnects \xE2\x80\x94 this page updates by itself",
                MbTone::Highlight2};
    }
    return {"CHECKING YOUR LIBRARY  \xE2\x80\xA2  The movie service "
            "hasn't answered yet \xE2\x80\x94 this page updates by itself",
            MbTone::Accent};
}

// The imported file's duration is wildly off the expected runtime.
inline std::string runtime_mismatch_text(int file_runtime_minutes, int runtime_minutes) {
    return "FILE LOOKS WRONG  \xE2\x80\xA2  " + std::to_string(file_runtime_minutes) +
           " min file vs " + std::to_string(runtime_minutes) +
           " min expected \xE2\x80\x94 probably not the real movie (use Remove, then "
           "re-add)";
}

// Error page copy. A keyless box reaches Detail through Search (Radarr's
// SkyHook proxy works without a TMDB key) and then fails here because
// get_movie() is TMDB-direct — name the real cause.
inline const char* detail_error_message(bool has_tmdb_key) {
    return has_tmdb_key ? "Can't load this movie's details. Check the internet."
                        : "No TMDB key \xE2\x80\x94 add one in the Content Manager, "
                          "Media Browser tab.";
}

inline const char* directors_label(size_t count) {
    return count == 1 ? "DIRECTED BY" : "DIRECTORS";
}

// Smart-quoted tagline.
inline std::string quoted_tagline(const std::string& tagline) {
    return std::string("\xE2\x80\x9C") + tagline + "\xE2\x80\x9D";
}

inline std::vector<chrome::Hint> detail_footer_hints() {
    return {
        {chrome::HintIcon::Btn1Yellow,  "\xE2\x80\x94"},
        {chrome::HintIcon::Btn2Red,     "Exit"},
        {chrome::HintIcon::Btn3Green,   "\xE2\x80\x94"},
        {chrome::HintIcon::Btn4Black,   "Back"},
        {chrome::HintIcon::RotaryNav,   "Action"},
        {chrome::HintIcon::RotaryPress, "Confirm"},
    };
}

// ---------- Flex column (synopsis / cast / directors) line budgets ----------
//
// The right column's three wrapped blocks share the space down to the
// section divider. Synopsis expands into whatever remains after reserving a
// minimum (label + one line) for each cast/directors block that has content;
// cast then takes what is left minus the directors minimum; directors takes
// the final remainder. Each budget is at least one line. `space` is
// content_bottom - cursor_y at the moment the block is laid out; the
// subtraction order is the original's (float rounding included).

inline int flex_line_budget(float space, float line_h) {
    return std::max(1, static_cast<int>(space / line_h));
}

inline int synopsis_line_budget(float space, bool has_cast, bool has_directors,
                                float min_section_h, float top_pad, float line_h) {
    if (has_cast) space -= min_section_h;
    if (has_directors) space -= min_section_h;
    space -= top_pad;  // synopsis's own top pad
    return flex_line_budget(space, line_h);
}

inline int cast_line_budget(float space, bool has_directors, float min_section_h,
                            float top_pad, float label_h, float line_h) {
    if (has_directors) space -= min_section_h;
    space -= top_pad + label_h;  // own header overhead
    return flex_line_budget(space, line_h);
}

inline int directors_line_budget(float space, float top_pad, float label_h,
                                 float line_h) {
    space -= top_pad + label_h;
    return flex_line_budget(space, line_h);
}

}  // namespace media_browser::ui
