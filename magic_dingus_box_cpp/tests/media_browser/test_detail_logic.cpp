// Table tests for detail_logic.h — the movie Detail screen's decisions
// (modes and button rows, profile pick, disk warning, fetch / poll / worker
// drain verdicts, and the page's composed text), moved out of
// detail_screen.cpp so they run on the Mac.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "media_browser/ui/detail_logic.h"

namespace mb = media_browser;
using namespace media_browser::ui;

namespace {

const std::string kDash = "\xE2\x80\x94";
const std::string kBullet = "  \xE2\x80\xA2  ";

std::vector<DetailAction> actions(const std::vector<DetailButton>& b) {
    std::vector<DetailAction> out;
    for (const auto& x : b) out.push_back(x.action);
    return out;
}

mb::Movie movie(int tmdb_id, int radarr_id, bool has_file) {
    mb::Movie m;
    m.tmdb_id = tmdb_id;
    m.radarr_id = radarr_id;
    m.has_file = has_file;
    return m;
}

mb::QueueItem qitem(int movie_id, const std::string& tracked) {
    mb::QueueItem q;
    q.movie_id = movie_id;
    q.tracked_download_state = tracked;
    return q;
}

}  // namespace

TEST_CASE("detail: loaded-data cache test", "[detail_logic]") {
    CHECK_FALSE(detail_has_loaded_data(DetailMode::Loading));
    CHECK_FALSE(detail_has_loaded_data(DetailMode::Error));
    CHECK_FALSE(detail_has_loaded_data(DetailMode::NoTmdb));
    CHECK(detail_has_loaded_data(DetailMode::NotInLibrary));
    CHECK(detail_has_loaded_data(DetailMode::InLibraryNoFile));
    CHECK(detail_has_loaded_data(DetailMode::InLibraryWithFile));
    // TMDB answered, so re-entry keeps the page; the poll finishes the job.
    CHECK(detail_has_loaded_data(DetailMode::LibraryUnknown));
}

TEST_CASE("detail: button row per mode", "[detail_logic]") {
    using A = DetailAction;
    CHECK(decide_detail_buttons(DetailMode::Loading, false, true).empty());
    CHECK(decide_detail_buttons(DetailMode::NoTmdb, true, true).empty());
    CHECK(actions(decide_detail_buttons(DetailMode::Error, false, false)) ==
          std::vector<A>{A::Retry});
    CHECK(actions(decide_detail_buttons(DetailMode::NotInLibrary, true, true)) ==
          std::vector<A>{A::AddToLibrary, A::MoreInfo});
    CHECK(actions(decide_detail_buttons(DetailMode::InLibraryNoFile, false, false)) ==
          std::vector<A>{A::SearchAgain, A::PickSource, A::Remove});
    CHECK(actions(decide_detail_buttons(DetailMode::InLibraryNoFile, true, false)) ==
          std::vector<A>{A::SearchAgain, A::PickSource, A::ConfirmRemove});
    // Play only when the file is truly ready.
    CHECK(actions(decide_detail_buttons(DetailMode::InLibraryWithFile, false, true)) ==
          std::vector<A>{A::Play, A::PickSource, A::Remove});
    CHECK(actions(decide_detail_buttons(DetailMode::InLibraryWithFile, true, false)) ==
          std::vector<A>{A::PickSource, A::ConfirmRemove});

    const auto row = decide_detail_buttons(DetailMode::InLibraryWithFile, true, true);
    CHECK(row[0].label == "Play");
    CHECK(row[1].label == "Pick a source");
    CHECK(row[2].label == "Confirm Remove");
    CHECK(decide_detail_buttons(DetailMode::NotInLibrary, false, false)[0].label ==
          "Add to Library");
}

TEST_CASE("detail: focus clamp", "[detail_logic]") {
    CHECK(clamp_detail_focus(-2, 3) == 0);
    CHECK(clamp_detail_focus(5, 3) == 2);
    CHECK(clamp_detail_focus(1, 3) == 1);
    CHECK(clamp_detail_focus(4, 0) == 4);  // empty row leaves it alone
    CHECK(clamp_detail_focus(-1, 0) == 0);
}

