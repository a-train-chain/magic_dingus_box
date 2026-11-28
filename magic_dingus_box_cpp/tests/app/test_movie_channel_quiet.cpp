#include <catch2/catch_test_macros.hpp>
#include "app/movie_channel_quiet.h"

// A film left paused kept Radarr, Sonarr, Prowlarr and every download stopped
// for as long as it sat there: 14 h overnight, then 7 h the next day
// (hardware, 2026-12-21). PlaybackScreen runs the same claim/release rule as
// the channels, with a longer grace.
TEST_CASE("a film paused past the grace releases the services, and playing on reclaims them",
          "[movie_channel_quiet]") {
    app::MovieChannelQuiet q(app::MovieChannelQuiet::kPausedFilmGraceS);
    using Cmd = app::MovieChannelQuiet::Cmd;
    REQUIRE(app::MovieChannelQuiet::kPausedFilmGraceS == 600.0);
    CHECK(q.tick(true, 0) == Cmd::Claim);
    CHECK(q.tick(false, 100) == Cmd::None);      // paused
    CHECK(q.tick(false, 699.9) == Cmd::None);
    CHECK(q.claimed());
    CHECK(q.tick(false, 700) == Cmd::Release);   // ten minutes on
    CHECK(q.tick(false, 50000) == Cmd::None);    // once, however long it sits
    CHECK(q.tick(true, 50001) == Cmd::Claim);    // play pressed
    // The next pause gets its own full grace.
    CHECK(q.tick(false, 50002) == Cmd::None);
    CHECK(q.tick(false, 50601) == Cmd::None);
    CHECK(q.tick(false, 50602) == Cmd::Release);
}

TEST_CASE("short pauses never release, however many there are",
          "[movie_channel_quiet]") {
    app::MovieChannelQuiet q(app::MovieChannelQuiet::kPausedFilmGraceS);
    using Cmd = app::MovieChannelQuiet::Cmd;
    CHECK(q.tick(true, 0) == Cmd::Claim);
    for (int i = 1; i <= 5; ++i) {
        CHECK(q.tick(false, i * 1000.0) == Cmd::None);
        CHECK(q.tick(false, i * 1000.0 + 599) == Cmd::None);
        CHECK(q.tick(true, i * 1000.0 + 600) == Cmd::None);
    }
    CHECK(q.claimed());
}

TEST_CASE("leaving a film forgets its claim, so the next one claims afresh",
          "[movie_channel_quiet]") {
    app::MovieChannelQuiet q(app::MovieChannelQuiet::kPausedFilmGraceS);
    using Cmd = app::MovieChannelQuiet::Cmd;
    CHECK(q.tick(true, 0) == Cmd::Claim);
    CHECK(q.tick(false, 10) == Cmd::None);
    q.reset();
    CHECK_FALSE(q.claimed());
    CHECK(q.tick(false, 5000) == Cmd::None);     // no stale pause clock
    CHECK(q.tick(true, 5001) == Cmd::Claim);
    CHECK(q.tick(false, 5002) == Cmd::None);
    CHECK(q.tick(false, 5601) == Cmd::None);
}

TEST_CASE("movie-channel grace spans channel surfing and expires exactly at 120 seconds", "[movie_channel_quiet]") {
    app::MovieChannelQuiet q;
    using Cmd = app::MovieChannelQuiet::Cmd;
    CHECK(q.tick(false, 0) == Cmd::None);
    CHECK(q.tick(true, 1) == Cmd::Claim);
    CHECK(q.tick(false, 10) == Cmd::None);
    CHECK(q.tick(true, 40) == Cmd::None);
    CHECK(q.tick(false, 50) == Cmd::None);
    CHECK(q.tick(false, 169.999) == Cmd::None);
    CHECK(q.claimed());
    CHECK(q.tick(false, 170) == Cmd::Release);
    CHECK_FALSE(q.claimed());
    CHECK(q.tick(true, 171) == Cmd::Claim);
}

TEST_CASE("entering Movies releases an active or lingering channel claim immediately", "[movie_channel_quiet]") {
    app::MovieChannelQuiet q;
    using Cmd = app::MovieChannelQuiet::Cmd;
    CHECK_FALSE(q.release_for_movies());
    REQUIRE(q.tick(true, 1) == Cmd::Claim);
    CHECK(q.release_for_movies());
    CHECK_FALSE(q.claimed());
    REQUIRE(q.tick(true, 3) == Cmd::Claim);
    REQUIRE(q.tick(false, 4) == Cmd::None);
    CHECK(q.release_for_movies());
    CHECK(q.tick(false, 124) == Cmd::None);
    CHECK_FALSE(q.release_for_movies());
    CHECK(q.tick(true, 125) == Cmd::Claim);
}
