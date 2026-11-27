#!/usr/bin/env bats

setup() {
    local script="$BATS_TEST_DIRNAME/../../magic_dingus_box_cpp/scripts/verify_box.sh"
    local definition
    definition=$(sed -n '/^hdmi_card_has_audio() {/,/^}/p' "$script")
    [ -n "$definition" ]
    eval "$definition"
    card="$BATS_TEST_TMPDIR/vc4hdmi0"
    mkdir "$card"
}

@test "driver ELD file takes precedence over the control" {
    printf 'sad_count 2\n' > "$card/eld#0"
    hdmi_card_has_audio "$card"
    printf 'sad_count 0\n' > "$card/eld#0"
    run hdmi_card_has_audio "$card"
    [ "$status" -eq 1 ]
}

@test "read the descriptor count from PCM ELD when procfs has no ELD file" {
    amixer() { printf '  : values=0x10,0x00,0x0c,0x00,0x68,%s,0x00\n' "$byte5"; }
    byte5=0x70
    hdmi_card_has_audio "$card"
    byte5=0x03
    run hdmi_card_has_audio "$card"
    [ "$status" -eq 1 ]
}

@test "a missing control is not counted as an audio-capable TV" {
    amixer() { return 1; }
    run hdmi_card_has_audio "$card"
    [ "$status" -eq 1 ]
}