TEST_CASE("detail: button kinds", "[detail_logic]") {
    using K = chrome::ButtonKind;
    CHECK(detail_button_kind(DetailAction::Play) == K::Ok);
    CHECK(detail_button_kind(DetailAction::AddToLibrary) == K::Ok);
    CHECK(detail_button_kind(DetailAction::SearchAgain) == K::Action);
    CHECK(detail_button_kind(DetailAction::Retry) == K::Action);
    CHECK(detail_button_kind(DetailAction::PickSource) == K::Action);
    CHECK(detail_button_kind(DetailAction::Remove) == K::Warn);
    CHECK(detail_button_kind(DetailAction::ConfirmRemove) == K::Warn);
    CHECK(detail_button_kind(DetailAction::MoreInfo) == K::Neutral);
}

TEST_CASE("detail: SELECT gate", "[detail_logic]") {
    CHECK(decide_detail_activate(true, true, 3, 0) == DetailActivateGate::Removing);
    CHECK(decide_detail_activate(false, true, 3, 0) == DetailActivateGate::Adding);
    CHECK(decide_detail_activate(false, false, 0, 0) == DetailActivateGate::Nothing);
    CHECK(decide_detail_activate(false, false, 3, 3) == DetailActivateGate::Nothing);
    CHECK(decide_detail_activate(false, false, 3, -1) == DetailActivateGate::Nothing);
    CHECK(decide_detail_activate(false, false, 3, 2) == DetailActivateGate::Dispatch);
}

TEST_CASE("detail: quality profile pick order", "[detail_logic]") {
    std::vector<mb::QualityProfile> ps;
    CHECK(pick_movie_quality_profile_id(ps) == 0);
    ps.push_back({1, "SD", 0, {}});
    CHECK(pick_movie_quality_profile_id(ps) == 1);  // first as last resort
    ps.push_back({2, "Ultra 1080p+", 0, {}});
    CHECK(pick_movie_quality_profile_id(ps) == 2);  // contains "1080p"
    ps.push_back({3, "HD-1080p", 0, {}});
    CHECK(pick_movie_quality_profile_id(ps) == 3);
    ps.push_back({4, "HD - 720p/1080p", 0, {}});
    CHECK(pick_movie_quality_profile_id(ps) == 4);
    ps.push_back({5, "Any", 0, {}});
    CHECK(pick_movie_quality_profile_id(ps) == 5);
}

TEST_CASE("detail: low-space warning", "[detail_logic]") {
    constexpr std::uintmax_t kGiB = 1024ULL * 1024 * 1024;
    CHECK_FALSE(low_space_warning(std::nullopt).has_value());
    CHECK_FALSE(low_space_warning(0).has_value());
    CHECK_FALSE(low_space_warning(15 * kGiB).has_value());
    CHECK_FALSE(low_space_warning(400 * kGiB).has_value());
    const auto w = low_space_warning(15 * kGiB - 1);
    REQUIRE(w.has_value());
    CHECK(*w == "Warning: only 14 GB free " + kDash +
                    " large releases may fail to import");
    CHECK(*low_space_warning(kGiB / 2) == "Warning: only 0 GB free " + kDash +
                                              " large releases may fail to import");
}

TEST_CASE("detail: library match and mode", "[detail_logic]") {
    const std::vector<mb::Movie> lib{movie(10, 1, false), movie(20, 2, true)};
    CHECK(find_movie_by_tmdb(lib, 20) == &lib[1]);
    CHECK(find_movie_by_tmdb(lib, 30) == nullptr);
    CHECK(mode_for_library_match(nullptr) == DetailMode::NotInLibrary);
    CHECK(mode_for_library_match(&lib[0]) == DetailMode::InLibraryNoFile);
    CHECK(mode_for_library_match(&lib[1]) == DetailMode::InLibraryWithFile);
}

