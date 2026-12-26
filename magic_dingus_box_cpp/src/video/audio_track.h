#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace video {

struct AudioTrack {
    std::string language;  // the file's tag: "en", "eng", "es", ... or empty
    std::string title;
};

// The audio track a file should play: the first, unless that one is in
// another language and the file has English too.
//
// playbin plays the first track whatever it is, and a "Dual" copy puts the
// other language first, with the English track right behind it (2026-12). A
// film with only foreign tracks, or whose first track names no language, keeps
// its first track.
inline int audio_track_to_play(const std::vector<AudioTrack>& tracks) {
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    const auto english = [&](const AudioTrack& t) {
        const std::string l = lower(t.language);
        return l == "en" || l == "eng" || l == "english" || l.rfind("en-", 0) == 0;
    };
    if (tracks.empty() || english(tracks[0])) return 0;
    const std::string first = lower(tracks[0].language);
    if (first.empty() || first == "und" || first == "mul" || first == "zxx") return 0;
    for (std::size_t i = 1; i < tracks.size(); ++i) {
        const std::string title = lower(tracks[i].title);
        if (english(tracks[i]) && title.find("comment") == std::string::npos &&
            title.find("descri") == std::string::npos) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

}  // namespace video
