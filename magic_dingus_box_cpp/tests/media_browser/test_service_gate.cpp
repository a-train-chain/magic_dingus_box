// Unit tests for wait_for_service — the "services ready" gate that holds a
// post-playback mutation until the *arr container a FullPause session stopped
// is answering again. Driven entirely through injected clock / sleep hooks,
// so a 90 s deadline runs in microseconds and never touches a socket.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <vector>

#include "media_browser/service_gate.h"

namespace mb = media_browser;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

// A fake clock the hooks share: sleep() and a slow ping both advance it.
struct FakeTime {
    Clock::time_point t{};
    std::vector<std::chrono::milliseconds> sleeps;
};

mb::ServiceGateHooks hooks_on(FakeTime& ft) {
    mb::ServiceGateHooks h;
    h.now = [&ft] { return ft.t; };
    h.sleep = [&ft](std::chrono::milliseconds d) {
        ft.sleeps.push_back(d);
        ft.t += d;
    };
    return h;
}

}  // namespace

TEST_CASE("service gate: an answering service is Ready at once, no sleep",
          "[service_gate]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    int pings = 0;
    h.ping = [&] { ++pings; return true; };
    CHECK(mb::wait_for_service(h) == mb::GateResult::Ready);
    CHECK(pings == 1);
    CHECK(ft.sleeps.empty());
}

TEST_CASE("service gate: polls until the restarted container answers",
          "[service_gate]") {
    // The FullPause shape: docker start returns long before Sonarr/Radarr
    // answer (20-40 s). The gate must keep polling, not give up on the
    // first refusal.
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    h.ping = [&] { return ft.t - start >= 30s; };
    mb::ServiceGateTiming timing;
    timing.poll_interval = 2s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::Ready);
    CHECK(ft.t - start >= 30s);
    CHECK(ft.t - start < 33s);  // answered within one poll interval
}

TEST_CASE("service gate: never answering times out at the deadline",
          "[service_gate]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    int pings = 0;
    h.ping = [&] { ++pings; return false; };
    mb::ServiceGateTiming timing;
    timing.deadline = 90s;
    timing.poll_interval = 2s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::TimedOut);
    // Bounded: it neither returns early nor overshoots by more than a slice.
    CHECK(ft.t - start >= 90s);
    CHECK(ft.t - start <= 90s + timing.slice);
    CHECK(pings >= 40);
}

TEST_CASE("service gate: a slow ping counts against the deadline",
          "[service_gate]") {
    // Each refused request can itself burn the 5 s curl timeout; the
    // deadline is wall-clock, not a poll count.
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    int pings = 0;
    h.ping = [&] { ++pings; ft.t += 5s; return false; };
    mb::ServiceGateTiming timing;
    timing.deadline = 20s;
    timing.poll_interval = 2s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::TimedOut);
    CHECK(pings <= 4);
    CHECK(ft.t - start <= 25s);
}

TEST_CASE("service gate: waits for the quiet-mode worker before pinging",
          "[service_gate]") {
    // A resume queued at leave() runs on the MovieQuietMode worker. A ping
    // that lands while the PAUSE is still executing could see the service
    // up a moment before docker stop takes it down — so the idle wait
    // comes first, in bounded slices.
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    std::vector<std::chrono::milliseconds> idle_waits;
    h.wait_quiet_idle = [&](std::chrono::milliseconds d) {
        idle_waits.push_back(d);
        ft.t += d;
        return ft.t - start >= 3s;  // worker goes idle after ~3 s
    };
    bool pinged_before_idle = false;
    h.ping = [&] {
        if (ft.t - start < 3s) pinged_before_idle = true;
        return true;
    };
    CHECK(mb::wait_for_service(h) == mb::GateResult::Ready);
    CHECK_FALSE(pinged_before_idle);
    REQUIRE_FALSE(idle_waits.empty());
    for (const auto d : idle_waits) CHECK(d <= 1s);  // sliced, cancellable
}