// Radarr is stopped for a movie and takes 20-40 s to come back, so the page
// opened right after one gets no answer. That used to read as "not in your
// library": Add to Library on a film the owner has, and a refused add
// (hardware, 2026-12-21: three of five adds).
TEST_CASE("detail: an unanswered library read never offers Add",
          "[detail_logic]") {
    const LibraryVerdict v =
        decide_library_verdict(/*library_ok=*/false, /*library=*/{},
                               /*last_known=*/{}, 20);
    CHECK(v.mode == DetailMode::LibraryUnknown);
    CHECK(v.movie == nullptr);
    CHECK(decide_detail_buttons(DetailMode::LibraryUnknown, false, true).empty());
}

TEST_CASE("detail: an unanswered read falls back to the last good library",
          "[detail_logic]") {
    const std::vector<mb::Movie> last{movie(10, 1, false), movie(20, 2, true)};
    LibraryVerdict v = decide_library_verdict(false, {}, last, 20);
    CHECK(v.mode == DetailMode::InLibraryWithFile);
    CHECK(v.movie == &last[1]);
    v = decide_library_verdict(false, {}, last, 10);
    CHECK(v.mode == DetailMode::InLibraryNoFile);
    CHECK(v.movie == &last[0]);
    // Absent from an OLD list proves nothing: it may have been added since.
    CHECK(decide_library_verdict(false, {}, last, 30).mode ==
          DetailMode::LibraryUnknown);
}

TEST_CASE("detail: an owned film opens without the internet", "[detail_logic]") {
    // TMDB only decorates the page; the file is on the drive. No TMDB answer
    // used to be the Error page: Retry, and no Play.
    const std::vector<mb::Movie> last{movie(10, 1, false), movie(20, 2, true)};
    const LibraryVerdict owned = decide_library_verdict(false, {}, last, 20);
    CHECK(detail_page_mode(/*tmdb_ok=*/false, owned) == DetailMode::InLibraryWithFile);
    CHECK(detail_page_mode(false, decide_library_verdict(true, last, {}, 10)) ==
          DetailMode::InLibraryNoFile);
    CHECK(detail_page_mode(true, owned) == DetailMode::InLibraryWithFile);
    // Nothing to show for a film we have no record of, whatever Radarr says.
    CHECK(detail_page_mode(false, decide_library_verdict(true, last, {}, 30)) ==
          DetailMode::Error);
    CHECK(detail_page_mode(false, decide_library_verdict(false, {}, last, 30)) ==
          DetailMode::Error);
    CHECK(detail_page_mode(true, decide_library_verdict(true, last, {}, 30)) ==
          DetailMode::NotInLibrary);
}

TEST_CASE("detail: an answered library read overrides the last good one",
          "[detail_logic]") {
    const std::vector<mb::Movie> fresh{movie(10, 1, true)};
    const std::vector<mb::Movie> last{movie(10, 1, false), movie(20, 2, true)};
    const LibraryVerdict v = decide_library_verdict(true, fresh, last, 10);
    CHECK(v.mode == DetailMode::InLibraryWithFile);
    CHECK(v.movie == &fresh[0]);
    // Radarr answered and it is not there: removed since. Add is right.
    CHECK(decide_library_verdict(true, fresh, last, 20).mode ==
          DetailMode::NotInLibrary);
}

TEST_CASE("detail: the page re-asks until the library answers",
          "[detail_logic]") {
    using P = DetailPoll;
    using M = DetailMode;
    CHECK(decide_detail_poll(M::LibraryUnknown, false) == P::Library);
    // Shown from the last good list: right now, but not confirmed. A file
    // replaced or removed since would leave the page wrong for good.
    CHECK(decide_detail_poll(M::InLibraryWithFile, false) == P::Library);
    CHECK(decide_detail_poll(M::InLibraryNoFile, false) == P::Library);
    // Radarr answered: only an awaited download is still worth watching.
    CHECK(decide_detail_poll(M::InLibraryNoFile, true) == P::File);
    CHECK(decide_detail_poll(M::InLibraryWithFile, true) == P::None);
    CHECK(decide_detail_poll(M::NotInLibrary, true) == P::None);
    // A refused add puts the page back to unknown after an answered read.
    CHECK(decide_detail_poll(M::LibraryUnknown, true) == P::Library);
    for (bool answered : {false, true}) {
        CHECK(decide_detail_poll(M::Loading, answered) == P::None);
        CHECK(decide_detail_poll(M::Error, answered) == P::None);
        CHECK(decide_detail_poll(M::NoTmdb, answered) == P::None);
    }
    // Quick while the page may be wrong; the old 9 s while a file is awaited.
    CHECK(detail_poll_interval_ms(P::Library) == 2000);
    CHECK(detail_poll_interval_ms(P::File) == 9000);
}

