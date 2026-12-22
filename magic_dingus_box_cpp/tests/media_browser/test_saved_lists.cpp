// SavedLists: the last good answer from Radarr, Sonarr and TMDB, kept on disk
// so the Movies screens have something to show when a service doesn't answer.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "media_browser/radarr/radarr_client.h"
#include "media_browser/saved_lists.h"
#include "media_browser/sonarr/sonarr_client.h"
#include "media_browser/tmdb_client.h"

namespace mb = media_browser;
namespace fs = std::filesystem;
using mb::SavedLists;

namespace {

struct TempPrefix {
    fs::path dir;
    TempPrefix() {
        dir = fs::temp_directory_path() /
              ("mdb_saved_" + std::to_string(std::chrono::steady_clock::now()
                                                  .time_since_epoch().count()));
        fs::create_directories(dir);
    }
    ~TempPrefix() { std::error_code ec; fs::remove_all(dir, ec); }
    std::string prefix() const { return (dir / "media_browser.db.saved-").string(); }
};

// Each service client with its transport replaced; "" = no answer.
struct FakeRadarr : mb::RadarrClient {
    FakeRadarr() : RadarrClient(Config{}) {}
    std::string body;
    long delete_code = 200;
    std::string http_get(const std::string&) override { return body; }
    long http_delete(const std::string&) override { return delete_code; }
};
struct FakeSonarr : mb::SonarrClient {
    FakeSonarr() : SonarrClient(Config{}) {}
    std::string body;
    std::string http_get(const std::string&) override { return body; }
};
struct FakeTmdb : mb::TmdbClient {
    FakeTmdb() : TmdbClient("key") {}
    std::string body, last_url;
    std::string http_get(const std::string& url) override {
        last_url = url;
        return body;
    }
};

const char* kTwoMovies =
    R"([{"id":1,"tmdbId":11,"title":"One","hasFile":true},
        {"id":2,"tmdbId":22,"title":"Two","hasFile":false}])";
const char* kOneShow = R"([{"id":7,"tmdbId":77,"title":"Show"}])";
const char* kMoviePage =
    R"({"page":1,"total_pages":9,"results":[
        {"id":5,"title":"Five","release_date":"2020-01-01"},
        {"id":6,"title":"Six","release_date":"2021-01-01"}]})";
const char* kTvPage =
    R"({"page":1,"total_pages":9,"results":[
        {"id":5,"name":"Fives","first_air_date":"2020-01-01"}]})";

}  // namespace

TEST_CASE("saved lists survive a restart", "[saved_lists]") {
    TempPrefix t;
    {
        SavedLists s(t.prefix());
        s.load();
        CHECK(s.get(SavedLists::kMovies).empty());
        s.save(SavedLists::kMovies, "movies");
        s.save(SavedLists::kShows, "shows");
        // Available at once: a screen must not wait for the SD card.
        CHECK(s.get(SavedLists::kMovies) == "movies");
        s.flush_for_tests();
    }
    SavedLists s(t.prefix());
    CHECK(s.get(SavedLists::kMovies).empty());  // nothing is read until load()
    s.load();
    CHECK(s.get(SavedLists::kMovies) == "movies");
    CHECK(s.get(SavedLists::kShows) == "shows");
}

TEST_CASE("saved lists sit under the watch database's protected name",
          "[saved_lists]") {
    // Every updater, deploy and clone script already keeps or wipes
    // `media_browser.db*`; the library is as private as the watch history.
    TempPrefix t;
    SavedLists s(t.prefix());
    s.save(SavedLists::kMovies, "movies");
    s.flush_for_tests();
    int files = 0;
    for (const auto& e : fs::directory_iterator(t.dir)) {
        ++files;
        CHECK(e.path().filename().string().rfind("media_browser.db", 0) == 0);
    }
    CHECK(files == 1);
}

TEST_CASE("an unchanged list is not written again", "[saved_lists]") {
    int writes = 0;
    std::mutex mu;
    SavedLists s("/unused/media_browser.db.saved-",
                 [&](const std::string&, const std::string&) {
                     std::lock_guard<std::mutex> lk(mu);
                     ++writes;
                     return true;
                 });
    s.save(SavedLists::kMovies, "a"); s.flush_for_tests();
    s.save(SavedLists::kMovies, "a"); s.flush_for_tests();
    CHECK(writes == 1);
    s.save(SavedLists::kMovies, "b"); s.flush_for_tests();
    CHECK(writes == 2);
}

TEST_CASE("a failed write is retried with the next save", "[saved_lists]") {
    std::map<std::string, std::string> disk;
    std::mutex mu;
    bool full = true;
    SavedLists s("p-", [&](const std::string& path, const std::string& body) {
        std::lock_guard<std::mutex> lk(mu);
        if (full) return false;
        disk[path] = body;
        return true;
    });
    s.save(SavedLists::kMovies, "movies"); s.flush_for_tests();
    CHECK(s.get(SavedLists::kMovies) == "movies");
    { std::lock_guard<std::mutex> lk(mu); CHECK(disk.empty()); full = false; }
    s.save(SavedLists::kShows, "shows"); s.flush_for_tests();
    CHECK(disk.size() == 2);
}

TEST_CASE("an absurdly large answer is not kept", "[saved_lists]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    s.save(SavedLists::kMovies, "good");
    s.save(SavedLists::kMovies, std::string(SavedLists::kMaxBytes + 1, 'x'));
    CHECK(s.get(SavedLists::kMovies) == "good");
}

