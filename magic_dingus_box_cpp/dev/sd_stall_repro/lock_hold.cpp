// Off-box reproduction of the 2026-12-26 freeze at the start of a film: an
// element's object lock is held for 1 s while the REAL GstPlayer plays. See
// README.md, "Held locks".
//
//   lock_hold <video> list              factory names in the playing pipeline
//   lock_hold <video> <factory name>    hold that element's lock
#include "video/gst_player.h"

#include <gst/app/gstappsink.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using clk = std::chrono::steady_clock;

namespace {
double since(clk::time_point t) { return std::chrono::duration<double>(clk::now() - t).count(); }

// The first element made by `factory` ("" collects every name into `names`).
GstElement* find(GstElement* pipeline, const std::string& factory, std::string* names) {
    GstElement* hit = nullptr;
    GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipeline));
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
        auto* element = GST_ELEMENT(g_value_get_object(&item));
        if (GstElementFactory* f = gst_element_get_factory(element)) {
            const std::string name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f));
            if (names) *names += name + "\n";
            if (!hit && name == factory) hit = GST_ELEMENT(gst_object_ref(element));
        }
        g_value_reset(&item);
    }
    gst_iterator_free(it);
    return hit;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string want = argv[2];
    gst_init(nullptr, nullptr);
    video::GstPlayer p;
    if (!p.initialize()) return 1;
    GstElement* fake = gst_element_factory_make("fakesink", "audio-sink");
    g_object_set(fake, "sync", TRUE, nullptr);
    g_object_set(p.get_pipeline(), "audio-sink", fake, nullptr);
    p.load_file(argv[1], 0.0);

    const auto start = clk::now();
    clk::time_point first{}, last = clk::now();
    bool playing = false, held = false;
    double worst = 0;
    std::thread holder;
    while (since(start) < 4.0) {  // the render loop
        if (held) worst = std::max(worst, since(last));
        last = clk::now();
        p.update_state();
        (void)p.get_position();
        if (p.frames_current()) {
            if (GstSample* s = gst_app_sink_try_pull_sample(GST_APP_SINK(p.get_appsink()), 0)) {
                gst_sample_unref(s);
                if (!playing) first = clk::now();
                playing = true;
            }
        }
        if (playing && !held && since(first) > 0.1) {
            std::string names;
            GstElement* element = find(p.get_pipeline(), want, &names);
            if (want == "list") {
                std::fputs(names.c_str(), stdout);
                std::fflush(stdout);
                std::_Exit(0);
            }
            if (!element) break;
            held = true;
            holder = std::thread([element] {
                GST_OBJECT_LOCK(element);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                GST_OBJECT_UNLOCK(element);
            });
            last = clk::now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    std::printf("%-20s %s, longest loop gap %4.0f ms\n", want.c_str(),
                !held ? "NOT HELD (not found, or no picture)" : worst < 0.25 ? "ok" : "loop-BLOCKED",
                worst * 1000);
    std::fflush(stdout);
    std::_Exit(!held || worst >= 0.25);
}