TEST_CASE("detail: the waiting page says so and that it updates by itself",
          "[detail_logic]") {
    // The health flag IS a Radarr ping, so a dead tunnel lands on this page
    // too, and there "starting" would be a promise nobody keeps.
    const BannerView down = library_unknown_banner(/*vpn_healthy=*/false);
    CHECK(down.text == "VPN TUNNEL DOWN" + kBullet +
                           "Can't check your library until it reconnects " +
                           kDash + " this page updates by itself");
    CHECK(down.tone == MbTone::Highlight2);
    const BannerView b = library_unknown_banner(/*vpn_healthy=*/true);
    CHECK(b.text == "CHECKING YOUR LIBRARY" + kBullet +
                        "The movie service hasn't answered yet " + kDash +
                        " this page updates by itself");
    CHECK(b.tone == MbTone::Accent);
}

TEST_CASE("detail: a refused add for a film already owned is not a failure",
          "[detail_logic]") {
    // Radarr's own body, as RadarrClient reports it.
    const std::string refused =
        "HTTP 400: [ { \"propertyName\": \"TmdbId\", \"errorMessage\": "
        "\"This movie has already been added\", \"errorCode\": "
        "\"MovieExistsValidator\" } ]";
    CHECK(add_refused_as_owned(refused));
    CHECK_FALSE(add_refused_as_owned("HTTP 400: [ { \"errorMessage\": "
                                     "\"Invalid Path\" } ]"));
    CHECK_FALSE(add_refused_as_owned("curl: Timeout was reached"));
    CHECK_FALSE(add_refused_as_owned(""));

    CHECK(decide_add_drain(false, true, 5, 5) == AddDrain::AlreadyOwned);
    CHECK(decide_add_drain(false, true, 6, 5) == AddDrain::AlreadyOwned);
    // A successful add never reads the refusal flag.
    CHECK(decide_add_drain(true, true, 5, 5) == AddDrain::Success);
}

TEST_CASE("detail: queue import probe — the first row for the movie decides",
          "[detail_logic]") {
    CHECK(queue_stage({}, 7) == QueueStage::NotQueued);
    CHECK(queue_stage({qitem(3, "downloading"), qitem(7, "importing")}, 7) ==
          QueueStage::Importing);
    CHECK(queue_stage({qitem(7, "importPending")}, 7) == QueueStage::Importing);
    CHECK(queue_stage({qitem(7, "downloading"), qitem(7, "importing")}, 7) ==
          QueueStage::Found);
    CHECK(queue_stage({qitem(7, "")}, 7) == QueueStage::Found);
    CHECK(queue_stage({qitem(3, "importing")}, 7) == QueueStage::NotQueued);
}

TEST_CASE("detail: library poll drain", "[detail_logic]") {
    using S = LibraryPollStep;
    CHECK(decide_library_poll(DetailMode::Loading, true, true, true) == S::Ignore);
    CHECK(decide_library_poll(DetailMode::InLibraryWithFile, true, true, true) ==
          S::Ignore);
    CHECK(decide_library_poll(DetailMode::InLibraryNoFile, false, true, true) ==
          S::Ignore);
    CHECK(decide_library_poll(DetailMode::InLibraryNoFile, true, false, false) ==
          S::Ignore);
    CHECK(decide_library_poll(DetailMode::InLibraryNoFile, true, true, true) ==
          S::FileLanded);
    CHECK(decide_library_poll(DetailMode::InLibraryNoFile, true, true, false) ==
          S::StillWaiting);
}

