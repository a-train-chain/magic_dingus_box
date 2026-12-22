#pragma once

#include <string>

namespace media_browser::ui {

// What a grid already shows of the film picked from it. The film page falls
// back to this when neither TMDB nor Radarr answers.
struct KnownMovie {
    std::string title;
    std::string poster_url;  // the grid size: the one already on disk
    int year = 0;
    double rating = 0.0;
};

}  // namespace media_browser::ui
