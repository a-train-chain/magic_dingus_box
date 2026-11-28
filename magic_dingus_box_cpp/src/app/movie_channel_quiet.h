#pragma once
#include <optional>
namespace app {
// When a film holds the media stack quiet: claim as it starts playing, release
// once it has not been playing for the grace. main.cpp runs one for the movie
// channels (surfing past a film must not bounce the containers);
// PlaybackScreen runs one for Media Browser films, where "not playing" is
// paused or sitting on an end card.
class MovieChannelQuiet {
public:
    static constexpr double kReleaseGraceS = 120.0;
    // Long enough that an ordinary break never restarts the services under a
    // film (they take 20-40 s and the stop is paid again on play), short
    // enough that a film left paused overnight doesn't stop every download
    // until morning (hardware, 2026-12-21).
    static constexpr double kPausedFilmGraceS = 600.0;
    enum class Cmd { None, Claim, Release };
    explicit MovieChannelQuiet(double grace_s = kReleaseGraceS) : grace_s_(grace_s) {}
    Cmd tick(bool movie_playing, double now_s) {
        if (movie_playing) {
            stopped_at_.reset();
            if (!claimed_) { claimed_ = true; return Cmd::Claim; }
        } else if (claimed_) {
            if (!stopped_at_) stopped_at_ = now_s;
            if (now_s - *stopped_at_ >= grace_s_) {
                claimed_ = false; stopped_at_.reset(); return Cmd::Release;
            }
        }
        return Cmd::None;
    }
    // Movies needs the library services immediately, even during the surfing grace.
    bool release_for_movies() {
        const bool was_claimed = claimed_;
        claimed_ = false;
        stopped_at_.reset();
        return was_claimed;
    }
    bool claimed() const { return claimed_; }
    // The session is over; its owner releases the claim itself.
    void reset() { claimed_ = false; stopped_at_.reset(); }
private:
    double grace_s_;
    bool claimed_ = false;
    std::optional<double> stopped_at_;
};
}