TEST_CASE("detail: worker drains", "[detail_logic]") {
    CHECK(decide_add_drain(false, false, 5, 5) == AddDrain::Failed);
    CHECK(decide_add_drain(true, false, 6, 5) == AddDrain::OtherMovie);
    CHECK(decide_add_drain(true, false, 5, 5) == AddDrain::Success);

    CHECK(decide_remove_drain(false, 5, 5) == RemoveDrain::Failed);
    CHECK(decide_remove_drain(true, 5, 5) == RemoveDrain::Removed);
    // Keyed on the page's film, not on its library record: a page still
    // loading has none yet, and used to be thrown to Library by the previous
    // film's remove.
    CHECK(decide_remove_drain(true, 6, 5) == RemoveDrain::OtherMovie);

    auto v = decide_search_drain(true, true);
    CHECK(v.banner == std::optional<std::string>("Looking for a download now"));
    CHECK_FALSE(v.toast);
    v = decide_search_drain(true, false);
    CHECK_FALSE(v.banner.has_value());
    CHECK_FALSE(v.toast);
    v = decide_search_drain(false, true);
    CHECK(v.banner == std::optional<std::string>("Search didn't start"));
    CHECK(v.toast);
    v = decide_search_drain(false, false);
    CHECK_FALSE(v.banner.has_value());
    CHECK(v.toast);
    CHECK(std::string(search_failed_toast()) ==
          "Search didn't start " + kDash +
              " the movie service didn't answer; try again");
}

TEST_CASE("detail: what adding a film says", "[detail_logic]") {
    // Adding starts a SEARCH. "Downloading" was a promise nothing had checked.
    CHECK(added_toast(false) == "Added " + kDash + " looking for a download");
    CHECK(added_toast(true) == "Added " + kDash +
                                   " not out at home yet; early downloads "
                                   "are usually fakes");
    CHECK(add_failed_message("Timeout was reached") ==
          "Couldn't add it " + kDash +
              " the movie service didn't answer; try again");
    // It did answer: "didn't answer; try again" would send the owner round in
    // circles (a missing root folder doesn't fix itself).
    for (const char* answered : {"HTTP 500: {}", "No root folder configured in Radarr",
                                 "Radarr lookup returned no results", ""}) {
        INFO(answered);
        CHECK(add_failed_message(answered) ==
              "Couldn't add it " + kDash +
                  " the movie service had a problem with it; try again later");
    }
    CHECK(std::string(add_not_ready_message()) ==
          "Can't add it yet " + kDash +
              " the movie service isn't answering; try again soon");
}

TEST_CASE("detail: whether a film is out at home", "[detail_logic]") {
    const std::string today = "2026-12-21";
    const auto film = [](const char* cinema, const char* home) {
        mb::TmdbMovieDetail d;
        d.release_date = cinema;
        d.home_release_date = home;
        return d;
    };
    // A known home release settles it, both ways and to the day.
    CHECK_FALSE(not_out_at_home(film("2026-12-01", "2026-12-21"), today));
    CHECK(not_out_at_home(film("2026-12-01", "2026-12-22"), today));
    // Long after the cinema run, a "future" home date is a reissue.
    CHECK_FALSE(not_out_at_home(film("1972-03-24", "2027-03-01"), today));
    CHECK(not_out_at_home(film("", "2027-03-01"), today));
    // None known: not until 90 days after cinemas, as Radarr counts it.
    CHECK(not_out_at_home(film("2027-05-01", ""), today));
    CHECK(not_out_at_home(film("2026-12-20", ""), today));
    CHECK(not_out_at_home(film("2026-09-23", ""), today));        // 89 days
    CHECK_FALSE(not_out_at_home(film("2026-09-22", ""), today));  // 90 days
    CHECK_FALSE(not_out_at_home(film("1999-03-30", ""), today));
    // Missing or odd data never warns, nor does a clock that isn't set yet
    // (the Pi has no battery clock: every film is in 1970's future).
    CHECK_FALSE(not_out_at_home(film("", ""), today));
    CHECK_FALSE(not_out_at_home(film("soon", "tba"), today));
    CHECK_FALSE(not_out_at_home(film("2026-13-45", ""), today));
    CHECK_FALSE(not_out_at_home(film("2027-05-01", ""), ""));
    CHECK_FALSE(not_out_at_home(film("1999-03-30", ""), "1970-01-01"));
}

