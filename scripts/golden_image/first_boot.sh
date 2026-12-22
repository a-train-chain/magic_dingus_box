#!/usr/bin/env bash
# shellcheck disable=SC2317,SC2329  # file-wide: run_step calls every step_<name> (and through it the helpers) by computed name, and the handlers run from traps (SC2329 is ShellCheck 0.11's name for it, SC2317 0.10's)
set -euo pipefail

#
# Magic Dingus Box - First Boot Setup
#
# Runs ONCE on each newly cloned Pi at first boot. Handles:
#   - SSH host key regeneration
#   - Root filesystem expansion to fill SD card
#   - Unique device identity generation
#   - Required directory creation
#   - Ownership/permission fixup
#   - Wiping every class of per-unit state the image inherited from the
#     source box (credentials, pairings, saves, logs)
#   - Self-disabling so it never runs again
#
# Every item is its own STEP: a failing step never stops the ones after it,
# a completed step is recorded and never repeated, and a step that keeps
# failing is retried on a bounded number of boots. See "Step engine" below.
#
# This script is enabled by prepare_golden_image.sh and triggered by
# magic-first-boot.service (oneshot, before the kiosk app starts).
#
# Must run as root (systemd runs it as root by default).
#

# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------
INSTALL_DIR="/opt/magic_dingus_box"
CPP_DIR="${INSTALL_DIR}/magic_dingus_box_cpp"
DATA_DIR="${CPP_DIR}/data"
CONFIG_DIR="${INSTALL_DIR}/config"
MAGIC_USER="magic"
MAGIC_HOME="/home/${MAGIC_USER}"
MACHINE_ID_FILE="/etc/machine-id"
# journald's persistent + volatile roots; each holds one <machine-id>/ dir.
JOURNAL_ROOTS=(/var/log/journal /run/log/journal)
PROC_ROOT="/proc"
# build/data/ carries a SECOND copy of most per-unit state (populated when the
# C++ tests run on the box). Defined here, not inside a step: every step runs
# in its own subshell, so a variable one step sets never reaches the next.
BUILD_DATA_DIR="${CPP_DIR}/build/data"
NM_DIR="/etc/NetworkManager/system-connections"
# Where the record of completed steps lives ("Step engine" below).
FB_STATE_ROOT="/var/lib/magic-dingus-box/first_boot"
FB_BOARD_SERIAL_FILE="/proc/device-tree/serial-number"

# ---------------------------------------------------------------------------
# Logging helper - stdout + syslog + a FILE that survives
# ---------------------------------------------------------------------------
# The file matters. When this script died at Step 2 on the first real
# golden-image boot test, `journalctl -u magic-first-boot.service` and
# `journalctl -t magic-first-boot` were BOTH empty -- so the single most
# important script on a new unit failed with no diagnosable trace, and
# finding the cause meant re-running it by hand under `bash -x`.
#
# Step 6c-2 wipes the journal on purpose (the unit's own history starts at
# first boot), which makes journald the wrong place to keep the record of
# what first boot did. This log is written before that wipe and is not
# touched by it.
FIRST_BOOT_LOG="/var/log/magic-first-boot.log"
mkdir -p "$(dirname "$FIRST_BOOT_LOG")" 2>/dev/null || true

log() {
    # In a subshell, guarded: stdout is journald's stream, and Step 1b
    # restarts journald. If that stream ever broke, a bare echo would take
    # SIGPIPE and silently kill the whole run at its next log line.
    ( echo "$1" ) 2>/dev/null || true
    logger -t "magic-first-boot" "$1" 2>/dev/null || true
    printf '%s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$1" >> "$FIRST_BOOT_LOG" 2>/dev/null || true
}

# Say WHERE it died, not just that it did. set -euo pipefail aborts on the
# first failing command, and without this the operator gets an exit code and
# nothing else. This trap covers the preamble only (the code above the step
# list); each step reports its own failure through run_step.
first_boot_failed() {
    local rc=$? line=${1:-?}
    log "=== FAILED at line ${line} (exit ${rc}): ${BASH_COMMAND}"
    log "=== A partial first boot leaves SOURCE-BOX state on this unit:"
    log "===   identity, saves, pairing and credentials may NOT be wiped."
    log "=== Full log: ${FIRST_BOOT_LOG}"
    log "=== Re-run by hand once fixed:"
    log "===   sudo bash /opt/magic_dingus_box/scripts/golden_image/first_boot.sh"
}
trap 'first_boot_failed "$LINENO"' ERR

log "=== Magic Dingus Box first-boot setup starting ==="
log "=== $(date -u +%Y-%m-%dT%H:%M:%SZ) on $(cat /proc/device-tree/model 2>/dev/null | tr -d '\0')"

# ---------------------------------------------------------------------------
# Source-box guard. prepare_for_cloning.sh enables this service on the
# SOURCE box so the image carries it enabled. If the source reboots before
# restore_after_cloning.sh disables it again (Mac slept mid-dd, trap never
# ran, power cycle), this script would wipe the source's saves, pairings and
# service config, and Step 6d would delete cloning_backup/ — the only copy of
# what restore needs. Same card as prepare recorded => this is the source.
# ---------------------------------------------------------------------------
# Hardware serial (CID) of the SD card the root filesystem lives on.
# prepare_for_cloning.sh records it; first_boot.sh compares against it so
# a SOURCE box that reboots mid-clone is never mistaken for a fresh clone
# (the marker alone cannot tell them apart — the image carries it too).
# Prints nothing for non-SD roots (USB/NVMe expose no CID).
root_card_cid() {
    local src disk
    src="$(findmnt -no SOURCE / 2>/dev/null)" || return 0
    disk="$(lsblk -no PKNAME "$src" 2>/dev/null | head -1)" || return 0
    [[ -n "$disk" ]] && cat "/sys/block/${disk}/device/cid" 2>/dev/null || true
}
CLONE_BACKUP_DIR="/var/lib/magic-dingus-box/cloning_backup"
if [[ -f "${CLONE_BACKUP_DIR}/in_progress" && -s "${CLONE_BACKUP_DIR}/source_card_cid" ]]; then
    THIS_CID="$(root_card_cid)"
    if [[ -n "$THIS_CID" && "$THIS_CID" == "$(cat "${CLONE_BACKUP_DIR}/source_card_cid")" ]]; then
        log "=== This is the SOURCE card (a clone was in progress when it rebooted)."
        log "=== NOT running first-boot. Run: sudo bash /opt/magic_dingus_box/scripts/golden_image/restore_after_cloning.sh"
        systemctl disable magic-first-boot.service 2>/dev/null || true
        exit 0
    fi
fi

# >>> step engine
# ---------------------------------------------------------------------------
# Step engine: one step's failure never stops another, and nothing runs twice
# ---------------------------------------------------------------------------
# This script used to be one linear run under `set -e`: the first failing
# command anywhere ended it, and nothing below that line ran. On the first
# golden image (2026-08-04) `parted -s` exited 1 in Step 2, so no unit
# regenerated its identity, wiped the source box's saves, pairings or Wi-Fi
# password, re-locked the Media Browser or disabled this service — and it
# died at the same line on every boot after. Guarding that one command fixed
# that one command; the wipes at the bottom still depended on every line
# above them never failing.
#
# Each step is now a function (step_<name>, below) run by run_step:
#
#   - ISOLATED. A step runs in its own subshell. Whatever happens in it — a
#     failing command, an unset variable, a killed process — the next step
#     still runs. The price: a variable one step sets is invisible to the
#     others, so anything shared lives with the paths at the top of the file.
#   - FAIL-FAST INSIDE. The subshell runs under `set -e`, so a step still
#     stops at its first failing command instead of ploughing on past a
#     failed prerequisite. bash silently IGNORES `set -e` in everything
#     called from an `if`, `||` or `&&` — so run_step is only ever called as
#     a plain statement (never `run_step x || ...`), this level runs with
#     `set +e` and reads the subshell's status, and run_step proves errexit
#     is live before every step.
#   - RECORDED. A step that returns 0 leaves <state>/<name>.done and is never
#     run again. Without that, isolation would be worse than the bug: one
#     permanently failing harmless step (the partition expand on an odd card)
#     would keep this service enabled, and every boot would re-run the WIPES —
#     destroying the customer's own saves, pairings and Wi-Fi each time.
#   - BOUNDED. An attempt is counted BEFORE the step starts, so a step that
#     hangs the boot or loses power counts too. After FB_MAX_ATTEMPTS boots a
#     step is abandoned, loudly. That bound covers the wipes on purpose: a
#     wipe that finally succeeded months later would delete months of the
#     customer's own data.
#   - The service disables itself once no step can run again: every step done
#     (the "complete" line), or every unfinished one abandoned — the unit is
#     then flagged for good (verify_box.sh FAILs it from the record below).
#
# The record lives in FB_STATE_ROOT/<board serial>/ — outside the install
# tree (an OTA's rsync --delete never sees it) and not under cloning_backup/
# (Step 6d empties that). An image must never carry it: a clone that
# inherited "every step done" would skip every wipe and call itself complete.
# prepare_for_cloning.sh and prepare_golden_image.sh delete FB_STATE_ROOT when
# they enable this service, and the board serial in the path (burned into the
# SoC — no dd copies it) means a record that rode along anyway is not even
# looked at on another board.
#   steps               every step name, in run order (verify_box.sh reads it)
#   <name>.done         the step completed; never run again
#   <name>.attempt.<n>  the step was started on its n-th boot
# The markers are EMPTY files: creating one needs no free data block. A step's
# NAME is its key in the record: rename one and it runs again on any unit
# that is still mid-retry.
FB_MAX_ATTEMPTS=3
FB_STATE_DIR=""
FB_STATE_OK=1       # 0 = the record cannot be written -> this is the only run
FB_OK_NOW=""        # steps that completed in THIS run

# This board's hardware serial — the name of its state directory.
# verify_box.sh carries the same function; first_boot_steps.bats keeps the
# two identical.
fb_board_id() {
    local id
    id="$(tr -cd '0-9A-Za-z' 2>/dev/null < "$FB_BOARD_SERIAL_FILE" || true)"
    printf '%s\n' "${id:-unknown}"
}

