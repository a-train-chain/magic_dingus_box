#pragma once

// Asks the pipeline for its position and duration on a thread of its own.
//
// WHY: a GStreamer query walks the pipeline and takes the object lock of
// nearly every element on the way, and an element can hold its lock for a
// long time. On magicpi5 (2026-12-26) the render loop froze 0.8-2.0 s about
// half a second into a film, waiting for one. Holding each element's lock for
// 1 s off the box froze the loop for 1 s with 18 of 26 of them.
//
// So the render loop only leaves a question here and picks up the newest
// answer. While a lock is held the answer is late, the picture is not. One
// question is out at a time.
//
// An answer belongs to the epoch it was asked in: the owner starts a new one
// for every stream and every seek, so a late answer about the film before is
// dropped.
//
// No GStreamer here: the pipeline is an opaque reference the asker casts
// back, so this is unit-tested on the Mac (tests/video/test_position_probe.cpp).
//
// THREADING: request(), take() and wait_idle() belong to one owner thread.

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace video {

class PositionProbe {
public:
    struct Reading {
        std::optional<double> position;  // seconds; empty: the query failed
        std::optional<double> duration;
    };
    using Asker = std::function<Reading(const std::shared_ptr<void>& pipeline)>;

    explicit PositionProbe(Asker ask) : ask_(std::move(ask)) {}

    ~PositionProbe() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    PositionProbe(const PositionProbe&) = delete;
    PositionProbe& operator=(const PositionProbe&) = delete;

    // Ignored while the previous question is unanswered. Never waits.
    void request(std::shared_ptr<void> pipeline, std::uint64_t epoch) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pipeline_ || asking_ || !start_thread_locked()) return;
            pipeline_ = std::move(pipeline);
            asked_epoch_ = epoch;
        }
        cv_.notify_all();
    }

    // The newest answer not taken yet, if it was asked for in `epoch`.
    std::optional<Reading> take(std::uint64_t epoch) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!answer_) return {};
        auto out = std::move(answer_);
        answer_.reset();
        if (answer_epoch_ != epoch) return {};
        return out;
    }

    // Teardown and tests only: waits for the question that is out.
    void wait_idle() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] { return !pipeline_ && !asking_; });
    }

private:
    bool start_thread_locked() {
        if (thread_.joinable()) return true;
        try {
            thread_ = std::thread([this] { loop(); });
            return true;
        } catch (const std::system_error&) {
            return false;  // tried again next frame
        }
    }

    void loop() {
        std::unique_lock<std::mutex> lk(mu_);
        for (;;) {
            cv_.wait(lk, [this] { return stop_ || pipeline_; });
            if (stop_) break;
            auto pipeline = std::move(pipeline_);
            pipeline_.reset();
            asking_ = true;
            const std::uint64_t epoch = asked_epoch_;
            lk.unlock();
            const Reading reading = ask_(pipeline);  // may wait on an element
            pipeline.reset();
            lk.lock();
            answer_ = reading;
            answer_epoch_ = epoch;
            asking_ = false;
            cv_.notify_all();
        }
    }

    Asker ask_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<void> pipeline_;  // the question waiting to be asked
    std::uint64_t asked_epoch_ = 0;
    bool asking_ = false;
    std::optional<Reading> answer_;
    std::uint64_t answer_epoch_ = 0;
    bool stop_ = false;
    std::thread thread_;  // last: started after every field above exists
};

}  // namespace video