TEST_CASE("detail: formatters", "[detail_logic]") {
    CHECK(format_runtime(0) == "N/A");
    CHECK(format_runtime(-5) == "N/A");
    CHECK(format_runtime(45) == "45m");
    CHECK(format_runtime(120) == "2h");
    CHECK(format_runtime(136) == "2h 16m");
    CHECK(format_rating(0.0) == "");
    CHECK(format_rating(7.44) == "7.4");
    CHECK(format_rating(10.0) == "10.0");
    CHECK(format_vote_count(120) == "120");
    CHECK(format_vote_count(1234) == "1.2k");
    CHECK(format_vote_count(9999) == "9.9k");
    CHECK(format_vote_count(15000) == "15k");
    CHECK(format_vote_count(1500000) == "1M");
    CHECK(join_with_bullet({}) == "");
    CHECK(join_with_bullet({"A"}) == "A");
    CHECK(join_with_bullet({"A", "B", "C"}) == "A" + kBullet + "B" + kBullet + "C");
}

TEST_CASE("detail: display metadata fallback chain", "[detail_logic]") {
    mb::TmdbMovieDetail t;
    t.title = "Heat";
    t.year = 1995;
    t.runtime_minutes = 170;
    t.poster_path = "tmdb.jpg";
    t.genres = {"Crime"};
    mb::Movie m = movie(949, 3, true);
    m.title = "Heat (Radarr)";
    m.year = 1994;
    m.poster_url = "radarr.jpg";
    m.overview = "radarr overview";

    auto d = resolve_detail_display(t, m);
    CHECK(d.title == "Heat");
    CHECK(d.year == 1995);
    CHECK(d.poster_url == "tmdb.jpg");
    CHECK(d.overview.empty());  // TMDB wins wholesale when it has a title

    t.title.clear();
    d = resolve_detail_display(t, m);
    CHECK(d.title == "Heat (Radarr)");
    CHECK(d.year == 1994);
    CHECK(d.overview == "radarr overview");
    CHECK(d.poster_url == "tmdb.jpg");  // TMDB's poster kept when it had one
    CHECK(d.genres == std::vector<std::string>{"Crime"});

    t.poster_path.clear();
    CHECK(resolve_detail_display(t, m).poster_url == "radarr.jpg");
    CHECK(resolve_detail_display(std::nullopt, std::nullopt).title == "Untitled");

    // No internet: what the grid the film was picked from already showed.
    const KnownMovie known{"Heat (grid)", "grid.jpg", 1995, 8.2};
    d = resolve_detail_display(std::nullopt, std::nullopt, known);
    CHECK(d.title == "Heat (grid)");
    CHECK(d.year == 1995);
    CHECK(d.rating == 8.2);
    CHECK(d.poster_url == "grid.jpg");
    CHECK(resolve_detail_display(std::nullopt, m, known).title == "Heat (Radarr)");
    CHECK(resolve_detail_display(t, std::nullopt, known).title == "Heat (grid)");

    CHECK(detail_play_title(std::nullopt, m) == "Heat (Radarr)");
    t.title = "Heat";
    CHECK(detail_play_title(t, m) == "Heat");
}

TEST_CASE("detail: header, meta and small copy", "[detail_logic]") {
    CHECK(detail_header_sub_info(1999) == "1999  \xC2\xB7  BTN4 back");
    CHECK(detail_header_sub_info(0) == "BTN4 back");

    CHECK(detail_meta_line(1999, 136, "en") ==
          "1999" + kBullet + "2h 16m" + kBullet + "EN");
    CHECK(detail_meta_line(0, 0, "") == "");
    CHECK(detail_meta_line(0, 95, "") == "1h 35m");
    CHECK(detail_meta_line(0, 45, "") == "45m");
    CHECK(detail_meta_line(0, 0, "fr") == "FR");
    CHECK(detail_meta_line(2001, 0, "") == "2001");
    CHECK(detail_votes_text(25000) == "(25k votes)");

    CHECK(std::string(directors_label(1)) == "DIRECTED BY");
    CHECK(std::string(directors_label(2)) == "DIRECTORS");
    CHECK(quoted_tagline("Free your mind.") ==
          "\xE2\x80\x9C" "Free your mind.\xE2\x80\x9D");
    CHECK(std::string(detail_error_message(true)) ==
          "Can't load this movie's details. Check the internet.");
    CHECK(std::string(detail_error_message(false)) ==
          "No TMDB key " + kDash + " add one in the Content Manager, Media Browser tab.");

    const auto hints = detail_footer_hints();
    REQUIRE(hints.size() == 6);
    CHECK(hints[3].action == "Back");
    CHECK(hints[4].action == "Action");
    CHECK(hints[5].action == "Confirm");
}