# Completed — recorded on an earlier boot, or finished in this run (which is
# all there is to go on when the record cannot be written).
fb_done() {   # NAME
    [[ -e "${FB_STATE_DIR}/$1.done" || " ${FB_OK_NOW} " == *" $1 "* ]]
}

fb_attempts() {   # NAME -> how many boots have started this step
    local n=0 f
    for f in "${FB_STATE_DIR}/$1".attempt.*; do
        if [[ -e "$f" ]]; then n=$((n + 1)); fi
    done
    printf '%s\n' "$n"
}

# Create an (empty) marker. Only a .done marker is pushed to the card with
# fsync: it must be durable before the kiosk starts and the customer creates
# anything a repeated wipe would destroy. (On ext4 that commit also carries
# the step's own unlinks, which were journalled before it.) A lost attempt
# marker only costs one extra try.
fb_mark() {   # MARKER-NAME
    local f="${FB_STATE_DIR}/$1"
    touch "$f" 2>/dev/null
    [[ -e "$f" ]] || return 1
    case "$1" in
        *.done) sync "$f" "$FB_STATE_DIR" 2>/dev/null || true ;;
    esac
    return 0
}

# No durable record => no second run. A completed wipe that cannot be
# recorded would run again on the next boot and take the customer's data
# with it, so fb_finish disables the service whatever this run achieved.
fb_state_broken() {   # WHY
    [[ "$FB_STATE_OK" -eq 1 ]] || return 0
    FB_STATE_OK=0
    log "=== FAILED to record first-boot progress: $1"
    log "===   Without that record a finished wipe could run AGAIN on a later boot"
    log "===   and delete the customer's own data, so this is the ONLY first-boot"
    log "===   run: the service is disabled at the end, whatever the outcome."
}

fb_state_init() {
    local entry
    FB_STATE_DIR="${FB_STATE_ROOT}/$(fb_board_id)"
    if ! mkdir -p "$FB_STATE_DIR" 2>/dev/null; then
        fb_state_broken "cannot create ${FB_STATE_DIR}"
        return 0
    fi
    # Written whole or not at all: verify_box.sh trusts every line of it.
    if { for entry in "${FB_STEP_TABLE[@]}"; do printf '%s\n' "${entry%%:*}"; done; } \
            > "${FB_STATE_DIR}/steps.tmp" 2>/dev/null \
       && mv -f "${FB_STATE_DIR}/steps.tmp" "${FB_STATE_DIR}/steps" 2>/dev/null; then
        sync "${FB_STATE_DIR}/steps" "$FB_STATE_DIR" 2>/dev/null || true
    else
        fb_state_broken "cannot write ${FB_STATE_DIR}/steps"
    fi
    log "=== Step record: ${FB_STATE_DIR} (a step is tried on at most ${FB_MAX_ATTEMPTS} boots)"
}

# May this unfinished step still run on a later boot? Not once its attempts
# are spent, and not when the step it needs can never complete either.
fb_retriable() {   # NAME [NEEDS]
    [[ "$FB_STATE_OK" -eq 1 ]] || return 1
    [[ "$(fb_attempts "$1")" -lt "$FB_MAX_ATTEMPTS" ]] || return 1
    [[ -z "${2:-}" ]] && return 0
    fb_done "$2" && return 0
    [[ "$(fb_attempts "$2")" -lt "$FB_MAX_ATTEMPTS" ]]
}

# ERR trap of a step's subshell: name the step and the failing line. With
# errtrace the trap is inherited by nested subshells ($(...), pipeline
# elements) too; only the step's own level reports, so one failure is one line.
fb_step_err() {   # EXIT-STATUS LINE COMMAND
    local nl=$'\n' cmd="$3"
    [[ "$BASH_SUBSHELL" -eq "$FB_STEP_DEPTH" ]] || return 0
    cmd="${cmd//$nl/ }"
    log "=== FAILED step ${FB_STEP_NAME} at line ${2} (exit ${1}): ${cmd:0:200}"
}

# Run one step. ALWAYS call this as a plain statement — see FAIL-FAST above.
run_step() {   # NAME[:NEEDS]
    local name="${1%%:*}" needs="" attempts rc live

    [[ "$1" == *:* ]] && needs="${1#*:}"

    if fb_done "$name"; then
        log "[skip] ${name}: completed on an earlier boot — not repeated"
        return 0
    fi
    if [[ -n "$needs" ]] && ! fb_done "$needs"; then
        log "[wait] ${name}: needs '${needs}', which has not completed — not run"
        return 0
    fi
    attempts="$(fb_attempts "$name")"
    if [[ "$attempts" -ge "$FB_MAX_ATTEMPTS" ]]; then
        log "[gave up] ${name}: failed or was interrupted on ${attempts} boots — not tried again"
        return 0
    fi
    attempts=$((attempts + 1))
    fb_mark "${name}.attempt.${attempts}" \
        || fb_state_broken "cannot record attempt ${attempts} of step ${name}"

    # Is errexit live here? In a context where bash ignores it, this subshell
    # runs on past `false` and exits 0.
    ( set -e; false; exit 0 ) 2>/dev/null
    live=$?
    if [[ "$live" -eq 0 ]]; then
        log "=== FAILED: the step engine is running where bash ignores 'set -e'"
        log "===   (the step runner was called from an if / || / &&). Step ${name} will"
        log "===   NOT stop at its first error. This is a bug in first_boot.sh."
    fi

    (
        set -eEuo pipefail
        FB_STEP_NAME="$name"
        FB_STEP_DEPTH="$BASH_SUBSHELL"
        trap 'fb_step_err "$?" "$LINENO" "$BASH_COMMAND"' ERR
        "step_${name}"
    )
    rc=$?

    if [[ "$rc" -eq 0 ]]; then
        FB_OK_NOW="${FB_OK_NOW} ${name}"
        fb_mark "${name}.done" \
            || fb_state_broken "cannot record that step ${name} completed"
    else
        log "=== FAILED step ${name} (exit ${rc}, attempt ${attempts} of ${FB_MAX_ATTEMPTS}) — the remaining steps still run"
    fi
    return 0
}

# Decide what this run amounted to, disable the service when nothing can run
# again, and exit.
fb_finish() {
    local entry name needs rc incomplete="" retry="" gave_up=""

    for entry in "${FB_STEP_TABLE[@]}"; do
        name="${entry%%:*}"
        needs=""
        [[ "$entry" == *:* ]] && needs="${entry#*:}"
        if fb_done "$name"; then
            continue
        fi
        incomplete="${incomplete} ${name}"
        if fb_retriable "$name" "$needs"; then
            retry="${retry} ${name}"
        else
            gave_up="${gave_up} ${name}"
        fi
    done

    if [[ -z "$incomplete" ]]; then
        if [[ -z "$FB_OK_NOW" ]]; then
            # Someone running this by hand to "reset" a finished unit must
            # not be left thinking the wipes ran.
            log "=== Every step was already recorded complete — NOTHING was run."
            log "===   To run first boot from scratch (it WIPES this unit's saves, pairings"
            log "===   and Wi-Fi): sudo rm -rf ${FB_STATE_DIR}  and run this script again."
        fi
        # -------------------------------------------------------------------
        # Step 7: Disable this service (run once only)
        # -------------------------------------------------------------------
        log "[7/7] Disabling first-boot service..."
        systemctl disable magic-first-boot.service
        rc=$?
        if [[ "$rc" -ne 0 ]]; then
            # Every step is recorded, so the next boot repeats nothing: it
            # skips them all and only tries this again.
            log "=== FAILED to disable magic-first-boot.service (exit ${rc}) — it will run again"
            log "===   next boot, repeat no step, and retry only this."
            exit 1
        fi
        log "[7/7] magic-first-boot.service disabled (will not run again)"
        log "=== Magic Dingus Box first-boot setup complete ==="
        exit 0
    fi

    log "=== FAILED: first-boot setup INCOMPLETE — steps not completed:${incomplete}"
    log "=== A partial first boot can leave SOURCE-BOX state on this unit:"
    log "===   identity, saves, pairing and credentials may NOT be wiped."
    log "===   verify_box.sh FAILs this unit until every step is recorded complete."
    log "=== Full log: ${FIRST_BOOT_LOG}"
    if [[ -n "$retry" ]]; then
        log "=== Retrying on the next boot:${retry}"
        log "===   (steps already completed are not repeated)"
        if [[ -n "$gave_up" ]]; then
            log "=== Given up on:${gave_up}"
        fi
        exit 1
    fi
    log "=== GIVING UP on:${gave_up} — first boot will not run again by itself."
    systemctl disable magic-first-boot.service \
        || log "=== WARNING: could not disable magic-first-boot.service"
    if [[ "$FB_STATE_OK" -eq 1 ]]; then
        log "=== Once the cause is fixed, retry by hand (completed steps are skipped):"
        log "===   sudo rm -f ${FB_STATE_DIR}/*.attempt.*"
        log "===   sudo bash /opt/magic_dingus_box/scripts/golden_image/first_boot.sh"
    else
        log "=== This run could not be recorded, so a re-run by hand repeats EVERY"
        log "===   step, wipes included. Only do that before the unit holds anything"
        log "===   worth keeping:"
        log "===   sudo bash /opt/magic_dingus_box/scripts/golden_image/first_boot.sh"
    fi
    exit 1
}
# <<< step engine

# ---------------------------------------------------------------------------
# The steps
# ---------------------------------------------------------------------------
# One step_<name> function each, in the order they run (the list itself is at
# the bottom of the file). Their bodies are deliberately NOT indented: they
# are the lines of the old linear script, unmoved, so the change that
# isolated them stays reviewable line by line. Helper functions a step calls
# sit beside it at top level, never inside it.

