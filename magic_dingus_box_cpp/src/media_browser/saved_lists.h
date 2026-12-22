#pragma once

// The last good answer from each service, kept so the Movies screens have
// something to show when that service doesn't answer: Radarr and Sonarr are
// stopped for every FullPause film and gone while the VPN is down, and TMDB
// needs the internet. Raw response bodies, so the clients' own parsers read
// them back (RadarrClient::last_known_library and its siblings). They are read
// back ONCE, at startup; from then on each client keeps its newest answer
// parsed in a LastKnownList, which is what the screens read.
//
// A saved list is never an ANSWER: get_library_checked() still reports a
// failure as a failure, and callers decide what an old list may be used for.
//
// FILES: one per key, `<watch database>.saved-<key>.json`. The name is
// deliberate: every updater, deploy, clone and first-boot script already
// keeps or wipes `media_browser.db*`, and the library is as private as the
// watch history.
//
// THREADING: get() and save() from any thread, and neither touches the disk.
// Writes run on one worker (a saturated SD card can hold one for seconds).
// load() reads every file and belongs to startup, before the render loop.

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "utils/latest_wins_worker.h"

namespace media_browser {

class SavedLists {
public:
    static constexpr const char* kMovies = "movies";    // Radarr's library
    static constexpr const char* kShows = "shows";      // Sonarr's library
    static constexpr const char* kPopularMovies = "popular-movies";
    static constexpr const char* kTopRatedMovies = "top-rated-movies";
    static constexpr const char* kPopularShows = "popular-shows";
    static constexpr const char* kTopRatedShows = "top-rated-shows";
    static constexpr std::array<const char*, 6> kAllKeys{
        kMovies, kShows, kPopularMovies, kTopRatedMovies, kPopularShows,
        kTopRatedShows};

    // They stay in memory; a body past this is ignored (a 1.5 GB Pi 4B).
    static constexpr std::size_t kMaxBytes = 8u * 1024 * 1024;

    using Sink = std::function<bool(const std::string& path, const std::string& body)>;

    // path_prefix + key + ".json". Default sink: tmp file, fsync, rename.
    explicit SavedLists(std::string path_prefix, Sink sink = nullptr);
    SavedLists(const SavedLists&) = delete;
    SavedLists& operator=(const SavedLists&) = delete;

    void load();
    std::string get(const std::string& key) const;  // "" = nothing saved
    // No-op when unchanged or oversized.
    void save(const std::string& key, std::string body);
    // Remove the object with this "id" from a saved JSON array: the owner
    // removed a title, and the next full list may be a while.
    void drop_entry(const std::string& key, int id);

    // Shutdown before main's _exit: bounded even with a stuck card.
    bool flush_until(std::chrono::steady_clock::time_point deadline) {
        return worker_.flush_until(deadline);
    }
    void flush_for_tests() { worker_.flush(); }

private:
    std::string path_for(const std::string& key) const;
    bool write_dirty();  // worker

    std::string prefix_;
    Sink sink_;
    mutable std::mutex mu_;
    std::map<std::string, std::string> bodies_;  // guarded by mu_
    std::set<std::string> dirty_;                // guarded by mu_
    utils::LatestWinsWorker worker_;             // last: joins first
};

// A service's newest list, shared by every screen. One copy, replaced whole, so
// reading it on the render thread is a pointer copy. Any thread.
template <class Entry>
class LastKnownList {
public:
    using List = std::vector<Entry>;
    using Ptr = std::shared_ptr<const List>;

    Ptr get() const {
        std::lock_guard<std::mutex> lk(mu_);
        return list_;  // never null
    }
    void set(List list) {
        auto next = std::make_shared<const List>(std::move(list));
        std::lock_guard<std::mutex> lk(mu_);
        list_ = std::move(next);
    }
    // Copy, change, replace. `change` returns false to leave the list alone.
    template <class Change>
    void edit(Change&& change) {
        std::lock_guard<std::mutex> lk(mu_);
        List next = *list_;
        if (change(next)) list_ = std::make_shared<const List>(std::move(next));
    }

private:
    mutable std::mutex mu_;
    Ptr list_ = std::make_shared<const List>();
};

// "[]", whitespace aside. An empty library is a real answer; anything else
// that parses to no entries (an error page, an error object) is not.
bool is_empty_json_array(const std::string& body);

}  // namespace media_browser
