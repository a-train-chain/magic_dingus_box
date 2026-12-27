// tests/video/test_position_probe.cpp — asking the pipeline where it is
// without ever waiting for the answer.
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include "video/position_probe.h"

using video::PositionProbe;
using Reading = PositionProbe::Reading;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

// A pipeline that answers only when told to, like one whose lock is held.
struct SlowPipeline {
    std::mutex m;
    std::condition_variable cv;
    bool open = true;
    std::atomic<int> asked{0};
    std::atomic<double> position{0.0};

    Reading answer() {
        const double at = position;
        ++asked;
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return open; });
        return {at, 100.0};
    }
    void hold() { std::lock_guard<std::mutex> lk(m); open = false; }
    void release() {
        { std::lock_guard<std::mutex> lk(m); open = true; }
        cv.notify_all();
    }
};

std::shared_ptr<void> target() { return std::make_shared<int>(1); }

std::optional<Reading> take_soon(PositionProbe& p, std::uint64_t epoch) {
    for (const auto end = Clock::now() + 2s; Clock::now() < end;) {
        if (auto r = p.take(epoch)) return r;
        std::this_thread::sleep_for(1ms);
    }
    return {};
}

}  // namespace

TEST_CASE("PositionProbe: a reading arrives, once", "[position_probe]") {
    SlowPipeline pipe;
    pipe.position = 12.5;
    PositionProbe probe([&](const std::shared_ptr<void>&) { return pipe.answer(); });
    CHECK_FALSE(probe.take(1));
    probe.request(target(), 1);
    const auto r = take_soon(probe, 1);
    REQUIRE(r);
    CHECK(r->position == 12.5);
    CHECK(r->duration == 100.0);
    CHECK_FALSE(probe.take(1));
}

TEST_CASE("PositionProbe: a held pipeline never holds the caller", "[position_probe]") {
    SlowPipeline pipe;
    PositionProbe probe([&](const std::shared_ptr<void>&) { return pipe.answer(); });
    pipe.hold();
    const auto start = Clock::now();
    for (int frame = 0; frame < 1000; ++frame) {
        probe.request(target(), 1);
        CHECK_FALSE(probe.take(1));
    }
    CHECK(Clock::now() - start < 500ms);
    // Asked once, not once per frame: nothing piles up behind the lock.
    std::this_thread::sleep_for(20ms);
    CHECK(pipe.asked == 1);
    pipe.release();
    CHECK(take_soon(probe, 1));
}

TEST_CASE("PositionProbe: an answer about the stream before is dropped", "[position_probe]") {
    SlowPipeline pipe;
    pipe.position = 900.0;
    PositionProbe probe([&](const std::shared_ptr<void>&) { return pipe.answer(); });
    pipe.hold();
    probe.request(target(), 1);
    while (pipe.asked == 0) std::this_thread::sleep_for(1ms);
    // A new film (or a seek) while the question is still out.
    pipe.position = 3.0;
    pipe.release();
    probe.wait_idle();
    CHECK_FALSE(probe.take(2));
    probe.request(target(), 2);
    const auto r = take_soon(probe, 2);
    REQUIRE(r);
    CHECK(r->position == 3.0);
}

TEST_CASE("PositionProbe: the pipeline is let go once answered", "[position_probe]") {
    SlowPipeline pipe;
    PositionProbe probe([&](const std::shared_ptr<void>&) { return pipe.answer(); });
    auto pipeline = target();
    probe.request(pipeline, 1);
    probe.wait_idle();
    CHECK(pipeline.use_count() == 1);
}