# ---------------------------------------------------------------------------
# Step 1: Regenerate SSH host keys
# ---------------------------------------------------------------------------
step_ssh_host_keys() {
log "[1/7] Regenerating SSH host keys..."

# UNCONDITIONAL rotation. This block used to skip when keys already existed,
# which made it DEAD CODE: a raw `dd` clone always carries the source's
# /etc/ssh/ssh_host_* , and prepare_for_cloning.sh deliberately leaves them in
# place (the operator's live SSH session to the source box needs them valid
# until restore_after_cloning.sh runs). So the "else" branch never once
# executed on a real clone, and every unit shipped with byte-identical SSH
# host PRIVATE keys.
#
# Why that matters: the shared material is the private key, sitting on an SD
# card in the customer's hands. Anyone who buys one unit extracts it and can
# then impersonate or MITM the SSH service of every other unit ever shipped.
# Trust-on-first-use offers no protection, because the presented key genuinely
# matches. The old "trusted LAN" justification was a bench assumption and does
# not survive contact with a shipping product.
#
# Removing first, rather than relying on ssh-keygen -A (which only fills in
# MISSING types), guarantees rotation of the types that are already present.
rm -f /etc/ssh/ssh_host_*
ssh-keygen -A
log "[1/7] SSH host keys rotated (fresh per-unit identity)"

# Restart sshd so the daemon uses the freshly generated host keys. SSH can
# already be failed (sshd -t ran while keys were absent), so is-active alone
# misses exactly the new-card case. Preserve intentionally disabled services.
# Queue without waiting: this unit is Before=ssh.service, so a synchronous
# start/restart would deadlock waiting for first boot itself to finish.
for SSH_UNIT in ssh.service sshd.service; do
    if systemctl is-enabled "$SSH_UNIT" &>/dev/null \
        || systemctl is-active "$SSH_UNIT" &>/dev/null; then
        systemctl reset-failed "$SSH_UNIT" 2>/dev/null || true
        systemctl --no-block restart "$SSH_UNIT"
        log "[1/7] $SSH_UNIT queued to start with fresh host keys after first boot"
        break
    fi
done
}

# ---------------------------------------------------------------------------
# Step 1b: Regenerate /etc/machine-id
# ---------------------------------------------------------------------------
# Nothing in the repo referenced machine-id before this, so every cloned unit
# carried the source Pi's. systemd derives the DHCP DUID from it by default,
# so two Magic Dingus Boxes on the same LAN present the same DUID and fight
# over one lease — one box intermittently loses its address. To a customer
# that looks like the kiosk randomly dropping off the network and the phone
# remote losing pairing, with nothing in any log to explain it.
#
# Done here rather than in prepare_for_cloning.sh so the SOURCE box keeps its
# identity: truncating it there would change the source's DHCP identity too.
# Deliberately placed BEFORE the filesystem expand and everything after
# it, so a duplicate machine-id cannot survive even one DHCP exchange that
# a later step might trigger. (The expand itself grows the partition ONLINE
# with growpart/resize2fs and never reboots.)
step_machine_id() {
log "[1b/7] Regenerating machine-id..."
rm -f /etc/machine-id /var/lib/dbus/machine-id
systemd-machine-id-setup >/dev/null 2>&1 || true
# Debian symlinks the dbus copy at /var/lib/dbus/machine-id; recreate it so
# dbus and systemd agree rather than drifting to two different ids.
# Guarded: an absent /var/lib/dbus would otherwise abort the whole script
# HERE, under set -e, before a single credential wipe has run.
mkdir -p /var/lib/dbus 2>/dev/null || true
ln -sf /etc/machine-id /var/lib/dbus/machine-id 2>/dev/null \
    || log "[1b/7] WARNING: could not link /var/lib/dbus/machine-id — dbus may drift"
log "[1b/7] machine-id regenerated: $(cut -c1-8 /etc/machine-id 2>/dev/null)..."
restart_journald_for_machine_id
}

# journald names its directory after the machine-id it read AT STARTUP
# (/var/log/journal/<id>/) and never re-reads it, while journalctl only reads
# the directory of the CURRENT id. Left alone, journald spends the whole
# first boot writing under the image's id and every `journalctl -b` says "No
# journal files were found": verify_box WARNs no platform line / mode
# unknown / canvas canary not logged, and Box health and the diagnostics
# bundle show an empty journal on day one (seen on a v1.10.0 Pi 4B,
# 2026-10-26). Only a restart moves it — `journalctl --flush` and `--rotate`
# keep writing the old directory (measured on Trixie's systemd 257). The
# restart is safe from here: journald keeps every service's stdout stream in
# its fd store across a restart, this script's own included.
# The abandoned old-id directory is removed by Step 6c-2.
restart_journald_for_machine_id() {
    local id root
    id="$(tr -d '[:space:]' < "$MACHINE_ID_FILE" 2>/dev/null || true)"
    if [[ ! "$id" =~ ^[0-9a-f]{32}$ ]]; then
        log "[1b/7] WARNING: no valid machine-id — journald left as it is"
        return 0
    fi
    if ! systemctl restart systemd-journald.service 2>/dev/null; then
        log "[1b/7] WARNING: could not restart journald — journalctl stays empty until the next reboot"
        return 0
    fi
    for root in "${JOURNAL_ROOTS[@]}"; do
        if [[ -d "${root}/${id}" ]]; then
            log "[1b/7] journald now writing under the new machine-id"
            return 0
        fi
    done
    log "[1b/7] WARNING: journald restarted but no journal directory for the new machine-id yet"
}

# ---------------------------------------------------------------------------
# Step 1c: Revoke the source box's VPN identity — EARLY, and never fatal
# ---------------------------------------------------------------------------
# Two VPN clients on one WireGuard private key knock each other off the
# tunnel. Every unit boots holding the SOURCE box's key two ways:
#   - services/.env (WIREGUARD_PRIVATE_KEY). Step 6 wipes it too, but Step 6
#     is far down this script: on the 2026-08-04 image first boot died at
#     Step 2, the wipe never ran, magic-dingus-services (ConditionPathExists=
#     .env) brought the stack up, and every such unit dialled ProtonVPN on
#     the source's key from then on.
#   - Docker's own container state. config.v2.json embeds each container's
#     environment, gluetun is `restart: unless-stopped`, and dockerd starts
#     such a container by itself whenever dockerd starts — .env or no .env.
#
# So both go here, before the riskiest step, as the first thing after the
# identity regeneration. Wrapped so a failure cannot abort first boot (every
# later wipe matters as much) — but it is logged loudly, and verify_box.sh
# FAILs a unit still holding the key (source_secret_fingerprints).
SOURCE_SECRETS_LIB="$(dirname "${BASH_SOURCE[0]}")/source_secrets_lib.sh"

revoke_source_vpn_identity() {
    local rc=0 env_file="${INSTALL_DIR}/services/.env"
    if [[ -e "$env_file" ]]; then
        if rm -f "$env_file"; then
            log "[1c/7] Wiped services/.env (source box's WireGuard key, API keys, qBit password)"
        else
            log "[1c/7] ERROR: could not remove ${env_file}"
            rc=1
        fi
    fi
    if [[ -f "$SOURCE_SECRETS_LIB" ]]; then
        # shellcheck source=source_secrets_lib.sh
        source "$SOURCE_SECRETS_LIB" || return 1
        mdb_purge_inherited_containers "$MDB_SOURCE_FP_FILE" || rc=1
    else
        log "[1c/7] ERROR: ${SOURCE_SECRETS_LIB} missing — inherited Docker containers NOT checked"
        rc=1
    fi
    return "$rc"
}
step_vpn_identity() {
log "[1c/7] Revoking the source box's VPN identity (services/.env + inherited containers)..."
if revoke_source_vpn_identity; then
    log "[1c/7] Source VPN identity revoked"
else
    log "[1c/7] WARNING: =============================================================="
    log "[1c/7] WARNING: could NOT fully remove the source box's VPN identity (above)."
    log "[1c/7] WARNING: This unit may still dial ProtonVPN on the SOURCE box's WireGuard"
    log "[1c/7] WARNING: key, knocking both boxes off the tunnel. Remove the stack's"
    log "[1c/7] WARNING: containers (docker rm -f \$(docker ps -aq --filter name=mdb_))"
    log "[1c/7] WARNING: and confirm with verify_box.sh. Continuing first boot."
    log "[1c/7] WARNING: =============================================================="
fi
}