TEST_CASE("service gate: a quiet worker that never idles still times out",
          "[service_gate]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    h.wait_quiet_idle = [&](std::chrono::milliseconds d) {
        ft.t += d;
        return false;
    };
    bool pinged = false;
    h.ping = [&] { pinged = true; return true; };
    mb::ServiceGateTiming timing;
    timing.deadline = 10s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::TimedOut);
    CHECK_FALSE(pinged);
    CHECK(ft.t - start <= 11s);
}

TEST_CASE("service gate: cancellation wins promptly in every phase",
          "[service_gate]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    const auto start = ft.t;
    bool cancel = false;
    h.cancelled = [&] { return cancel; };

    SECTION("before anything runs") {
        cancel = true;
        h.ping = [] { return true; };
        CHECK(mb::wait_for_service(h) == mb::GateResult::Cancelled);
    }
    SECTION("while polling a refusing service") {
        h.ping = [&] {
            if (ft.t - start >= 6s) cancel = true;
            return false;
        };
        CHECK(mb::wait_for_service(h) == mb::GateResult::Cancelled);
        // Shutdown must not sit out the rest of a 2 s poll interval.
        CHECK(ft.t - start <= 6s + std::chrono::milliseconds(500));
    }
    SECTION("while waiting for the quiet worker") {
        h.wait_quiet_idle = [&](std::chrono::milliseconds d) {
            ft.t += d;
            if (ft.t - start >= 2s) cancel = true;
            return false;
        };
        h.ping = [] { return true; };
        CHECK(mb::wait_for_service(h) == mb::GateResult::Cancelled);
        CHECK(ft.t - start <= 3s);
    }
}

TEST_CASE("service gate: no ping hook is a programming error reported as TimedOut",
          "[service_gate]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    CHECK(mb::wait_for_service(h) == mb::GateResult::TimedOut);
    CHECK(ft.sleeps.empty());  // and it does not spin out the deadline
}

// ---- decide_deferred_batch: what the deferred quick-add worker does with
// its batch once the gate has answered. RC finding: a gate that idled out
// because the NEXT movie's FullPause stopped Radarr again dropped the batch
// with "Radarr didn't come back".

TEST_CASE("deferred batch: Ready with no movie session adds",
          "[service_gate][deferred]") {
    CHECK(mb::decide_deferred_batch(mb::GateResult::Ready, false, false) ==
          mb::DeferredBatchAction::Add);
    // A session that began AND ended during the gate is irrelevant once
    // Radarr answered.
    CHECK(mb::decide_deferred_batch(mb::GateResult::Ready, false, true) ==
          mb::DeferredBatchAction::Add);
}

TEST_CASE("deferred batch: an active FullPause keeps its worker regating without a leave callback",
          "[service_gate][deferred]") {
    CHECK(mb::decide_deferred_batch(mb::GateResult::TimedOut, true, true) ==
          mb::DeferredBatchAction::Regate);
    CHECK(mb::decide_deferred_batch(mb::GateResult::TimedOut, true, false) ==
          mb::DeferredBatchAction::Regate);
    // Radarr answered, but a FullPause is (about to be) stopping it.
    CHECK(mb::decide_deferred_batch(mb::GateResult::Ready, true, true) ==
          mb::DeferredBatchAction::Regate);
}

TEST_CASE("deferred batch: a session that came and went during the gate re-gates",
          "[service_gate][deferred]") {
    CHECK(mb::decide_deferred_batch(mb::GateResult::TimedOut, false, true) ==
          mb::DeferredBatchAction::Regate);
}

TEST_CASE("deferred batch: a genuine timeout drops; cancel abandons",
          "[service_gate][deferred]") {
    CHECK(mb::decide_deferred_batch(mb::GateResult::TimedOut, false, false) ==
          mb::DeferredBatchAction::Drop);
    CHECK(mb::decide_deferred_batch(mb::GateResult::Cancelled, false, false) ==
          mb::DeferredBatchAction::Abandon);
    CHECK(mb::decide_deferred_batch(mb::GateResult::Cancelled, true, true) ==
          mb::DeferredBatchAction::Abandon);
}