TEST_CASE("detail: availability readout", "[detail_logic]") {
    using S = mb::ProwlarrClient::State;
    auto v = availability_view(S::Searching, std::nullopt, false);
    CHECK(v.body == availability_searching_message());
    CHECK(v.tone == MbTone::Dim);
    CHECK(v.alpha == 0.85f);
    CHECK(availability_view(S::Idle, std::nullopt, false).body ==
          availability_searching_message());

    v = availability_view(S::Failed, std::nullopt, false);
    CHECK(v.body == "Couldn't check for downloads" + kBullet +
                        "You can still add it");
    CHECK(v.tone == MbTone::Highlight2);
    CHECK(v.alpha == 0.95f);

    v = availability_view(S::Ready, std::nullopt, false);
    CHECK(v.body == "No downloads found" + kBullet +
                        "Add it and the box keeps looking");
    CHECK(v.tone == MbTone::Highlight2);
    mb::ReleaseSummary sum;
    v = availability_view(S::Ready, sum, false);  // zero releases
    CHECK(v.tone == MbTone::Highlight2);

    // Only 4K/HDR and the like: nothing here would play.
    sum.unplayable_releases = 7;
    v = availability_view(S::Ready, sum, false);
    CHECK(v.body == "None found that play here" + kBullet +
                        "Add it to keep looking");
    CHECK(v.tone == MbTone::Highlight2);

    // Listed, but with nobody to download from.
    sum.total_releases = 3;
    v = availability_view(S::Ready, sum, false);
    CHECK(v.body == "3 found, but nobody is sharing them right now");
    CHECK(v.tone == MbTone::Highlight2);
    sum.total_releases = 1;
    CHECK(availability_view(S::Ready, sum, false).body ==
          "1 found, but nobody is sharing it right now");

    sum.total_releases = 4;
    sum.best_seeders = 30;
    sum.total_seeders = 51;
    v = availability_view(S::Ready, sum, false);
    CHECK(v.body == "30 seeders (best)" + kBullet + "4 releases" + kBullet +
                        "51 total seeders");
    CHECK(v.tone == MbTone::Highlight1);
    CHECK(v.alpha == 0.95f);

    // Not out at home: the same numbers in green would sell a fake, and the
    // warning doesn't wait for the search.
    for (const auto st : {S::Idle, S::Searching, S::Failed, S::Ready}) {
        v = availability_view(st, sum, true);
        CHECK(v.body == "Not out at home yet" + kBullet +
                            "Almost all downloads are fakes");
        CHECK(v.tone == MbTone::Highlight2);
        CHECK(v.alpha == 0.95f);
    }
}

TEST_CASE("detail: download messages fit a 4:3 screen", "[detail_logic]") {
    // One line, cut with "..." past the edge. On the 960-wide canvas the
    // column holds 500 px of DejaVu Sans Mono at 14 px (7.24 px a character):
    // 69 characters, 14 of them the "AVAILABILITY" label.
    const auto chars = [](const std::string& s) {
        return std::count_if(s.begin(), s.end(), [](char c) {
            return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
        });
    };
    using S = mb::ProwlarrClient::State;
    mb::ReleaseSummary unplayable, unshared;
    unplayable.unplayable_releases = 12;
    unshared.total_releases = 120;
    for (const auto& body : {availability_view(S::Failed, std::nullopt, false).body,
                             availability_view(S::Ready, std::nullopt, false).body,
                             availability_view(S::Ready, unplayable, false).body,
                             availability_view(S::Ready, unshared, false).body,
                             availability_view(S::Ready, std::nullopt, true).body}) {
        INFO(body);
        CHECK(chars(body) <= 55);
    }
    for (const auto stage : {QueueStage::Unknown, QueueStage::NotQueued,
                             QueueStage::Found, QueueStage::Importing}) {
        for (const bool prerelease : {false, true}) {
            const std::string text = awaiting_file_banner(stage, prerelease).text;
            INFO(text);
            CHECK(chars(text) <= 69);
        }
    }
}