# ---------------------------------------------------------------------------
# Step 2: Expand root filesystem to fill SD card
# ---------------------------------------------------------------------------
step_expand_rootfs() {
log "[2/7] Expanding root filesystem..."

# Wait for udev to settle before querying block devices. Guarded: settle
# returns non-zero on its own timeout, and under set -e an unguarded call
# here aborts the script BEFORE every identity and credential wipe — the
# "defective product" outcome the rest of this step was rewritten to
# prevent. A settle timeout only means the device queries below might race;
# they have their own fallbacks.
udevadm settle 2>/dev/null || true

ROOT_PART=$(findmnt -n -o SOURCE /)
ROOT_DISK_NAME=$(lsblk -no pkname "$ROOT_PART" 2>/dev/null || true)

if [[ -z "$ROOT_DISK_NAME" ]]; then
    log "[2/7] WARNING: Could not determine parent disk for ${ROOT_PART}, skipping expansion"
else
    ROOT_DISK="/dev/${ROOT_DISK_NAME}"

    if [[ ! -b "$ROOT_DISK" ]]; then
        log "[2/7] WARNING: ${ROOT_DISK} is not a block device, skipping expansion"
    else
        PART_NUM=$(echo "$ROOT_PART" | grep -o '[0-9]*$')

        # Check if there is unallocated space after the root partition
        # Use parted to get the partition end and disk size in bytes.
        #
        # The `|| echo "0"` at the end of each pipeline is DEAD CODE kept only
        # for shape: a pipeline's status is awk's, and awk exits 0 even when
        # nothing matched — so a failed parse yields EMPTY, not "0". Empty
        # then flowed into $((DISK_END - PART_END)) as zero, GAP came out 0,
        # and the script logged "already fills the SD card" on a card that
        # was never expanded — the same class as the original parted -s bug,
        # and again only a larger-than-source card ever exercises it. The
        # explicit numeric validation below is what actually routes a failed
        # parse into the expand-anyway branch (growpart's NOCHANGE exit makes
        # running it on an already-full card safe).
        PART_END=$(parted -s "$ROOT_DISK" unit B print 2>/dev/null | awk "/^ ${PART_NUM} /{gsub(/B/,\"\"); print \$3}" || echo "0")
        DISK_END=$(parted -s "$ROOT_DISK" unit B print 2>/dev/null | grep "Disk ${ROOT_DISK}" | awk '{gsub(/B/,""); print $3}' || echo "0")
        [[ "$PART_END" =~ ^[0-9]+$ ]] || PART_END="0"
        [[ "$DISK_END" =~ ^[0-9]+$ ]] || DISK_END="0"

        # If we couldn't parse parted output, just run the expansion (safe to re-run)
        if [[ "$PART_END" == "0" || "$DISK_END" == "0" ]]; then
            NEEDS_EXPAND=true
        else
            # Skip if partition end is within 100MB of disk end
            THRESHOLD=$((100 * 1024 * 1024))
            GAP=$((DISK_END - PART_END))
            if [[ "$GAP" -lt "$THRESHOLD" ]]; then
                NEEDS_EXPAND=false
            else
                NEEDS_EXPAND=true
            fi
        fi

        if [[ "$NEEDS_EXPAND" == false ]]; then
            log "[2/7] Filesystem already fills the SD card, skipping expansion"
        else
            log "[2/7] Expanding partition ${PART_NUM} on ${ROOT_DISK}..."
            # `parted -s` PROMPTS when the partition is mounted --
            #   "Partition /dev/mmcblk0p2 is being used. Are you sure...?"
            # -- and in script mode answers NO and exits 1. Under set -e that
            # killed first_boot.sh right here, so NOTHING after Step 2 ever
            # ran: no device identity, no hostname, no saves wipe, no pairing
            # wipe, no Media Browser re-lock, no Wi-Fi wipe, and not the
            # Step 7 self-disable either.
            #
            # It hid because expansion only triggers when the card has more
            # than 100 MB of unused tail. The SOURCE card never does, so first
            # boot looked fine on every box that had already been through it.
            # The first customer-shaped test -- a fresh card 128 MB larger
            # than the source -- failed instantly (2026-08-04).
            #
            # growpart exists for exactly this: online growth of a mounted
            # root partition. parted with ---pretend-input-tty is the
            # fallback, which lets the "Yes" actually be answered.
            # growpart's exit codes matter: 0 = grown, 2 = NOCHANGE (already
            # fills the disk — expected whenever the gap measurement above
            # fell back to expand-anyway), anything else = real error. A real
            # growpart error falls through to the parted path rather than
            # giving up: the old `elif command -v growpart` shape meant a
            # growpart that existed-and-failed never tried parted at all.
            expand_ok=0
            already_full=0
            if command -v growpart >/dev/null 2>&1; then
                _grc=0
                growpart "$ROOT_DISK" "$PART_NUM" || _grc=$?
                if [[ "$_grc" -eq 0 ]]; then
                    expand_ok=1
                elif [[ "$_grc" -eq 2 ]]; then
                    already_full=1
                    log "[2/7] growpart: partition already fills the card (NOCHANGE)"
                else
                    log "[2/7] WARNING: growpart failed on ${ROOT_DISK} ${PART_NUM} (rc=${_grc}) — trying parted"
                fi
            fi
            if [[ "$expand_ok" -eq 0 && "$already_full" -eq 0 ]]; then
                if printf 'Yes\n' | parted ---pretend-input-tty "$ROOT_DISK" \
                         resizepart "$PART_NUM" 100%; then
                    expand_ok=1
                else
                    log "[2/7] WARNING: parted resizepart failed on ${ROOT_DISK}"
                fi
            fi

            if [[ "$expand_ok" -eq 1 || "$already_full" -eq 1 ]]; then
                # Notify kernel of the updated partition table
                partprobe "$ROOT_DISK" 2>/dev/null || true
                udevadm settle 2>/dev/null || true

                # resize2fs also runs on the NOCHANGE path: the partition may
                # already be full-size while the FILESYSTEM inside it is not
                # (a crashed earlier boot that grew one but not the other).
                # It is a fast no-op when nothing needs doing.
                log "[2/7] Resizing filesystem on ${ROOT_PART}..."
                if resize2fs "$ROOT_PART"; then
                    log "[2/7] Filesystem expanded successfully"
                else
                    log "[2/7] WARNING: resize2fs failed — unit keeps its current size"
                fi
            else
                # NOT fatal, deliberately. A unit that wastes the unused tail
                # of its card is a minor annoyance; a unit that skips the
                # identity and credential wipes because a partition tool
                # refused is a defective product. Boot continues.
                log "[2/7] WARNING: partition NOT expanded — continuing anyway."
                log "         The unit works but does not use the whole card."
                log "         Fix later: sudo growpart ${ROOT_DISK} ${PART_NUM} && sudo resize2fs ${ROOT_PART}"
            fi
        fi
    fi
fi
}

# ---------------------------------------------------------------------------
# Step 3: Generate unique device identity
# ---------------------------------------------------------------------------
step_device_identity() {
log "[3/7] Generating unique device identity..."

DEVICE_INFO_PATH="${DATA_DIR}/device_info.json"

if [[ -f "$DEVICE_INFO_PATH" ]]; then
    log "[3/7] device_info.json already exists, skipping"
else
    DEVICE_UUID=$(cat /proc/sys/kernel/random/uuid)
    CREATED_AT=$(date +%s)

    # ORDER IS THE CONTRACT HERE: the hostname work happens FIRST, and
    # device_info.json — the file this whole block gates on — is written
    # LAST. It used to be the other way around, which made the block
    # non-idempotent in the worst possible direction: hostnamectl failing
    # once (systemd-hostnamed/dbus not up yet, this early in boot) aborted
    # the run AFTER the gate file existed, so every retry boot skipped the
    # block, the unit permanently kept the source box's hostname, collided
    # with it on mDNS/DHCP, and phone pairing silently broke. Writing the
    # gate record last means a failed attempt reruns in full on the next
    # boot.
    #
    # Set unique hostname derived from device UUID (e.g., magicpi-a3f2).
    # /etc/hostname is written DIRECTLY — a plain file write that cannot
    # depend on dbus being ready; hostnamectl below is only the live-runtime
    # nicety and is best-effort.
    SHORT_ID=$(echo "$DEVICE_UUID" | cut -c1-4)
    NEW_HOSTNAME="magicpi-${SHORT_ID}"
    printf '%s\n' "$NEW_HOSTNAME" > /etc/hostname

    # /etc/hosts has a `127.0.1.1 <old hostname>` line that systemd's
    # nss-files lookup uses to map the local hostname back to a
    # loopback address. We just changed the hostname in /etc/hostname,
    # but if /etc/hosts still says `127.0.1.1 magicpi`, every `sudo`
    # invocation prints
    #   sudo: unable to resolve host magicpi-XXXX: Temporary failure
    # and gets a small but visible delay while the resolver gives up.
    # Cosmetic in isolation but accumulates across boot scripts and
    # operator commands. Update /etc/hosts to match the new hostname.
    #
    # Use `sed -i` with a permissive pattern (any token after 127.0.1.1)
    # so this works regardless of what hostname the source had baked
    # in (`magicpi`, `magicpi-XXXX` from a re-clone, etc.). Append a
    # fallback line if the file doesn't have a 127.0.1.1 entry at all.
    if grep -qE '^127\.0\.1\.1\s+' /etc/hosts; then
        sed -i -E "s/^(127\.0\.1\.1)\s+.*$/\1 ${NEW_HOSTNAME} ${NEW_HOSTNAME}/" \
            /etc/hosts
        log "[3/7] Updated /etc/hosts: 127.0.1.1 → ${NEW_HOSTNAME}"
    else
        echo "127.0.1.1 ${NEW_HOSTNAME} ${NEW_HOSTNAME}" >> /etc/hosts
        log "[3/7] Appended 127.0.1.1 → ${NEW_HOSTNAME} to /etc/hosts (no prior entry)"
    fi

    # Live-runtime hostname, best-effort: /etc/hostname above is what makes
    # the change durable; this makes it take effect without a reboot. Either
    # tool may be unavailable this early — that must not abort the run.
    hostnamectl set-hostname "$NEW_HOSTNAME" 2>/dev/null \
        || hostname "$NEW_HOSTNAME" 2>/dev/null \
        || log "[3/7] WARNING: runtime hostname not applied (takes effect on reboot)"

    # avahi-daemon reads the hostname once at startup and keeps advertising
    # it. Without a restart it keeps announcing the SOURCE box's name
    # (magicpi.local / magicpi-XXXX.local) until the next reboot, colliding
    # with the source on mDNS and making `<new-hostname>.local` unresolvable
    # during the very first session — when the operator is most likely to
    # try the Content Manager. try-restart: no-op if avahi is not running.
    systemctl try-restart avahi-daemon.service 2>/dev/null \
        || log "[3/7] WARNING: avahi-daemon restart failed (mDNS name updates on reboot)"

    # The gate record, LAST. DATA_DIR may not exist yet on a minimal image
    # (Step 4 normally creates it, but that runs after this): an unguarded
    # redirect into a missing directory would abort the whole script before
    # any wipe.
    mkdir -p "$DATA_DIR"
    cat > "$DEVICE_INFO_PATH" <<DEVEOF
{
    "device_id": "${DEVICE_UUID}",
    "device_name": "Magic Dingus Box",
    "created_at": ${CREATED_AT}
}
DEVEOF

    chown "${MAGIC_USER}:${MAGIC_USER}" "$DEVICE_INFO_PATH"

    log "[3/7] Device identity created: ${DEVICE_UUID} (hostname: ${NEW_HOSTNAME})"
fi
}