TEST_CASE("Radarr: the last library it gave is still there when it stops answering",
          "[saved_lists][radarr]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeRadarr r;
    CHECK(r.last_known_library()->empty());      // nothing wired: no crash
    r.set_saved_lists(&s);
    r.body = kTwoMovies;
    REQUIRE(r.get_library_checked().has_value());
    r.body = "";                                // Radarr stopped
    CHECK_FALSE(r.get_library_checked().has_value());  // still "no answer"
    const auto last = r.last_known_library();
    REQUIRE(last->size() == 2);
    CHECK((*last)[0].tmdb_id == 11);
    CHECK((*last)[0].has_file);

    FakeRadarr next_run;                        // the box restarts, still down
    next_run.set_saved_lists(&s);
    CHECK(next_run.last_known_library()->size() == 2);
}

TEST_CASE("Radarr: garbage never replaces a good saved library, an empty library does",
          "[saved_lists][radarr]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeRadarr r;
    r.set_saved_lists(&s);
    r.body = kTwoMovies;
    (void)r.get_library_checked();
    for (const char* bad : {"<html>502</html>", "{\"error\":1}", "[1,2]", "null"}) {
        r.body = bad;
        // Not an answer at all: "Library is empty" would be a lie.
        CHECK_FALSE(r.get_library_checked().has_value());
        CHECK(r.last_known_library()->size() == 2);
    }
    r.body = " [ ]\n";                          // the owner removed everything
    (void)r.get_library_checked();
    CHECK(r.last_known_library()->empty());
}

TEST_CASE("Sonarr: the last library it gave is still there when it stops answering",
          "[saved_lists][sonarr]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeSonarr r;
    r.set_saved_lists(&s);
    r.body = kOneShow;
    REQUIRE(r.get_library_checked().has_value());
    r.body = "";
    CHECK_FALSE(r.get_library_checked().has_value());
    REQUIRE(r.last_known_library()->size() == 1);
    CHECK((*r.last_known_library())[0].tmdb_id == 77);
}

TEST_CASE("TMDB: the first page of each chart is kept, per chart and kind",
          "[saved_lists][tmdb]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeTmdb c;
    CHECK(c.saved_chart(mb::MediaKind::Movie, mb::TmdbChart::Popular).hits.empty());
    c.set_saved_lists(&s);
    c.body = kMoviePage;
    CHECK(c.get_popular(1).ok);
    c.body = kTvPage;
    CHECK(c.get_tv_popular(1).ok);

    const auto movies = c.saved_chart(mb::MediaKind::Movie, mb::TmdbChart::Popular);
    REQUIRE(movies.ok);
    REQUIRE(movies.hits.size() == 2);
    CHECK(movies.hits[0].kind == mb::MediaKind::Movie);
    const auto tv = c.saved_chart(mb::MediaKind::Tv, mb::TmdbChart::Popular);
    REQUIRE(tv.hits.size() == 1);
    CHECK(tv.hits[0].kind == mb::MediaKind::Tv);  // ids overlap: kind matters
    CHECK(c.saved_chart(mb::MediaKind::Movie, mb::TmdbChart::TopRated).hits.empty());
    CHECK(c.saved_chart(mb::MediaKind::Tv, mb::TmdbChart::TopRated).hits.empty());
}

TEST_CASE("TMDB: later pages, failures and empty pages never replace a saved chart",
          "[saved_lists][tmdb]") {
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeTmdb c;
    c.set_saved_lists(&s);
    c.body = kMoviePage;
    (void)c.get_top_rated(1);
    c.body = R"({"page":2,"results":[{"id":9,"title":"Nine"}]})";
    (void)c.get_top_rated(2);
    c.body = "";
    (void)c.get_top_rated(1);
    c.body = R"({"status_code":7,"status_message":"Invalid API key"})";
    (void)c.get_top_rated(1);
    c.body = R"({"page":1,"results":[]})";
    (void)c.get_top_rated(1);
    const auto kept = c.saved_chart(mb::MediaKind::Movie, mb::TmdbChart::TopRated);
    REQUIRE(kept.hits.size() == 2);
    CHECK(kept.hits[0].tmdb_id == 5);
}

TEST_CASE("Radarr: a removed film leaves the last known library at once",
          "[saved_lists][radarr]") {
    // The saved body still held it until the next answered read, so a film
    // just removed could come back on screen when Radarr stopped.
    TempPrefix t;
    SavedLists s(t.prefix());
    FakeRadarr r;
    r.set_saved_lists(&s);
    r.body = kTwoMovies;
    (void)r.get_library_checked();
    r.delete_code = 500;
    CHECK_FALSE(r.remove_movie(1, true));
    CHECK(r.last_known_library()->size() == 2);     // refused: still there
    r.delete_code = 200;
    CHECK(r.remove_movie(1, true));
    REQUIRE(r.last_known_library()->size() == 1);
    CHECK((*r.last_known_library())[0].radarr_id == 2);
    FakeRadarr next_run;
    next_run.set_saved_lists(&s);
    REQUIRE(next_run.last_known_library()->size() == 1);
    CHECK((*next_run.last_known_library())[0].radarr_id == 2);
}

TEST_CASE("Radarr: a download that landed updates the last known library",
          "[saved_lists][radarr]") {
    // The film page polls one film. Without this, reopening it while Radarr
    // is down offered Search Again for a film that is on the drive.
    FakeRadarr r;
    r.body = kTwoMovies;
    (void)r.get_library_checked();
    r.body = R"({"id":2,"tmdbId":22,"title":"Two","hasFile":true,
                 "movieFile":{"path":"/data/library/Two/two.mkv"}})";
    REQUIRE(r.get_movie(2).has_value());
    REQUIRE(r.last_known_library()->size() == 2);
    CHECK((*r.last_known_library())[1].has_file);
    CHECK((*r.last_known_library())[1].file_container_path == "/data/library/Two/two.mkv");
}