TEST_CASE("detail: banners", "[detail_logic]") {
    CHECK(vpn_banner_applies(true, false, DetailMode::NotInLibrary));
    CHECK(vpn_banner_applies(true, false, DetailMode::InLibraryNoFile));
    CHECK_FALSE(vpn_banner_applies(true, false, DetailMode::InLibraryWithFile));
    CHECK_FALSE(vpn_banner_applies(true, true, DetailMode::NotInLibrary));
    CHECK_FALSE(vpn_banner_applies(false, false, DetailMode::NotInLibrary));
    CHECK(std::string(vpn_down_banner_text()).rfind("VPN TUNNEL DOWN", 0) == 0);

    auto b = awaiting_file_banner(QueueStage::Importing, true);  // importing wins
    CHECK(b.tone == MbTone::Highlight1);
    CHECK(b.text.rfind("DOWNLOADED", 0) == 0);
    // A download is under way: "still looking" was the banner until it ended.
    b = awaiting_file_banner(QueueStage::Found, false);
    CHECK(b.tone == MbTone::Highlight1);
    CHECK(b.text == "DOWNLOAD FOUND" + kBullet + "See Queue for how it's going");
    b = awaiting_file_banner(QueueStage::Found, true);
    CHECK(b.tone == MbTone::Highlight2);
    CHECK(b.text == "NOT OUT AT HOME YET" + kBullet +
                        "The download in the Queue is probably fake");
    b = awaiting_file_banner(QueueStage::Unknown, false);  // queue not read yet
    CHECK(b.tone == MbTone::Dim);
    CHECK(b.text == "CHECKING FOR A DOWNLOAD");
    CHECK(awaiting_file_banner(QueueStage::Unknown, true).text ==
          awaiting_file_banner(QueueStage::NotQueued, true).text);
    b = awaiting_file_banner(QueueStage::NotQueued, true);
    CHECK(b.tone == MbTone::Highlight2);
    CHECK(b.text == "NOT OUT AT HOME YET" + kBullet +
                        "Downloads now are almost always fakes");
    b = awaiting_file_banner(QueueStage::NotQueued, false);
    CHECK(b.tone == MbTone::Dim);
    CHECK(b.text == "STILL LOOKING" + kBullet +
                        "Checks for new uploads about every 30 minutes");

    CHECK(runtime_mismatch_text(3, 120) ==
          "FILE LOOKS WRONG" + kBullet + "3 min file vs 120 min expected " + kDash +
              " probably not the real movie (use Remove, then re-add)");
}

TEST_CASE("detail: flex column line budgets", "[detail_logic]") {
    // line_h 28, min section 70, top pad 14, label 22.
    CHECK(synopsis_line_budget(300.0f, false, false, 70.0f, 14.0f, 28.0f) == 10);
    CHECK(synopsis_line_budget(300.0f, true, true, 70.0f, 14.0f, 28.0f) == 5);
    CHECK(synopsis_line_budget(50.0f, true, true, 70.0f, 14.0f, 28.0f) == 1);  // floor 1
    CHECK(cast_line_budget(200.0f, true, 70.0f, 14.0f, 22.0f, 28.0f) == 3);
    CHECK(cast_line_budget(200.0f, false, 70.0f, 14.0f, 22.0f, 28.0f) == 5);
    CHECK(directors_line_budget(100.0f, 14.0f, 22.0f, 28.0f) == 2);
    CHECK(directors_line_budget(-40.0f, 14.0f, 22.0f, 28.0f) == 1);
}