TEST_CASE("deferred gate survives a channel or game claim acquired during service startup", "[service_gate][deferred]") {
    FakeTime ft;
    auto h = hooks_on(ft);
    bool held = false;
    int pings = 0;
    h.paused = [&] { return held; };
    const auto start = ft.t;
    h.sleep = [&](std::chrono::milliseconds d) {
        ft.t += d;
        if (ft.t - start >= 20s) held = false;
    };
    bool first_ready = false;
    SECTION("claim while the service is still starting") {}
    SECTION("claim during a response that would otherwise be Ready") { first_ready = true; }
    int idle_waits = 0;
    h.wait_quiet_idle = [&](std::chrono::milliseconds) { ++idle_waits; return true; };
    h.ping = [&] {
        CHECK_FALSE(held);
        if (++pings == 1) { held = true; return first_ready; }
        return true;
    };
    mb::ServiceGateTiming timing; timing.deadline = 5s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::Ready);
    CHECK(pings == 2);
    CHECK(idle_waits == 2);  // resume settles again before polling restarts
    CHECK(ft.t - start >= 20s);
    CHECK(mb::decide_deferred_batch(mb::GateResult::TimedOut, true, false) == mb::DeferredBatchAction::Regate);
}

TEST_CASE("an ownership pause during a gate gives restart its own deadline after release", "[service_gate][deferred]") {
    FakeTime ft; auto h = hooks_on(ft);
    const auto start = ft.t;
    bool held = false;
    h.paused = [&] { return held; };
    h.ping = [&] { CHECK_FALSE(held); held = ft.t == start; return false; };
    h.sleep = [&](std::chrono::milliseconds d) { ft.t += d; if (ft.t - start >= 20s) held = false; };
    mb::ServiceGateTiming timing; timing.deadline = 5s;
    CHECK(mb::wait_for_service(h, timing) == mb::GateResult::TimedOut);
    CHECK(ft.t - start >= 25s);
    CHECK(ft.t - start <= 26s);
}

TEST_CASE("cancellation remains prompt while a later owner holds the deferred gate", "[service_gate][deferred]") {
    FakeTime ft; auto h = hooks_on(ft);
    const auto start = ft.t;
    bool held = false;
    int pings = 0;
    h.paused = [&] { return held; };
    h.ping = [&] { ++pings; held = true; return false; };
    h.cancelled = [&] { return ft.t - start >= 3s; };
    CHECK(mb::wait_for_service(h) == mb::GateResult::Cancelled);
    CHECK(ft.t - start <= 3250ms);
    CHECK(pings == 1);
}

// The batch runs while a film sits on a long pause; pressing play stops
// Radarr again under it. What was not added must survive to the next release.
TEST_CASE("a batch keeps what it had not added when the services are claimed again", "[service_gate][deferred]") {
    bool held = false;
    std::vector<int> tried;
    const auto left = mb::add_until_held(
        std::vector<int>{1, 2, 3}, [&] { return held; },
        [&](int id) { tried.push_back(id); held = id == 1; return true; });
    CHECK(tried == std::vector<int>{1});       // 1 landed, then play was pressed
    CHECK(left == std::vector<int>{2, 3});
}

TEST_CASE("an add the claim cut short is retried, not lost", "[service_gate][deferred]") {
    const auto left = mb::add_until_held(
        std::vector<int>{1, 2, 3}, [] { return false; },
        [](int id) { return id != 2; });        // 2 never got an answer
    CHECK(left == std::vector<int>{2, 3});
}

TEST_CASE("an undisturbed batch leaves nothing", "[service_gate][deferred]") {
    std::vector<int> tried;
    const auto left = mb::add_until_held(
        std::vector<int>{1, 2, 3}, [] { return false; },
        [&](int id) { tried.push_back(id); return true; });
    CHECK(left.empty());
    CHECK(tried == std::vector<int>{1, 2, 3});
}