# ---------------------------------------------------------------------------
# Step 4: Create required directories
# ---------------------------------------------------------------------------
# Steps 4 and 5 are ONE step (data_dirs): the chowns of Step 5 need the
# directories of Step 4, so a failed mkdir must stop before them.
step_data_dirs() {
log "[4/7] Creating required directories..."

mkdir -p "${DATA_DIR}/saves"
mkdir -p "${DATA_DIR}/states"
mkdir -p "${DATA_DIR}/media"
mkdir -p "${CONFIG_DIR}"

log "[4/7] Directories verified: saves, states, media, config"

# ---------------------------------------------------------------------------
# Step 5: Fix permissions
# ---------------------------------------------------------------------------
log "[5/7] Fixing file ownership..."

# Only fix ownership on directories/files that first-boot created or modified.
# The golden image already has correct ownership on ROMs, cores, binary, etc.
# A full recursive chown would take 30-120s on a ROM-laden 2GB Pi.
chown "${MAGIC_USER}:${MAGIC_USER}" "${DATA_DIR}/saves" "${DATA_DIR}/states" "${DATA_DIR}/media"
chown "${MAGIC_USER}:${MAGIC_USER}" "${CONFIG_DIR}"
if [[ -f "${DATA_DIR}/device_info.json" ]]; then
    chown "${MAGIC_USER}:${MAGIC_USER}" "${DATA_DIR}/device_info.json"
fi
log "[5/7] Set ownership on first-boot created directories and files"
}

# ---------------------------------------------------------------------------
# Step 6: Wipe Media Browser per-Pi state (cloned-image only)
# ---------------------------------------------------------------------------
# When a cloned SD is booted on a new Pi for the first time, the
# image still carries the source Pi's Media Browser state:
#   - services/.env has source's WG private key + auto-generated API
#     keys + qBit admin password
#   - services/config/radarr/* has source's library DB + API key
#   - services/config/prowlarr/* has source's API key + indexer
#     sync history
#   - services/config/qbittorrent/* has fastresume + cookies
#   - services/config/gluetun/* has VPN runtime state
#
# Sharing any of those across Pis is a problem (multi-device WG
# collision with ProtonVPN, identical API keys leaking auth, library
# state confusion). Wipe them here. The operator restores fresh per-Pi
# state via the Content Manager UI on the cloned Pi (drops in a new
# WireGuard config; setup_services.sh rebuilds everything else from
# the codified fixtures in scripts/data/).
#
# Note: first_boot.sh self-disables in Step 7, so this only ever runs
# once per cloned Pi. The source Pi's restore_after_cloning.sh disabled
# the unit before we ever got here, so this code path doesn't fire on
# the source Pi.
step_wipe_media_browser() {
log "[6/7] Cleaning Media Browser per-Pi state..."

SERVICES_DIR="${INSTALL_DIR}/services"
if [[ -d "$SERVICES_DIR" ]]; then
    # Stop the Docker stack if it auto-started. On a fresh-cloned Pi,
    # gluetun would have failed to come up (no WG creds in .env that
    # we're about to delete anyway), but other containers may have
    # entered a healthy-ish state. Compose down cleanly.
    #
    # ONLY when dockerd is already up. docker.socket socket-activates
    # docker.service on the first client call, and docker.service is
    # After=network-online.target — so on a unit that has no Wi-Fi yet
    # (every unit, the first time a customer powers it on) this one
    # `docker compose down` sat waiting on NetworkManager-wait-online's
    # timeout, holding up first boot and, through our Before= ordering,
    # the kiosk itself. Skipping is safe: prepare_for_cloning.sh already
    # ran `compose down` on the source (the image carries no containers),
    # and magic-dingus-services.service is ConditionPathExists=.env, which
    # this step deletes below — so nothing brings the stack up afterwards.
    # `is-active` is false for "activating" too, which is exactly the
    # stall case.
    if [[ -f "$SERVICES_DIR/docker-compose.yml" ]] && command -v docker &>/dev/null \
       && systemctl is-active --quiet docker.service; then
        if [[ -f "$CPP_DIR/scripts/vpn_recoveryctl.py" ]]; then
            python3 "$CPP_DIR/scripts/vpn_recoveryctl.py" --base "$INSTALL_DIR" provision
            python3 "$CPP_DIR/scripts/vpn_recoveryctl.py" --base "$INSTALL_DIR" lifecycle stop || return 1
        else
        (cd "$SERVICES_DIR" && docker compose down 2>&1 | sed 's/^/    /' || true)
        fi
        log "[6/7] Stopped Docker stack (was inherited from source image)"
    elif [[ -f "$SERVICES_DIR/docker-compose.yml" ]]; then
        log "[6/7] docker.service not active — skipping compose down (image carries no running stack)"
    fi

    # Remove the .env (WG creds + API keys + qBit password)
    if [[ -f "$SERVICES_DIR/.env" ]]; then
        rm -f "$SERVICES_DIR/.env"
        log "[6/7] Wiped services/.env"
    fi

    # Wipe per-service config dirs. Each service will regenerate
    # fresh state on next start. Setup_services.sh re-creates the
    # full configuration from fixtures.
    #
    # `find -mindepth 1 -delete` is fully recursive (-delete implies -depth, so
    # non-empty subdirectories go too). That is deliberate and load-bearing: it
    # means this wipe needs no per-file list and already covers the *arr apps'
    # Backups/ zips, their logs/ trees and logs.db, none of which are named
    # anywhere in this script. Verified against the live box — 207 entries for
    # radarr, 573 for prowlarr, 17 for sonarr, Backups and logs included.
    #
    # What it does NOT cover is the .img.gz. This runs on the CLONE, at its
    # first boot; the artifact sits on a laptop or a shared drive from the
    # moment dd finishes until someone flashes and boots it, and anyone reading
    # a flashed card before that first boot keeps everything. That is why
    # prepare_for_cloning.sh Step 2c carries its own SECRET_PATHS list covering
    # the same Backups/ and logs/ paths: this loop protects the running unit,
    # Step 2c protects the image. Neither one makes the other redundant.
    wipe_count=0
    for svc in radarr prowlarr qbittorrent gluetun flaresolverr sonarr; do
        if [[ -d "$SERVICES_DIR/config/$svc" ]]; then
            file_count=$(find "$SERVICES_DIR/config/$svc" -mindepth 1 2>/dev/null | wc -l)
            if [[ $file_count -gt 0 ]]; then
                find "$SERVICES_DIR/config/$svc" -mindepth 1 -delete 2>/dev/null || true
                log "[6/7] Wiped services/config/$svc/ (${file_count} entries)"
                ((wipe_count++)) || true
            fi
        fi
    done
    log "[6/7] Media Browser per-Pi state cleaned (${wipe_count} dirs)"
else
    log "[6/7] services/ not present; nothing to clean (Pi without Media Browser)"
fi
}

# Reset media_browser_unlocked in settings.json. The kiosk has a built-in
# "secret sequence" that gates the entire Media Browser feature visibility
# (BTN1+BTN3 chord → BTN2 × 3 → rotary click). When the source Pi was
# being used to build the golden image, that flag was likely flipped to
# true and persisted. Cloned Pis would inherit "unlocked" state and show
# the Media Browser chip — defeating the "users won't know the feature
# exists" UX intent. Reset the flag here so cloned Pis start locked.
# playback.last_channel (Channel Guide) is cleared the same way: it names a
# playlist of the source box's library.
step_reset_settings() {
SETTINGS_PATH="${INSTALL_DIR}/config/settings.json"
if [[ -f "$SETTINGS_PATH" ]] && command -v python3 &>/dev/null; then
    python3 -c "
import json, sys
try:
    with open('$SETTINGS_PATH') as f:
        s = json.load(f)
    pb = s.get('playback', {})
    changed = False
    if pb.get('media_browser_unlocked', False):
        pb['media_browser_unlocked'] = False
        changed = True
        print('reset media_browser_unlocked → false')
    else:
        print('media_browser_unlocked already false (or absent)')
    # Channel Guide: the source box's last-tuned channel is a playlist
    # identity of ITS library. A new box starts on channel 01 instead.
    if pb.get('last_channel', ''):
        pb['last_channel'] = ''
        changed = True
        print('reset last_channel → empty')
    if changed:
        s['playback'] = pb
        with open('$SETTINGS_PATH', 'w') as f:
            json.dump(s, f, indent=2)
except Exception as e:
    print(f'could not reset: {e}', file=sys.stderr)
" 2>&1 | sed 's/^/    /' || true
    log "[6/7] Reset media_browser_unlocked flag (cloned Pi starts locked)"
fi

# Reset the source operator's personal Media Browser browse-filter state to
# factory defaults. These keys record what the OPERATOR was browsing —
# Movies-vs-TV mode, library sort/filter, and the per-mode discover filters
# (decade / genre / language / rating / runtime / sort for popular and
# top-rated, movie and TV variants). A customer's fresh box should not open
# to someone else's 2020s-decade filter. The settings loader is
# absent-tolerant by contract (settings_persistence.cpp: "Every key is
# absent-tolerant"), so DELETING the keys is the reset — the kiosk fills in
# defaults on next load and rewrites the file.
#
# Deliberately NOT touched: display.mode (Modern TV is the shipped standard),
# every *_intensity key and mb_playback_show_frame (the tuned CRT overlay
# look IS the product standard), and audio settings.
if [[ -f "$SETTINGS_PATH" ]] && command -v python3 &>/dev/null; then
    python3 -c "
import json, sys
try:
    with open('$SETTINGS_PATH') as f:
        s = json.load(f)
    d = s.get('display', {})
    doomed = [k for k in d
              if k in ('mb_mode', 'mb_library_sort', 'mb_library_filter')
              or k.startswith(('mb_popular_', 'mb_toprated_',
                               'mb_tv_popular_', 'mb_tv_toprated_'))]
    for k in doomed:
        del d[k]
    if doomed:
        s['display'] = d
        with open('$SETTINGS_PATH', 'w') as f:
            json.dump(s, f, indent=2)
    print(f'reset {len(doomed)} personal browse-filter key(s) to defaults')
except Exception as e:
    print(f'could not reset filters: {e}', file=sys.stderr)
" 2>&1 | sed 's/^/    /' || true
    log "[6/7] Reset personal browse filters (customer starts at factory defaults)"
fi
}

