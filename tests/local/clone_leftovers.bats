#!/usr/bin/env bats
load "$BATS_TEST_DIRNAME/../lib/helpers.bash"

# What the 2026-12-22 rehearsal found by scanning the prepared card itself:
# Prowlarr's API key in a free block the zero fill never reached, and
# qBittorrent's logs (every download's name) still on it.

GI_DIR="$TESTS_REPO_ROOT/scripts/golden_image"
PREPARE="$GI_DIR/prepare_for_cloning.sh"

setup() {
    # shellcheck disable=SC1090
    source "$GI_DIR/clone_stash_lib.sh"
    T="$(mktemp -d "${BATS_TMPDIR:-/tmp}/mdb-left.XXXXXX")"
    MDB_EXT4_SYSFS="$T/ext4"
    mkdir -p "$MDB_EXT4_SYSFS/mmcblk0p2"
    R="$MDB_EXT4_SYSFS/mmcblk0p2/reserved_clusters"
    echo 4096 > "$R"
}
teardown() { rm -rf "$T"; }

line_of() { grep -nF -- "$1" "$2" | head -1 | cut -d: -f1; }

@test "hidden reserve: dropped for the fill, then put back" {
    mdb_hidden_reserve_drop /dev/mmcblk0p2 "$T/record"
    [ "$(cat "$R")" = 0 ]
    mdb_hidden_reserve_restore "$T/record"
    [ "$(cat "$R")" = 4096 ]
    [ ! -e "$T/record" ]
}

@test "hidden reserve: a run after a killed one keeps the original value" {
    mdb_hidden_reserve_drop /dev/mmcblk0p2 "$T/record"
    mdb_hidden_reserve_drop /dev/mmcblk0p2 "$T/record"
    mdb_hidden_reserve_restore "$T/record"
    [ "$(cat "$R")" = 4096 ]
}

@test "hidden reserve: a root that is not ext4 is reported, and restore is a no-op" {
    run mdb_hidden_reserve_drop /dev/sda1 "$T/record"
    [ "$status" -ne 0 ]
    [ ! -e "$T/record" ]
    run mdb_hidden_reserve_restore "$T/record"
    [ "$status" -eq 0 ]
}

@test "prepare drops it before the unbounded fill and always puts it back" {
    drop=$(line_of 'mdb_hidden_reserve_drop "$ROOT_DEV"' "$PREPARE")
    fill=$(line_of 'dd if=/dev/zero of="$ZERO_TAIL"' "$PREPARE")
    [ -n "$drop" ] && [ -n "$fill" ] && [ "$drop" -lt "$fill" ]
    sed -n '/unwind_zerofill() {/,/^    }/p' "$PREPARE" | grep -q mdb_hidden_reserve_restore
    # SIGKILL and power cuts skip that trap.
    grep -q 'mdb_hidden_reserve_restore "${BACKUP_DIR}/hidden_reserve"' "$GI_DIR/restore_after_cloning.sh"
}

@test "every qBittorrent file leaves the image, whichever folder it uses" {
    pat=$(sed -n 's/^    "\(\/opt\/magic_dingus_box\/services\/config\/qbittorrent[^"]*\)"$/\1/p' "$PREPARE")
    for f in qBittorrent/logs/qbittorrent.log.bak79 qBittorrent/BT_backup/ab12.torrent \
             qBittorrent/BT_backup/queue qBittorrent/data/BT_backup/ab12.fastresume \
             qBittorrent/qBittorrent.conf qBittorrent/qBittorrent-data.conf .cache/qBittorrent/x; do
        hit=0
        while IFS= read -r p; do
            # shellcheck disable=SC2053
            [[ "/opt/magic_dingus_box/services/config/qbittorrent/$f" == $p ]] && hit=1
        done <<< "$pat"
        [ "$hit" = 1 ] || { echo "ships: $f"; false; }
    done
    grep -qF "'/opt/magic_dingus_box/services/config/qbittorrent|*'" "$PREPARE"
}

# journald preallocates its files, so they hold old blocks nobody ever wrote.
@test "the journal leaves the card before the fill, and restore brings it back" {
    away=$(line_of 'journalctl --relinquish-var' "$PREPARE")
    gone=$(line_of 'rm -f /var/log/journal/*/*.journal*' "$PREPARE")
    fill=$(line_of 'dd if=/dev/zero of="$ZERO_FILE"' "$PREPARE")
    [ -n "$away" ] && [ -n "$gone" ] && [ "$away" -lt "$gone" ] && [ "$gone" -lt "$fill" ]
    grep -q '^journalctl --flush' "$GI_DIR/restore_after_cloning.sh"
}

@test "preallocated space inside a file is written out, content unchanged" {
    printf 'cache-bytes' > "$T/index"
    truncate -s 200000 "$T/index" 2>/dev/null || python3 -c "open('$T/index','r+b').truncate(200000)"
    before=$(cksum < "$T/index")
    mdb_write_out "$T/index" "$T/missing"
    [ "$(cksum < "$T/index")" = "$before" ]
}

# pisim.sh push keeps the app it replaced as build/magic_dingus_box_cpp.prev.
# On the owner's box that can be a build with the private station in it.
@test "the replaced app next to the current one is not shipped" {
    stop=$(line_of 'systemctl stop magic-dingus-box-cpp.service' "$PREPARE")
    gone=$(line_of 'rm -f "${CPP_DIR}/build/magic_dingus_box_cpp.prev"' "$PREPARE")
    fill=$(line_of 'dd if=/dev/zero of="$ZERO_FILE"' "$PREPARE")
    [ -n "$gone" ] && [ "$stop" -lt "$gone" ] && [ "$gone" -lt "$fill" ]
}

# A dry run writes no image. It refused on a Mac without room for one, which
# is exactly when a rehearsal is wanted: before the image drive is plugged in.
@test "a dry run does not need room for an image" {
    check=$(sed -n '/^FREE_GB=/,/^fi$/p' "$GI_DIR/clone_live_sd.sh" | tail -n +2)
    [[ "$check" == *exit* ]]
    for dry in 0 1; do
        run bash -c "RED= NC= OUTPUT_DIR=/x FREE_GB=5 EST_OUTPUT_GB=30 DRY_RUN=$dry; $check"$'\n'"echo went-on"
        if [ "$dry" = 1 ]; then [[ "$output" == *went-on* ]]; else [[ "$output" != *went-on* ]]; fi
    done
}
