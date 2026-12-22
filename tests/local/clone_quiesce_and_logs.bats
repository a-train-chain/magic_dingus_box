#!/usr/bin/env bats
load "$BATS_TEST_DIRNAME/../lib/helpers.bash"

# Found on the owner's Pi 5 on 2026-12-22, reading prepare_for_cloning.sh
# against the live box before a rehearsal.

GI_DIR="$TESTS_REPO_ROOT/scripts/golden_image"

setup() { T="$(mktemp -d "${BATS_TMPDIR:-/tmp}/mdb-quiesce.XXXXXX")"; }
teardown() { rm -rf "$T"; }

# spdlog puts the number BEFORE the extension: magic_dingus_box.1.log. The
# old `magic_dingus_box.log*` matched only the current file, so two 5 MB logs
# full of the owner's searches and titles would have shipped.
LOGS=(magic_dingus_box.log magic_dingus_box.1.log magic_dingus_box.2.log magic_dingus_box.3.log)

@test "every rotated kiosk log is taken off the image" {
    pat=$(sed -n 's/^    "\/opt\/magic_dingus_box\/config\/\(magic_dingus_box[^"]*\)"$/\1/p' "$GI_DIR/prepare_for_cloning.sh")
    [ -n "$pat" ]
    for f in "${LOGS[@]}"; do
        # shellcheck disable=SC2053
        [[ "$f" == $pat ]] || { echo "ships: $f (pattern $pat)"; false; }
    done
    # And the leak check asserts the outcome.
    grep -qF "'/opt/magic_dingus_box/config|${pat}'" "$GI_DIR/prepare_for_cloning.sh"
}

@test "the destructive prep removes every rotated kiosk log" {
    for f in "${LOGS[@]}" settings.json; do echo x > "$T/$f"; done
    {
        printf 'set -euo pipefail\nRED= NC=\nCONFIG_DIR=%q\n' "$T"
        sed -n '/^# App log/,/^# RetroArch launcher log$/p' "$GI_DIR/prepare_golden_image.sh"
    } > "$T/step.sh"
    run bash "$T/step.sh"
    [ "$status" -eq 0 ]
    [ "$(cd "$T" && ls -- *.log *.json)" = "settings.json" ]
}

@test "every repeating timer is stopped for the clone and started again after" {
    timers=$(sed -n 's/^REPEATING_TIMERS=(\(.*\))$/\1/p' "$CPP_DIR/scripts/verify_box.sh")
    [ -n "$timers" ]
    stops=$(sed -n '/^CLONE_QUIESCE_UNITS=(/,/^)/p' "$GI_DIR/prepare_for_cloning.sh")
    starts=$(sed -n '/^for _u in gluetun-cascade-restart/,/; do$/p' "$GI_DIR/restore_after_cloning.sh")
    for t in $timers; do
        [[ "$stops" == *"$t"* ]] || { echo "keeps running during the clone: $t"; false; }
        [[ "$starts" == *"$t"* ]] || { echo "not started again: $t"; false; }
    done
}

# prepare releases the swap (clone_swap_cleanup.py); restore turns it back on.
restore_swap() {
    mkdir -p "$T/bin"
    cat > "$T/bin/systemctl" <<'EOF'
#!/bin/bash
case "$1" in
    show) if grep -qxF "${@: -1}" "$T/masked"; then echo masked
          elif grep -qxF "${@: -1}" "$T/loaded"; then echo loaded; else echo not-found; fi ;;
    unmask) [ "$2" = --runtime ] && : > "$T/masked" ;;
    is-active) grep -qxF "${@: -1}" "$T/active" ;;
    start) echo "$2" >> "$T/started"; [ ! -e "$T/start-fails" ] ;;
esac
EOF
    chmod +x "$T/bin/systemctl"
    touch "$T/started" "$T/active" "$T/loaded" "$T/masked"
    {
        printf 'set -euo pipefail\nlog() { printf "%%s\\n" "$*"; }\n'
        sed -n '/^# Step 2b: Swap/,/^# Step 3: Restart services/p' "$GI_DIR/restore_after_cloning.sh"
    } > "$T/step.sh"
    grep -q systemctl "$T/step.sh"
    T="$T" PATH="$T/bin:$PATH" run bash "$T/step.sh"
}

@test "restore turns the released swap back on, before the services" {
    printf '%s\n' dev-zram0.swap rpi-zram-writeback.timer | tee "$T/loaded" > "$T/masked"
    restore_swap
    [ "$status" -eq 0 ]
    [ "$(tr '\n' ' ' < "$T/started")" = "dev-zram0.swap rpi-zram-writeback.timer " ]
}

@test "restore leaves running swap, and a box without it, alone" {
    printf '%s\n' dev-zram0.swap rpi-zram-writeback.timer | tee "$T/loaded" > "$T/active"
    restore_swap
    [ "$status" -eq 0 ] && [ ! -s "$T/started" ]
    : > "$T/loaded"; : > "$T/active"
    restore_swap
    [ "$status" -eq 0 ] && [ ! -s "$T/started" ]
}

@test "swap that will not start is reported and never stops the restore" {
    echo dev-zram0.swap > "$T/loaded"; touch "$T/start-fails"
    restore_swap
    [ "$status" -eq 0 ]
    [[ "$output" == *"WARN"*"dev-zram0.swap"* ]]
}