# Phone Remote: a cloned Pi must NOT inherit the source's paired phones
# or its Flask HMAC secret. Wiping flask_secret.key forces create_app() to
# generate a fresh one on first boot, which invalidates any cookies issued
# by the source Pi (defense-in-depth even after paired_remotes.json is
# already wiped). The other files are transient state files that the kiosk
# / Flask recreate on demand — safe to delete.
step_wipe_phone_remote() {
log "[6/7] Wiping Phone Remote per-Pi state (paired phones, sessions, secrets)..."
# box_health_last.json is the Content Manager's cached Box health verdict —
# the SOURCE box's, which a clone must not show as its own.
for f in paired_remotes.json pairing_session.json pairing_audit.log pending_revocations.txt seek_request.json tube_request.json kiosk_status.json flask_secret.key box_health_last.json; do
    if [[ -f "${DATA_DIR}/${f}" ]]; then
        rm -f "${DATA_DIR}/${f}"
        log "    wiped: ${f}"
    fi
done
# Recovery identity/history and desired fallback are per-box, like VPN keys.
# prepare also removes them from the artifact; this covers older donor images.
# (Not /run/mdb-vpn-recovery: tmpfs never reaches an image, and removing it
# under a running watcher would orphan its single-instance controller.lock.)
rm -rf /var/lib/magic-dingus/vpn_recovery
rm -f "$INSTALL_DIR/config/vpn_recovery.json" "$INSTALL_DIR/config/vpn_recovery.json.lock"

# The VPN tunnel event log (gluetun_cascade_restart.sh) is the SOURCE box's
# drop history; a clone must not report it on its own Box health card.
if [[ -f /var/lib/magic-dingus/vpn_events.log ]]; then
    rm -f /var/lib/magic-dingus/vpn_events.log /var/lib/magic-dingus/vpn_events.log.lock
    log "    wiped: VPN tunnel event log"
fi

# Any *.jsonl left in the data dir. This is a GLOB, deliberately, not more
# filenames added to the list above — that list is hand-maintained, and the
# way this gap was found is that something not on it shipped:
# remote_viewport_diag.jsonl accumulated 46 records of device user-agent
# strings and screen geometry from the temporary viewport instrumentation,
# and neither this script nor prepare_for_cloning.sh knew the name, so it
# would have been captured into the image and shipped on every unit.
#
# Every .jsonl under data/ is per-unit append-only debris by construction —
# a queue or a log that the kiosk or Flask recreates on demand. There is no
# .jsonl here that a fresh box needs to inherit, so a glob is safe and it
# catches the next one nobody thought to name. text_input_queue.jsonl is the
# other current example: transient phone-to-kiosk keystrokes, and a
# first-booting clone has nothing in flight.
for d in "$DATA_DIR" "${CPP_DIR}/build/data"; do
    [[ -d "$d" ]] || continue
    while IFS= read -r -d '' f; do
        rm -f "$f"
        log "    wiped: ${f#"${INSTALL_DIR}"/}"
    done < <(find "$d" -maxdepth 1 -name '*.jsonl' -print0 2>/dev/null)
done

# The build tree carries a SECOND, byte-identical copy of the same per-Pi
# state — build/data/ is populated when the C++ tests run and was never in
# the loop above, so a clone kept a working copy of the source box's Flask
# HMAC secret and its paired-phone records. A phone paired to the source
# would have authenticated against the clone.
#
# kiosk_status.json, seek_request.json and tube_request.json are here for the same reason they
# are in the data/ list above: transient kiosk↔Flask state a fresh box
# regenerates on demand, and the build copy shipped when only data/ was wiped.
if [[ -d "$BUILD_DATA_DIR" ]]; then
    for f in paired_remotes.json pairing_session.json pairing_audit.log \
             pending_revocations.txt seek_request.json tube_request.json kiosk_status.json \
             flask_secret.key; do
        if [[ -f "${BUILD_DATA_DIR}/${f}" ]]; then
            rm -f "${BUILD_DATA_DIR}/${f}"
            log "    wiped: build/data/${f}"
        fi
    done
fi
}

# Debug screenshots (data/screenshots/*.bmp, from `touch
# data/screenshot_request` — see debug/screenshot_capture.h). Pictures of the
# source operator's TV: personal content. prepare_for_cloning.sh strips them
# from the image; this is the on-unit safety net, same as the watch db below.
step_wipe_personal_data() {
# Private owner movie titles and source-device pause ownership never survive cloning.
for d in "$DATA_DIR" "$BUILD_DATA_DIR"; do
    rm -f "${d}/movie_library.json" "${d}/movie_library.json.tmp" \
          "${d}/qbit_paused_by_kiosk" "${d}/qbit_paused_by_kiosk.tmp" \
          "${d}/qbit_paused_by_kiosk.services" "${d}/qbit_paused_by_kiosk.services.tmp" \
          "${d}/qbit_paused_by_kiosk.services.claims" "${d}/qbit_paused_by_kiosk.services.claims.tmp"
done
# Hashes of the source's downloads in progress. prepare removes it too.
rm -f /var/lib/magic-dingus/stall_watch.json

for d in "$DATA_DIR" "$BUILD_DATA_DIR"; do
    [[ -d "$d" ]] || continue
    if [[ -d "${d}/screenshots" ]]; then
        rm -rf "${d}/screenshots"
        log "    wiped: ${d#"${INSTALL_DIR}"/}/screenshots/"
    fi
    rm -f "${d}/screenshot_request"
done

# Media Browser watch history. media_browser.db holds the source operator's
# entire viewing record — every episode and movie watched, resume positions,
# timestamps (watch_state table, schema v3) — plus their library cache. It is
# personal data and must not ship on any unit. The glob covers the SQLite
# -wal/-shm sidecars, which travel with the db or corrupt it. Both copies:
# data/ (production) and build/data/ (populated by on-Pi test runs). The
# kiosk recreates an empty db with the full schema on first launch, so
# deleting it is always safe. prepare_for_cloning.sh also strips these from
# the image itself; this is the on-unit safety net for a card read between
# flash and first boot.
for d in "$DATA_DIR" "$BUILD_DATA_DIR"; do
    [[ -d "$d" ]] || continue
    shopt -s nullglob
    WATCH_DB_FILES=("$d"/media_browser.db*)
    shopt -u nullglob
    for f in "${WATCH_DB_FILES[@]}"; do
        rm -f "$f"
        log "    wiped: ${f#"${INSTALL_DIR}"/} (watch history)"
    done
done

# Operator's personal TMDB API key. Nothing wiped this before, so every unit
# made Media Browser metadata calls against one person's key — rate limits are
# per key, so the whole fleet shared one quota and one attribution.
# Globbed, not an exact path. The exact-path version wiped tmdb_api_key and
# nothing else, so any sibling copy — a hand-made .bak, an editor's ~ or .swp
# file, a half-written .tmp from an interrupted save — survived the wipe and
# shipped the operator's key on every cloned unit. The customer now supplies
# their own key through the Content Manager, so on a fresh box NO file in this
# family should exist; deleting the whole set is the correct, safe behaviour.
shopt -s nullglob
# Leading-star glob, matching prepare_for_cloning.sh: admin_common.py stages atomic
# writes as `.tmdb_api_key.<rand>.tmp`, and the leading dot defeats a glob
# that starts at the literal name — the one .tmp form this codebase actually
# produces was the one the old pattern missed.
TMDB_KEY_FILES=(/home/magic/.config/magic_dingus_box/*tmdb_api_key*)
shopt -u nullglob
for f in "${TMDB_KEY_FILES[@]}"; do
    rm -f "$f"
    log "    wiped: $(basename "$f")"
done
}

# Step 6c and 6d run UNCONDITIONALLY — they are the most important
# anti-leak steps for cloned Pis (inherited WiFi credentials and the
# stale cloning-backup marker that blocks future re-clones). Previously
# they were nested inside the python3-availability guard for Step 6b,
# which meant a Pi missing python3 (or with the settings file already
# absent) silently inherited the source operator's WiFi password and
# kept the stale clone marker. Both are now top-level so they always
# run regardless of python3 / settings.json state.

# Step 6c: Wipe inherited WiFi credentials.
#
# The source Pi was provisioned with the operator's home WiFi
# password (stored at /etc/NetworkManager/system-connections/
# *.nmconnection — readable only by root, but it IS persisted to
# the SD card and would be inherited by every clone). Whoever
# flashes this image onto a fresh Pi shouldn't auto-connect to
# the source operator's home network — both for privacy and
# because the credential won't even work in their location.
#
# The kiosk has a built-in Wi-Fi setup UI (Settings → Wi-Fi →
# Scan Networks → on-screen keyboard for passwords), so the
# cloned Pi's first-time operator can join their own network in
# ~30 seconds without ever needing SSH or HDMI keyboard.
#
# We delete the connection profile files; NetworkManager picks
# up the change automatically on its next reload. No need to
# restart NM here — Pi will boot, NM will start, find no saved
# profiles, sit idle until the operator sets one up.
step_wipe_wifi() {
if [[ -d "$NM_DIR" ]]; then
    # Count what we're about to wipe (for the log).
    nm_count=$(find "$NM_DIR" -maxdepth 1 -name "*.nmconnection" \
                   -type f 2>/dev/null | wc -l)
    if [[ "$nm_count" -gt 0 ]]; then
        find "$NM_DIR" -maxdepth 1 -name "*.nmconnection" -type f \
             -delete 2>/dev/null || true
        log "[6/7] Wiped $nm_count inherited WiFi profile(s) from $NM_DIR"
    else
        log "[6/7] No WiFi profiles to wipe (already clean)"
    fi
fi
}

# Step 6c-1b: Wipe inherited Bluetooth pairings.
#
# prepare_for_cloning.sh keeps /var/lib/bluetooth out of the image; this is
# the on-unit safety net (a card read before its first boot, an aborted
# prepare, an image from before the stash existed). The source box's
# pairings are keyed by ITS adapter address, so they would never load here,
# but they are the operator's controllers and their link keys. The new owner
# pairs their own in Settings -> Pair Wireless Controller. A unit's own
# adapter directory, if bluetoothd already made one, goes too; the restart
# recreates it.
if [[ -d /var/lib/bluetooth ]]; then
    bt_count=$(find /var/lib/bluetooth -mindepth 1 -maxdepth 1 2>/dev/null | wc -l)
    if [[ "$bt_count" -gt 0 ]]; then
        find /var/lib/bluetooth -mindepth 1 -maxdepth 1 -exec rm -rf {} + 2>/dev/null || true
        systemctl try-restart --no-block bluetooth.service 2>/dev/null || true
        log "[6/7] Wiped inherited Bluetooth pairing data ($bt_count adapter dir(s))"
    else
        log "[6/7] No Bluetooth pairings to wipe (already clean)"
    fi
fi

# Step 6c-2: Wipe inherited system logs.
#
# The on-unit safety net for the operator's logs, mirroring the way every
# other secret here is handled in BOTH places: prepare_for_cloning.sh keeps
# them out of the .img.gz, this keeps them off a unit whose card was read
# before its first boot, or whose prepare aborted partway (that script runs
# under `set -euo pipefail`).
#
# Two distinct leaks, both measured on the source box:
#   - cloud-init renders the whole netplan dict at DEBUG, Wi-Fi password
#     field included: 58 plaintext occurrences of the PSK across
#     cloud-init.log and its three rotated siblings.
#   - the journal records every sudo command line verbatim, so joining Wi-Fi
#     with `nmcli ... password <psk>` writes the PSK straight into it, and it
#     holds a complete record of the operator's pre-ship activity besides.
#
# Vacuum by TIME, not size: --vacuum-size keeps the NEWEST slices, which is
# exactly where a recent Wi-Fi join sits.
step_wipe_logs() {
log "[6/7] Wiping inherited system logs (cloud-init + journal)..."
rm -f /var/log/cloud-init.log* /var/log/cloud-init-output.log* 2>/dev/null || true
journalctl --rotate 2>/dev/null || true
journalctl --vacuum-time=1s >/dev/null 2>&1 || true
}

# The vacuum above only reaches the CURRENT machine-id's directory —
# journalctl opens no other — so the image's own directory (the source box's
# last entries: prepare's rotate stub, the dd, its shutdown) survived it on
# every unit, forever. Step 1b moved journald off it; remove every journal
# directory named for an id this unit no longer has (`<id>` and namespaced
# `<id>.<ns>`). One that a process still holds open is KEPT: deleting the
# files under a journald that still writes them sends the rest of this
# boot's log into unlinked inodes.
journal_dir_held_open() {
    [[ -n "$(find "$PROC_ROOT"/[0-9]*/fd -lname "$1/*" -print -quit 2>/dev/null)" ]]
}
remove_stale_machine_id_journals() {
    local current root dir name removed=0
    current="$(tr -d '[:space:]' < "$MACHINE_ID_FILE" 2>/dev/null || true)"
    # Without a valid current id every directory would look stale.
    if [[ ! "$current" =~ ^[0-9a-f]{32}$ ]]; then
        log "[6/7] WARNING: no valid machine-id — old journal directories left in place"
        return 0
    fi
    for root in "${JOURNAL_ROOTS[@]}"; do
        for dir in "$root"/*; do
            name="${dir##*/}"
            [[ -d "$dir" && ! -L "$dir" ]] || continue
            [[ "${name%%.*}" =~ ^[0-9a-f]{32}$ && "${name%%.*}" != "$current" ]] || continue
            if journal_dir_held_open "$dir"; then
                log "[6/7] WARNING: kept ${dir} — still open (journald was not restarted onto the new machine-id)"
                continue
            fi
            if rm -rf "$dir" 2>/dev/null; then
                removed=$((removed + 1))
            else
                log "[6/7] WARNING: could not remove old journal directory ${dir}"
            fi
        done
    done
    if [[ "$removed" -gt 0 ]]; then
        log "[6/7] Removed ${removed} journal directory(ies) of the image's old machine-id"
    fi
}
# Its own step, and one that waits for the machine_id step: until the id has
# changed no directory is stale, so running it would find nothing, be recorded
# as done, and leave the image's journal on the unit for good once a later
# boot does change the id.
step_stale_journal_dirs() {
remove_stale_machine_id_journals
}

