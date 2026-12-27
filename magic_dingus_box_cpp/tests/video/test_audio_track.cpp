#include <catch2/catch_test_macros.hpp>

#include "video/audio_track.h"

using video::audio_track_to_play;

TEST_CASE("audio track: English is played when a film has several languages", "[audio_track]") {
    // A "Dual" copy: the other language first and marked default.
    CHECK(audio_track_to_play({{"es", ""}, {"en", ""}}) == 1);
    CHECK(audio_track_to_play({{"spa", ""}, {"eng", ""}}) == 1);
    CHECK(audio_track_to_play({{"tr", ""}, {"fr", ""}, {"en-US", ""}}) == 2);
    CHECK(audio_track_to_play({{"SPA", ""}, {"English", ""}}) == 1);
}

TEST_CASE("audio track: the first one otherwise", "[audio_track]") {
    CHECK(audio_track_to_play({}) == 0);
    CHECK(audio_track_to_play({{"en", ""}, {"es", ""}}) == 0);
    CHECK(audio_track_to_play({{"en", ""}, {"en", "Commentary"}}) == 0);
    CHECK(audio_track_to_play({{"ko", ""}}) == 0);  // a Korean film
    CHECK(audio_track_to_play({{"ko", ""}, {"ja", ""}}) == 0);
    // A track that names no language may well be the English one.
    CHECK(audio_track_to_play({{"", ""}, {"en", "Commentary"}}) == 0);
    CHECK(audio_track_to_play({{"und", ""}, {"en", ""}}) == 0);
}

TEST_CASE("audio track: commentary is not the film", "[audio_track]") {
    CHECK(audio_track_to_play({{"es", ""}, {"en", "Director's Commentary"}, {"en", "5.1"}}) == 2);
    CHECK(audio_track_to_play({{"es", ""}, {"en", "Audio Description"}}) == 0);
}
