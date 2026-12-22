#!/usr/bin/env bats
load "$BATS_TEST_DIRNAME/../lib/helpers.bash"

# Found on the owner's TV on 2026-12-22. BrowseScreen had a filter-blind way
# to load a tab (load_category) and a filter-aware one, and the tab switch and
# the first visit used the blind one: the saved filter was ignored until a
# later refresh swapped the list. The screen is kiosk-only, so no Mac suite
# compiles it; this holds the one way in to the filter check.

SCREEN="$CPP_DIR/src/media_browser/ui/browse_screen.cpp"

body_of() { sed -n "/^void BrowseScreen::$1(/,/^}/p" "$SCREEN"; }

@test "loading a tab applies its saved filter before anything else" {
    first=$(body_of load_category | grep -vE '^\s*//|^void|^\s*$' | head -1)
    [[ "$first" == *"load_filtered_chart(cat)"*"return"* ]] || { echo "first statement: $first"; false; }
    # No second entry point to choose wrongly.
    run grep -c "reload_for_category" "$SCREEN"
    [ "$output" = 0 ]
}

@test "a filtered tab with no internet falls back to the saved list" {
    line=$(body_of apply_pending | grep -A1 '!pp.ok && movies_.empty()')
    [[ "$line" == *"show_saved_chart(category_)"* ]] || { echo "$line"; false; }
    [[ "$line" != *window_is_discover_* ]]
    body_of reload_filter_results | grep -q 'chart_failed_ = false'
}