step_wipe_audit_docker_logs() {
if [[ -d /var/log/audit ]]; then
    rm -f /var/log/audit/audit.log.* 2>/dev/null || true
    truncate -s 0 /var/log/audit/audit.log 2>/dev/null || true
fi

# Docker's per-container json-file logs. They hold the source operator's
# Radarr/Sonarr/Prowlarr activity (search terms, titles, indexer URLs) and
# Gluetun's VPN session detail (endpoint, forwarded port, public IP).
# prepare_for_cloning.sh truncates them before the dd; this is the on-unit
# net for a card cut by an older prepare. Truncated rather than deleted:
# a container that still exists expects its log file to be there, and
# truncating in place is safe even against a running dockerd. Glob covers
# the rotated siblings (<id>-json.log.1 ...) that log rotation creates.
shopt -s nullglob
DOCKER_LOGS=(/var/lib/docker/containers/*/*-json.log*)
shopt -u nullglob
for f in "${DOCKER_LOGS[@]}"; do
    truncate -s 0 "$f" 2>/dev/null || true
done
if [[ ${#DOCKER_LOGS[@]} -gt 0 ]]; then
    log "[6/7] Truncated ${#DOCKER_LOGS[@]} inherited Docker container log(s)"
fi
log "[6/7] Inherited logs cleared (this unit's own history starts now)"
}

# Step 6d: Wipe inherited cloning-backup state.
#
# /var/lib/magic-dingus-box/cloning_backup/ is created by
# prepare_for_cloning.sh on the source Pi just before the dd snapshot.
# It contains:
#   - in_progress         (marker file — gates prepare_for_cloning's
#                          "is a clone already in flight?" check)
#   - hostname, hosts     (per-Pi identity to restore on the source
#                          after dd completes)
#   - device_info.json    (per-Pi identity restored on source)
#
# restore_after_cloning.sh deletes the MARKER on the source Pi but
# not the rest of the backup files, by design — the script's
# primary job is to put the source Pi back into normal state, and
# leaving the (now-stale) backup files around is harmless on the
# source.
#
# However the dd snapshot captures whatever is on disk DURING dd,
# which is mid-prepare — meaning the marker AND backup files are
# all baked into the cloned SD image. When the image flashes onto
# a fresh Pi, those leftover files travel with it. The marker in
# particular is poisonous: any future attempt to clone the new Pi
# (e.g., golden-image v2 from a customer's already-running box)
# bails out with "prepare-for-cloning marker already present" and
# the operator has to SSH in to manually clean it up.
#
# Wiping the entire cloning_backup/ here is safe because:
#   - On a fresh-flashed Pi, those files are leftovers from the
#     SOURCE's prepare/dd cycle — not anything the NEW Pi cares
#     about. The source's restore_after_cloning.sh has already
#     run by the time the operator flashes our image.
#   - The new Pi has its own fresh device identity (Step 3 above),
#     fresh hostname, fresh hosts entry. The backed-up "magicpi"
#     values aren't relevant.
step_wipe_cloning_backup() {
BACKUP_DIR="/var/lib/magic-dingus-box/cloning_backup"
if [[ -d "$BACKUP_DIR" ]]; then
    backup_count=$(find "$BACKUP_DIR" -mindepth 1 2>/dev/null | wc -l)
    if [[ "$backup_count" -gt 0 ]]; then
        find "$BACKUP_DIR" -mindepth 1 -delete 2>/dev/null || true
        log "[6/7] Wiped $backup_count inherited cloning-backup file(s) from $BACKUP_DIR (prevents stale marker from blocking future re-clones)"
    else
        log "[6/7] cloning_backup/ already empty"
    fi
fi
}

# Step 6e: Prune Pi 5-only game content on Pi 4 boards.
#
# ONE golden image serves both boards. The image is cloned from the
# Pi 5 production box, so it carries N64 + Dreamcast ROMs, per-game
# thumbnails, and playlists — systems the Pi 4B cannot run acceptably
# (mupen64plus needs more CPU than the 4B has; flycast's fill rate
# needs the Pi 5's V3D headroom). The kiosk ALSO hides these systems
# at runtime (PlatformProfile::unsupported_game_systems — that gate
# is the source of truth and protects the menu no matter what is on
# disk), so this pruning is purely about disk space: the Dreamcast
# CHDs alone are multiple GB of SD card a Pi 4 unit can never use,
# reclaimed here for operator videos instead.
#
# Board detection mirrors the kiosk's own parse_pi_model(): prefix
# match on /proc/device-tree/model (which carries a trailing NUL).
step_prune_pi4_content() {
PI_MODEL="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
if [[ "$PI_MODEL" == "Raspberry Pi 4 "* ]]; then
    log "[6/7] Pi 4B detected — pruning Pi 5-only game content..."
    pruned_kb=0
    # BOTH data/ AND build/data/ — the same dual-copy trap Step 6c and 6f
    # document: build/data/ carries its own thumbnails and playlists (and on
    # some source boxes its own roms/), so pruning only data/ left the Pi 5
    # playlists on disk under the path a build-tree run reads, and left the
    # space unreclaimed. BUILD_DATA_DIR is defined with the paths at the top.
    for base in "$DATA_DIR" "$BUILD_DATA_DIR"; do
        [[ -d "$base" ]] || continue
        for path in \
            "${base}/roms/n64" \
            "${base}/roms/dreamcast" \
            "${base}/thumbnails/n64" \
            "${base}/thumbnails/dreamcast" \
            "${base}/playlists/games_n64.yaml" \
            "${base}/playlists/games_dreamcast.yaml"; do
            if [[ -e "$path" ]]; then
                sz=$(du -sk "$path" 2>/dev/null | cut -f1) || sz=0
                rm -rf "$path"
                pruned_kb=$((pruned_kb + sz))
                log "    pruned: ${path#"${INSTALL_DIR}"/} (${sz} KB)"
            fi
        done
    done
    log "[6/7] Pi 5-only content pruned (~$((pruned_kb / 1024)) MB reclaimed for operator use)"
else
    log "[6/7] Board is '${PI_MODEL:-unknown}' — no platform pruning needed"
fi
}

# Step 6f: Wipe RetroArch saves and save states — units ship PRISTINE.
#
# History of this decision, because it has flipped twice: v1.5.2 wiped
# saves here; v1.5.3 reverted to ship the operator's "showcase" progress;
# 2026-08-03 the operator decided units ship pristine — every customer
# starts every game fresh. data/media (uploaded videos / playlist content)
# remains PRESERVED: that is the curated product content, not personal
# state. Only game progress is wiped.
#
# Directory skeletons are kept (rm contents, not the dirs) — Step 4 created
# them and RetroArch's sort_savefiles_by_content_enable recreates per-core
# subdirs on demand anyway.
#
# BOTH data/ AND build/data/ — the build tree carries a full SECOND copy of
# game progress, populated when the C++ tests run on the box. Measured on the
# source box 2026-08-03: data/ held 57 saves + 63 states, and build/data/ held
# another 40 saves + 63 states, 133 MB of them. Wiping only data/ (as this
# step first did) shipped the operator's entire save-state library on every
# unit under a path nobody was looking at — the exact thing the pristine-unit
# decision exists to prevent. Same dual-copy trap as flask_secret.key and
# media_browser.db above; this tree has now caught three separate leaks, so
# assume any new per-unit state has a build/data twin until proven otherwise.
step_wipe_saves() {
log "[6/7] Wiping RetroArch saves + save states (pristine-unit policy)..."
for d in "${DATA_DIR}/saves" "${DATA_DIR}/states" \
         "${BUILD_DATA_DIR}/saves" "${BUILD_DATA_DIR}/states"; do
    if [[ -d "$d" ]]; then
        entry_count=$(find "$d" -mindepth 1 2>/dev/null | wc -l)
        if [[ "$entry_count" -gt 0 ]]; then
            find "$d" -mindepth 1 -delete 2>/dev/null || true
            log "    wiped: ${d#"${INSTALL_DIR}"/} (${entry_count} entries)"
        fi
    fi
done

# RetroArch keeps a SECOND set of personal state in the user's own config
# directory, which the data/ wipe above never touched. Found on the source
# box 2026-08-03: a Tomorrow Never Dies save, four content-history lists
# naming the games the operator had played, and three Dreamcast memory
# cards. All of it would have shipped on every unit.
#
# Surgical by necessity — system/ holds the PS1 BIOS (scph5501.bin) and the
# N64 core data, which MUST survive, right beside the Dreamcast VMU files
# which must not. Delete by exact pattern, never by directory.
#
# dc_nvmem.bin is deliberately KEPT: it is the Dreamcast's own NVRAM
# (console date and language), not game progress, and removing it makes
# flycast open its date-setting screen on a customer's first launch.
RA_DIR="${MAGIC_HOME}/.config/retroarch"
if [[ -d "$RA_DIR" ]]; then
    log "[6/7] Wiping RetroArch personal state (history, saves, memory cards)..."

    # Recently-played lists — these name titles, nothing else.
    rm -f "$RA_DIR"/content_history.lpl \
          "$RA_DIR"/content_image_history.lpl \
          "$RA_DIR"/content_music_history.lpl \
          "$RA_DIR"/content_video_history.lpl 2>/dev/null || true

    # Battery saves + save states living under the config dir (the other
    # copy, under data/, was wiped earlier in this step).
    for d in "$RA_DIR/saves" "$RA_DIR/states" "$RA_DIR/screenshots" "$RA_DIR/records"; do
        [[ -d "$d" ]] || continue
        find "$d" -mindepth 1 -delete 2>/dev/null || true
    done

    # Dreamcast memory cards. A cleared card makes flycast offer to format
    # on first use, which is correct for a new unit.
    rm -f "$RA_DIR"/system/dc/vmu_save_*.bin 2>/dev/null || true

    # RetroArch's own logs — a record of what the operator launched.
    [[ -d "$RA_DIR/logs" ]] && { find "$RA_DIR/logs" -mindepth 1 -delete 2>/dev/null || true; }

    log "[6/7] RetroArch personal state cleared (BIOS + core configs kept)"
fi
}

# NOTE on data/media: deliberately PRESERVED — uploaded videos and playlist
# content are the shipped product, same as ROMs, cores, and thumbnails.

# ---------------------------------------------------------------------------
# Step 6g: Converge the playback memory posture
# ---------------------------------------------------------------------------
# Clones cut from a current donor image inherit all four artifacts (the
# drop-ins and cmdline flags live on the image), making this a no-op.
# It exists for clones cut from OLDER donor images: they get the
# MemoryLow drop-ins, the zram tune, the cmdline append, and (via
# setup_audio_service.sh, which the script calls) PulseAudio's own unit,
# magic-dingus-audio.service, plus the kiosk drop-in ordering after it. A
# cmdline change on that path logs REBOOT_REQUIRED and simply arms on
# the box's next natural power cycle — first_boot must not add a reboot
# to the sequence (Step 2's online expand never reboots, and neither does
# anything else here), and the posture is inert-but-harmless until then. Best-effort like
# every other converge step: a failure must not stop first boot.
step_memory_posture() {
MEMTUNE="/opt/magic_dingus_box/magic_dingus_box_cpp/scripts/setup_memory_tuning.sh"
if [[ -f "$MEMTUNE" ]]; then
    log "[6g/7] Converging playback memory posture..."
    bash "$MEMTUNE" 2>&1 | while IFS= read -r line; do log "[6g/7] $line"; done \
        || log "[6g/7] WARNING: memory tuning failed (next OTA will retry)"
else
    log "[6g/7] setup_memory_tuning.sh not on this image; skipping"
fi
}

# ---------------------------------------------------------------------------
# Step 6h: OTA power-loss recovery
# ---------------------------------------------------------------------------
# A clone must never inherit the source box's "update in progress" marker
# (or the backup it points at): magic-dingus-ota-recovery.service would
# otherwise "restore" the source's pre-update tree over this unit at its
# next boot. prepare_for_cloning.sh's secret tripwire already refuses to
# clone while /home/magic/.magic_dingus_box_backup* exists; this is the
# belt to that suspenders. Then make sure the recovery unit itself is
# installed + enabled (clones cut from donor images that predate it).
# Best-effort like every converge step: never fails first boot.
step_ota_recovery() {
rm -f /home/magic/.magic_dingus_box_backup.ota_in_progress \
      /home/magic/.magic_dingus_box_backup.ota_in_progress.tmp 2>/dev/null || true
OTA_RECOVERY="/opt/magic_dingus_box/magic_dingus_box_cpp/scripts/setup_ota_recovery.sh"
if [[ -f "$OTA_RECOVERY" ]]; then
    log "[6h/7] Installing OTA power-loss recovery unit..."
    bash "$OTA_RECOVERY" 2>&1 | while IFS= read -r line; do log "[6h/7] $line"; done \
        || log "[6h/7] WARNING: OTA recovery unit install failed (the next OTA installs it)"
else
    log "[6h/7] setup_ota_recovery.sh not on this image; skipping"
fi
}

# ---------------------------------------------------------------------------
# Step 6i: Every clone starts on the STABLE update channel
# ---------------------------------------------------------------------------
# config/update_channel = "beta" opts a box into pre-release builds (the
# owner's own boxes only — magic_dingus_box_cpp/docs/RELEASING.md). A
# customer unit must never inherit it from the source box.
# prepare_for_cloning.sh already refuses to clone a beta box; this is the
# belt to those suspenders (and covers images cut any other way). Absence
# IS stable, so deleting the file is the whole reset.
step_update_channel() {
rm -f "${INSTALL_DIR}/config/update_channel" "${INSTALL_DIR}/config/update_channel.tmp" 2>/dev/null || true
log "[6i/7] Update channel reset to stable"
}

# >>> run steps
# ---------------------------------------------------------------------------
# The steps, in run order
# ---------------------------------------------------------------------------
# NAME runs step_NAME. NAME:NEEDS runs it only once step NEEDS has completed
# (on this boot or an earlier one); until then it waits, uncounted. NEEDS must
# be a step with no NEEDS of its own. The order is the order the linear
# script always had. Add a NEEDS only for a real dependency: while it is
# unmet, its step does not run at all.
FB_STEP_TABLE=(
    ssh_host_keys                  # 1
    machine_id                     # 1b   + journald restarted onto the new id
    vpn_identity                   # 1c   before the risky expand
    expand_rootfs                  # 2
    device_identity                # 3    hostname + device_info.json
    data_dirs                      # 4-5
    wipe_media_browser             # 6    services/.env, *arr / qBittorrent / gluetun config
    reset_settings                 # 6    Media Browser re-lock, browse filters
    wipe_phone_remote              # 6    paired phones, Flask secret, queues
    wipe_personal_data             # 6    screenshots, watch history, TMDB key
    wipe_wifi                      # 6c
    wipe_logs                      # 6c-2 cloud-init + journal
    stale_journal_dirs:machine_id  # 6c-2 the image's old journal directory
    wipe_audit_docker_logs         # 6c-2
    wipe_cloning_backup            # 6d
    prune_pi4_content              # 6e
    wipe_saves                     # 6f
    memory_posture                 # 6g
    ota_recovery                   # 6h
    update_channel                 # 6i
)

# From here on nothing may abort the run. errexit is a per-step tool now
# (run_step turns it on inside each step's subshell), and the preamble's ERR
# trap would report a step's failure as the whole script's. Step 7 — the
# self-disable — is the end of fb_finish.
set +e
trap - ERR
fb_state_init
for FB_ENTRY in "${FB_STEP_TABLE[@]}"; do
    run_step "$FB_ENTRY"
done
fb_finish
# <<< run steps
