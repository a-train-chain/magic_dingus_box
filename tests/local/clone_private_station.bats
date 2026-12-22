#!/usr/bin/env bats
load "$BATS_TEST_DIRNAME/../lib/helpers.bash"

# Owner decision, 2026-12-22: boxes that are sold never carry the private
# station. It is not in main, so only a box running a local build has it, and
# the golden image is cloned from such a box.

setup() {
    T="$(mktemp -d "${BATS_TMPDIR:-/tmp}/mdb-station.XXXXXX")"
    CPP="$T/cpp"
    mkdir -p "$CPP/build/assets/bezels" "$CPP/assets/bezels" "$CPP/src/app"
    printf 'app without it\0' > "$CPP/build/magic_dingus_box_cpp"
    {
        printf 'set -euo pipefail\nlog() { printf "%%s\\n" "$*"; }\nCPP_DIR=%q\n' "$CPP"
        awk '
            /^# Preflight: refuse to clone the private station/ { emit=1 }
            emit { print }
            emit && /^log "Preflight: no private station"/ { exit }
        ' "$TESTS_REPO_ROOT/scripts/golden_image/prepare_for_cloning.sh"
    } > "$T/preflight.sh"
}

teardown() { rm -rf "$T"; }

@test "clone goes ahead on a box running main" {
    run bash "$T/preflight.sh"
    [ "$status" -eq 0 ]
    [[ "$output" == *"no private station"* ]]
}

@test "clone refuses each trace of the station, and leaves it alone" {
    for trace in assets/stations build/assets/stations src/app/private_station.h; do
        mkdir -p "$CPP/$trace"
        run bash "$T/preflight.sh"
        [ "$status" -eq 1 ] || { echo "accepted $trace"; false; }
        [[ "$output" == *"$CPP/$trace"* ]]
        [ -e "$CPP/$trace" ]
        rmdir "$CPP/$trace"
    done
}

@test "clone refuses an app built with the station after its files are gone" {
    # Syncing main without rebuilding leaves exactly this.
    printf 'x\0stations/one/atlas-v1.png\0y' > "$CPP/build/magic_dingus_box_cpp"
    run bash "$T/preflight.sh"
    [ "$status" -eq 1 ]
    [[ "$output" == *"rebuild"* ]]
}

@test "the refusal comes before anything on the box is changed" {
    f="$TESTS_REPO_ROOT/scripts/golden_image/prepare_for_cloning.sh"
    check=$(grep -n '^log "Preflight: no private station"' "$f" | cut -d: -f1)
    marker=$(grep -n '^cat > "$MARKER_PATH"' "$f" | cut -d: -f1)  # the first change
    [ -n "$check" ] && [ -n "$marker" ] && [ "$check" -lt "$marker" ]
}

@test "the station's per-board flags leave the image too" {
    for f in prepare_for_cloning prepare_golden_image; do
        line=$(grep -F 'magic-dingus-box/stations/*/{' "$TESTS_REPO_ROOT/scripts/golden_image/$f.sh")
        [[ "$line" == *unlocked* && "$line" == *'config"/stations/*/{off,unlocked}'* || "$line" == *'CONFIG_DIR}"/stations/*/{off,unlocked}'* ]] || { echo "$f: $line"; false; }
    done
}
