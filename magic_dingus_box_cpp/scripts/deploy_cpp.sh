#!/usr/bin/env bash
set -euo pipefail

#
# Deploy C++ Kiosk Engine to Raspberry Pi
# Usage:
#   ./scripts/deploy_cpp.sh              # sync code to Pi
#   ./scripts/deploy_cpp.sh --build      # sync + build on Pi
#   ./scripts/deploy_cpp.sh --test       # sync + build + test
#   ./scripts/deploy_cpp.sh --cores      # sync + build + install cores
#   ./scripts/deploy_cpp.sh --media-browser  # sync + build with Media Browser
#   PI_HOST=pi@1.2.3.4 ./scripts/deploy_cpp.sh
#

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CPP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

PI_HOST="${PI_HOST:-magic@magicpi.local}"
PI_DIR="${PI_DIR:-/opt/magic_dingus_box}"
BUILD=false
TEST=false
INSTALL_CORES=false
SETUP_USB_GADGET=false
FORCE_CLEAN=false    # --clean. Also set automatically when the header
                     # fingerprint changes; see "Stale-object guard" below.
MEDIA_BROWSER=true   # Default ON — production Pis run Media Browser. The
                     # CMake option in CMakeLists.txt still defaults to OFF
                     # for cross-builds on dev machines; this script overrides
                     # for the deploy path because every Pi this script targets
                     # is the production kiosk. Override with `MEDIA_BROWSER=false
                     # ./scripts/deploy_cpp.sh --build` if you ever need an
                     # MB-stripped build (e.g., debugging the OFF code path).

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build|-b)
            BUILD=true
            shift
            ;;
        --test|-t)
            BUILD=true
            TEST=true
            shift
            ;;
        --cores|-c)
            BUILD=true
            INSTALL_CORES=true
            shift
            ;;
        --usb-gadget|-u)
            SETUP_USB_GADGET=true
            shift
            ;;
        --media-browser|-m)
            BUILD=true
            MEDIA_BROWSER=true
            shift
            ;;
        --clean)
            BUILD=true
            FORCE_CLEAN=true
            shift
            ;;
        --help|-h)
            cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --build, -b     Sync code and build on Pi
  --test, -t      Sync, build, and test on Pi
  --cores, -c     Sync, build, install RetroArch cores
  --usb-gadget, -u  Setup USB Ethernet Gadget mode for fast uploads
  --media-browser, -m  Install Media Browser deps (build is MB=ON by default;
                       this flag adds the apt-get step for the docker stack)
  --clean         Wipe the Pi's build dir before building. Done automatically
                  whenever any header or CMakeLists.txt changes, so you rarely
                  need this — reach for it if a build behaves inexplicably.
  --help, -h      Show this help

Environment overrides:
  PI_HOST         SSH target (default: ${PI_HOST})
  PI_DIR          Remote base path (default: ${PI_DIR})
EOF
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 1
            ;;
    esac
done

echo "=== Deploying C++ Kiosk Engine to ${PI_HOST} ==="
echo ""

# Check connectivity before proceeding
echo "Checking connectivity to ${PI_HOST}..."
if ! ssh -o ConnectTimeout=5 -o BatchMode=yes "${PI_HOST}" "echo 'Connection successful'" >/dev/null 2>&1; then
    echo ""
    echo "✗ ERROR: Cannot connect to ${PI_HOST}"
    echo ""
    echo "Possible solutions:"
    echo "  1. Use IP address instead: PI_HOST=magic@192.168.1.XXX ./scripts/deploy_cpp.sh --build"
    echo "  2. Ensure Pi is powered on and on the same network"
    echo "  3. Check if mDNS/Bonjour is working: ping magicpi.local"
    echo "  4. Find Pi IP: ssh magic@<known-ip> 'hostname -I'"
    echo ""
    exit 1
fi
echo "  ✓ Connection successful"
echo ""

# Step 1: Sync code
#
# Per-system thumbnail directories (data/thumbnails/<system>/) are
# populated EXTERNALLY — not from this worktree. Box art / screenshot
# PNGs are sourced from the operator's local
#   ~/Documents/.../Magic Dingus Box/Games For RetroArch/MDB Starting Roms/thumbnails/
# folder (or libretro-thumbnails.git on demand) and rsync'd directly
# to the Pi at provisioning time:
#
#   rsync -avz --checksum \
#     "<local thumbnails folder>/" \
#     magic@magicpi.local:/opt/magic_dingus_box/magic_dingus_box_cpp/data/thumbnails/
#
# The "P data/thumbnails/<system>" filters below tell rsync's --delete
# pass to PROTECT those Pi-side directories — i.e., keep the box art
# even though it doesn't exist in the deploy source. Without these
# filters, every code deploy would wipe the operator's painstakingly-
# curated thumbnail collection.
#
# When adding a new emulator system, ADD A FILTER LINE for it. Forgetting
# is a silent foot-gun: the new system's thumbnails would disappear on
# the next deploy and only the kiosk's thumbnail-load fallback (which
# falls through to system-level art) would mask it visually.
#
# These thumbnails are also explicitly preserved by
# scripts/golden_image/prepare_golden_image.sh (see KEEPING list there)
# so cloned Pis inherit them via the SD-card image.
# Step 0.9: Normalize ownership of the deploy tree.
#
# rsync runs as `magic`, and it cannot set mtimes on files owned by root
# — it fails with "Operation not permitted" and exits 23, which under
# `set -euo pipefail` aborts the whole deploy before the build ever runs.
# Root-owned files land in the tree whenever something is installed or
# generated by a sudo/systemd process (magic-first-boot.service and
# import_library_movies.sh have both done it). Fixing ownership up front
# makes the deploy immune to that whole class of failure instead of
# playing whack-a-mole one filename at a time.
ssh "${PI_HOST}" "sudo chown -R magic:magic ${PI_DIR} 2>/dev/null || true"

# Keep private owner movie titles and device pause ownership on this box.
echo "Step 1: Syncing code to ${PI_HOST}:${PI_DIR}/magic_dingus_box_cpp"
rsync -avz --checksum \
    --delete \
    --exclude '.git' \
    --exclude 'build' \
    --exclude 'build-*' \
    --exclude 'build.prev*' \
    --exclude '__pycache__' \
    --exclude '*.pyc' \
    --exclude '.DS_Store' \
    --exclude '*.o' \
    --exclude '*.a' \
    --exclude 'CMakeCache.txt' \
    --exclude 'CMakeFiles' \
    --exclude 'data/playlists/*' \
    --exclude 'data/roms/*' \
    --exclude 'data/saves/*' \
    --exclude 'data/states/*' \
    --exclude 'data/media/*' \
    --exclude 'data/device_info.json' \
    --exclude 'data/paired_remotes.json' \
    --exclude 'data/pairing_session.json' \
    --exclude 'data/pairing_audit.log' \
    --exclude 'data/pending_revocations.txt' \
    --exclude 'data/movie_library.json' \
    --exclude 'data/movie_library.json.tmp' \
    --exclude 'data/qbit_paused_by_kiosk' \
    --exclude 'data/qbit_paused_by_kiosk.tmp' \
    --exclude 'data/qbit_paused_by_kiosk.services' \
    --exclude 'data/qbit_paused_by_kiosk.services.tmp' \
    --exclude 'data/qbit_paused_by_kiosk.services.claims' \
    --exclude 'data/qbit_paused_by_kiosk.services.claims.tmp' \
    --exclude 'data/flask_secret.key' \
    --exclude 'data/kiosk_status.json' \
    --exclude 'data/seek_request.json' \
    --exclude 'data/tube_request.json' \
    --exclude 'data/media_info_reload_request' \
    --exclude 'data/playlists_reload_request' \
    --exclude 'data/text_input_queue.jsonl' \
    --exclude 'data/media_browser.db*' \
    --exclude 'data/media_info.json' \
    --exclude 'data/media_info.json.lock' \
    --exclude 'data/upload_temp' \
    --exclude 'data/screenshots' \
    --filter 'P data/thumbnails/ps1' \
    --filter 'P data/thumbnails/nes' \
    --filter 'P data/thumbnails/snes' \
    --filter 'P data/thumbnails/genesis' \
    --filter 'P data/thumbnails/arcade' \
    --filter 'P data/thumbnails/atari7800' \
    --filter 'P data/thumbnails/pcengine' \
    --filter 'P data/thumbnails/n64' \
    --filter 'P data/thumbnails/dreamcast' \
    --exclude 'dev_data/roms/*' \
    --exclude 'dev_data/media/*' \
    "${CPP_DIR}/" \
    "${PI_HOST}:${PI_DIR}/magic_dingus_box_cpp/"

echo "  ✓ Code synced"

# Step 1.5: Sync Web UI
# Pre-create every rsync destination parent: rsync only creates the
# final path component, so on a virgin Pi (fresh bench install) the
# nested targets below fail with "mkdir ... No such file or directory".
# No-op on already-deployed Pis. Observed live on the first Pi 5
# bench deploy, 2026-07-22.
ssh "${PI_HOST}" "mkdir -p ${PI_DIR}/magic_dingus_box/web ${PI_DIR}/scripts/golden_image ${PI_DIR}/services ${PI_DIR}/systemd"
echo "Step 1.5: Syncing Web UI to ${PI_HOST}:${PI_DIR}/magic_dingus_box/web"
# venv/.pytest_cache are the Mac dev environment (macOS binaries,
# symlinks into /opt/homebrew): the box runs /usr/bin/python3 and never
# uses them, but they were copied onto every deployed box and from there
# into every golden image. Excluded paths are not deleted from the box by
# --delete, so an existing copy stays until removed by hand.
rsync -avz --checksum \
    --delete \
    --exclude '__pycache__' \
    --exclude 'venv' \
    --exclude '.venv' \
    --exclude '.pytest_cache' \
    "${CPP_DIR}/../magic_dingus_box/web/" \
    "${PI_HOST}:${PI_DIR}/magic_dingus_box/web/"
    
echo "  ✓ Web UI synced"

# Step 1.55: Sync VERSION file and update script
echo "Step 1.55: Syncing VERSION file and update script..."
rsync -avz --checksum \
    "${CPP_DIR}/../VERSION" \
    "${PI_HOST}:${PI_DIR}/"

# Make update.sh executable on Pi
ssh "${PI_HOST}" "chmod +x ${PI_DIR}/magic_dingus_box_cpp/scripts/update.sh" 2>/dev/null || true
# resolve_audio_sink.sh is invoked directly by path from audio_service.sh
# (not via `bash ...`), so it must keep its executable bit — a lost mode
# bit would silently disable sink resolution (the caller's `|| true`
# swallows the failure) and boot every Pi with no default audio sink.
ssh "${PI_HOST}" "chmod +x ${PI_DIR}/magic_dingus_box_cpp/scripts/resolve_audio_sink.sh" 2>/dev/null || true
echo "  ✓ VERSION file and update script synced"

# Step 1.56: Sync the repo's root systemd/ units into the box tree.
# converge_system_units.sh is the one writer of unit files: every unit step
# below installs through its --only mode, and setup_memory_tuning.sh (1.68)
# runs it in full. It reads the box TREE, so the tree must hold the repo's
# current units. Only git-tracked files go — the release tarball carries
# exactly those.
#
# It also removes the copies earlier deploys STAGED here: until 2026-10,
# Steps 1.7/1.7b rsynced magic-dingus-box-cpp.service and
# magic-cpu-performance.service into ${PI_DIR}/systemd/ and installed them
# from there, leaving untracked shadows of magic_dingus_box_cpp/systemd/
# units on every deployed box (an OTA's rsync --delete drops them; a deploy
# never did). A magic_dingus_box_cpp/systemd/ unit that git does not track
# under the root systemd/ is such a shadow. Explicit file arguments, not
# --files-from: macOS ships openrsync.
echo "Step 1.56: Syncing root systemd/ unit files..."
REPO_DIR="$(cd "${CPP_DIR}/.." && pwd)"
CONVERGE_UNITS="${PI_DIR}/magic_dingus_box_cpp/scripts/converge_system_units.sh"
ROOT_UNIT_FILES=()
while IFS= read -r f; do
    ROOT_UNIT_FILES+=("${REPO_DIR}/${f}")
done < <(git -C "$REPO_DIR" ls-files -- systemd/)
if [ "${#ROOT_UNIT_FILES[@]}" -eq 0 ]; then
    echo "  ✗ git lists no files under ${REPO_DIR}/systemd/ — deploy from a git checkout" >&2
    exit 1
fi
rsync -avz --checksum "${ROOT_UNIT_FILES[@]}" "${PI_HOST}:${PI_DIR}/systemd/"
ROOT_UNIT_NAMES="$(git -C "$REPO_DIR" ls-files -- systemd/ | sed 's#^systemd/##')"
STAGED_COPIES=""
for u in $(git -C "$REPO_DIR" ls-files -- 'magic_dingus_box_cpp/systemd/*.service' \
               'magic_dingus_box_cpp/systemd/*.timer' | sed 's#.*/##'); do
    case $'\n'"${ROOT_UNIT_NAMES}"$'\n' in
        *$'\n'"${u}"$'\n'*) ;;
        *) STAGED_COPIES="${STAGED_COPIES} ${u}" ;;
    esac
done
# shellcheck disable=SC2087  # deliberate: ${PI_DIR} and the names expand on THIS side
ssh "${PI_HOST}" bash <<EOF
for u in ${STAGED_COPIES}; do
    [ -f "${PI_DIR}/systemd/\$u" ] || continue
    sudo rm -f "${PI_DIR}/systemd/\$u" && echo "  removed staged copy ${PI_DIR}/systemd/\$u"
done
EOF
echo "  ✓ root systemd/ units synced; no staged copies left"

# Step 1.57: Sync golden_image clone tooling.
#
# These scripts live at /opt/magic_dingus_box/scripts/golden_image/ on
# the Pi (NOT under magic_dingus_box_cpp/), and Step 1's rsync is
# scoped to magic_dingus_box_cpp/, so without this dedicated step they
# silently drift.
#
# Pre-image clone bug landed because of this exact gap: first_boot.sh
# evolved in the repo (added the 7th step that wipes services/.env +
# resets media_browser_unlocked on cloned Pis) but the deployed copy
# stayed on its original 6-step version. Cloning would have leaked
# the source's WireGuard private key, ProtonVPN credentials, and
# media_browser unlock state to every clone.
#
# rsync everything in the dir (CLONING.md doc + Mac-side
# clone_live_sd.sh harmlessly come along for the ride; --delete keeps
# the dir authoritative against the repo).
echo "Step 1.57: Syncing golden_image clone scripts..."
ssh "${PI_HOST}" "mkdir -p ${PI_DIR}/scripts/golden_image" 2>/dev/null || true
rsync -avz --checksum \
    --delete \
    --exclude '.DS_Store' \
    "${CPP_DIR}/../scripts/golden_image/" \
    "${PI_HOST}:${PI_DIR}/scripts/golden_image/"
ssh "${PI_HOST}" "chmod +x ${PI_DIR}/scripts/golden_image/*.sh" 2>/dev/null || true
echo "  ✓ Golden image scripts synced"

# Step 1.58: Sync Media Browser compose file + .env template.
#
# These files live at /opt/magic_dingus_box/services/ on the Pi (NOT
# under magic_dingus_box_cpp/) because they share that directory with
# persistent state — the operator's .env (WireGuard private key + auto-
# generated API keys) and config/ subdirs (Radarr/Prowlarr/qBittorrent
# state). Step 1's rsync uses --delete and is scoped to
# magic_dingus_box_cpp/, so persistent state can't live there without
# being wiped on every deploy.
#
# This used to be folded into Step 1.7c (gated behind --media-browser),
# which meant routine `deploy_cpp.sh --build` runs never updated the
# compose file. The Pi would silently drift: containers kept running
# via Docker's restart: unless-stopped policy, but the systemd unit
# (which does `docker compose up -d` from this directory) failed every
# boot with "no configuration file provided", and any operator running
# `docker compose down` had no way to bring the stack back up.
#
# No --delete: must preserve the operator's .env and config/. The
# --exclude '.env' protects the deployed .env (we ship .env.example
# instead so the operator has a template; they keep their real .env
# generated by setup_services.sh).
echo "Step 1.58: Syncing Media Browser compose file..."
ssh "${PI_HOST}" "mkdir -p ${PI_DIR}/services" 2>/dev/null || true
rsync -avz --checksum \
    --exclude '.env' \
    "${CPP_DIR}/services/" \
    "${PI_HOST}:${PI_DIR}/services/"
echo "  ✓ Compose file + .env template synced"

# Step 1.59: Refresh the service helpers installed OUTSIDE the tree
# (/usr/local/bin/*, /etc/dnsmasq.d/usb0.conf). The systemd units run those
# copies, not the ones Step 1 just synced, so before this step a deploy
# left every service-script fix inert on the box until the next OTA or
# setup_services.sh run (observed 2026-10-03: the cascade watcher kept
# running a weeks-old copy). Calls update.sh's own function so the helper
# list lives in exactly one place.
echo "Step 1.59: Refreshing out-of-tree service helpers..."
ssh "${PI_HOST}" "bash -c 'source ${PI_DIR}/magic_dingus_box_cpp/scripts/update.sh && refresh_out_of_tree_files'" 2>&1 \
    | sed 's/^/  /'
echo "  ✓ service helpers current"

# Step 1.6: Install Web UI Service (unit synced to the tree by Step 1.56)
echo "Step 1.6: Installing Web UI Service..."
# The Content Manager runs under gunicorn when python3-gunicorn is
# installed (Werkzeug fallback otherwise — see web/serve.py). Same
# installer the OTA uses, so the two paths cannot disagree.
ssh "${PI_HOST}" "bash -c 'source ${PI_DIR}/magic_dingus_box_cpp/scripts/update.sh && ensure_web_server_dep'" 2>&1 \
    | sed 's/^/  /'
# shellcheck disable=SC2087  # deliberate: ${PI_DIR} expands on THIS side
ssh "${PI_HOST}" bash <<EOF
sudo bash ${CONVERGE_UNITS} --only magic-dingus-web.service || exit 1
sudo systemctl enable magic-dingus-web.service
sudo systemctl restart magic-dingus-web.service
EOF
echo "  ✓ Web UI Service installed and started"
echo ""

# Step 1.65: Install first-boot service unit (DISABLED on the source Pi).
#
# The live-clone flow (prepare_for_cloning.sh) runs `systemctl enable
# magic-first-boot.service` so the unit fires on the cloned Pi's first
# boot. That enable hard-fails (and aborts the whole clone under
# `set -euo pipefail`) if the unit file was never installed to
# /etc/systemd/system/ — which only prepare_golden_image.sh (the old
# destructive flow) ever did. Install it here so every deployed Pi is
# clone-ready. Deliberately NOT enabled: on the source Pi it must stay
# disabled (first_boot.sh would wipe WiFi creds + MB state); only
# prepare_for_cloning.sh enables it, and restore/first_boot re-disable.
echo "Step 1.65: Installing first-boot service unit (disabled)..."
# The unit reached ${PI_DIR}/systemd/ in Step 1.56 (it used to be staged
# via /tmp because a root-owned /opt copy made rsync exit 23; Step 0.9's
# chown has normalized that ownership since).
ssh "${PI_HOST}" "sudo bash ${CONVERGE_UNITS} --only magic-first-boot.service" \
    | sed 's/^/  /'
echo "  ✓ First-boot service unit installed (stays disabled until cloning)"
echo ""

# Step 1.66: Install + ENABLE the USB-gadget network unit.
#
# This is the one piece of USB-C gadget mode that nothing ever installed.
# Everything else was already in place on the production box and would have
# shipped: the dwc2 peripheral overlay under [all] in config.txt,
# modules-load=dwc2,g_ether in cmdline.txt, the whole g_ether/libcomposite
# stack loaded, usb0 present, and dnsmasq enabled with a usb0.conf ready to
# hand out leases. All of it inert, because usb0 never got an address and was
# never brought up — so the interface sat DOWN forever and the documented
# "plug in a USB-C cable and reach the box at 10.55.0.1:5000" flow simply did
# not work. The unit existed in the repo; the only caller was an operator
# manually running setup_usb_gadget.sh, which no provisioning path invoked.
#
# Installed HERE rather than in setup_services.sh on purpose: that script only
# runs when a customer provisions the Media Browser's VPN, so a games-and-
# videos owner would never get it. Gadget mode is base platform, not an
# add-on.
#
# ENABLED, unlike magic-first-boot above: it is safe on the source box and on
# every unit. The unit is BindsTo= the usb0 device, so with no cable plugged
# in it just sits inactive; dnsmasq's usb0.conf uses bind-dynamic with
# interface=usb0 + except-interface=lo, so it serves DHCP and the catch-all
# "any hostname → 10.55.0.1" DNS on usb0 alone and never touches Wi-Fi DNS.
#
# Why it matters commercially: measured on this hardware, Wi-Fi to the box
# runs about 8 MB/s. USB 2.0 gadget gives roughly 25-35 MB/s, so uploading a
# video or a playlist pack over the power cable is several times faster than
# over the network, and needs no network at all.
echo "Step 1.66: Installing USB-gadget network unit..."
# shellcheck disable=SC2087  # deliberate: ${CONVERGE_UNITS} expands on THIS side
ssh "${PI_HOST}" bash <<EOF
sudo bash ${CONVERGE_UNITS} --only usb-gadget-network.service || exit 1
sudo systemctl enable usb-gadget-network.service 2>/dev/null || true
# Bring it up now if usb0 already exists, so the box does not need a reboot
# to gain the feature. Harmless when the address is already assigned.
if [ -e /sys/class/net/usb0 ]; then
    sudo systemctl start usb-gadget-network.service 2>/dev/null || true
fi
EOF
echo "  ✓ USB-gadget network unit installed + enabled (usb0 -> 10.55.0.1)"
echo ""

# Step 1.67: Network hardening (any-Wi-Fi posture). Base platform, same
# rationale as the USB gadget above: a games-only box needs to survive a
# hostile home router exactly as much as a Movies box, and setup_services
# only runs when a VPN is provisioned. The script is idempotent and never
# drops the active connection (runtime changes are reapply-in-place).
echo "Step 1.67: Installing network hardening (IPv6 off + public-DNS-first)..."
ssh "${PI_HOST}" "sudo ${PI_DIR}/magic_dingus_box_cpp/scripts/setup_network_hardening.sh" \
    | sed 's/^/  /'
echo "  ✓ network hardening installed (conf.d default + dispatcher + profiles repaired)"
echo ""

# Step 1.68: playback memory posture (2026-08-11 stutter fix, box-side
# half). Idempotent; on a box whose cmdline gains the cgroup flags here
# the script prints REBOOT_REQUIRED and the posture arms on the next
# reboot — deploys never power-cycle the box themselves.
#
# This also installs + enables magic-dingus-audio.service (PulseAudio in
# its own unit) and the kiosk drop-in that orders the kiosk after it —
# setup_memory_tuning.sh calls setup_audio_service.sh, so the OTA path
# and this one share one installer. Nothing is started here: the kiosk
# restart below (or after --build) stops the old kiosk, taking its
# kiosk-cgroup PulseAudio with it, and its start pulls the audio unit in.
echo "Step 1.68: Converging playback memory posture (MemoryLow + zram + cgroup cmdline + audio unit)..."
ssh "${PI_HOST}" "sudo ${PI_DIR}/magic_dingus_box_cpp/scripts/setup_memory_tuning.sh" \
    | sed 's/^/  /'
if ssh "${PI_HOST}" "systemctl is-enabled --quiet magic-dingus-audio.service"; then
    echo "  ✓ memory posture converged; magic-dingus-audio.service enabled"
else
    echo "  ⚠ memory posture converged, but magic-dingus-audio.service is NOT enabled —"
    echo "    the kiosk falls back to starting PulseAudio itself (init_audio.sh legacy path)"
fi
echo ""

# Step 1.69: OTA power-loss recovery unit. update.sh also installs it at
# the start of every OTA; installing it here means a freshly provisioned
# box (and every golden image cut from it) already has it.
echo "Step 1.69: Installing OTA power-loss recovery unit..."
ssh "${PI_HOST}" "sudo bash ${PI_DIR}/magic_dingus_box_cpp/scripts/setup_ota_recovery.sh" \
    | sed 's/^/  /'
echo "  ✓ OTA recovery unit installed"
echo ""

# Step 1.7: Install C++ App Service (unit synced by Step 1 with the rest of
# magic_dingus_box_cpp/; installed from there, never staged elsewhere)
echo "Step 1.7: Installing C++ App Service..."

# Restart policy:
#   - If --build is set: SKIP the restart here (Step 3 hasn't run yet, the
#     binary on disk is the OLD one). Restart happens at end of script
#     after the new binary is built. This was a recurring footgun where
#     the kiosk got restarted against the OLD binary while the build
#     replaced the file on disk, leaving the new binary stranded until
#     a manual restart.
#   - Otherwise (no --build, just a sync): restart in place if a binary
#     exists. Same first-deploy guard as before — we only restart if
#     /opt/magic_dingus_box/.../build/magic_dingus_box_cpp is executable,
#     so a sync-without-build doesn't crash the unit into a failed state.
# Restart the kiosk the careful way: stop, WAIT for the process to actually
# exit, then start and confirm it came up.
#
# `systemctl restart` is not safe here. The kiosk holds DRM master and an
# exclusive grab on every input device (and, before magic-dingus-audio
# existed, a PulseAudio child); systemd's stop
# can return before all of that is released, so the replacement instance races
# the corpse of the old one and dies. Worse, Restart=always then retries
# immediately, trips systemd's start-rate limiter, and the unit latches into
# "start request repeated too quickly" — at which point the box stays down even
# after you put a known-good binary back, until someone runs `reset-failed`.
# That is exactly how a 2026-07-29 deploy turned a fixable crash into a
# confusing outage, and it also made a healthy binary look broken.
#
# So: stop, poll for inactive, settle, clear any latched failure, start, then
# poll for active and surface the journal if it did not make it.
# shellcheck disable=SC2016  # single-quoted on purpose: runs on the Pi; only PI_DIR is spliced in here
RESTART_CMD='if [ -x "'"${PI_DIR}"'/magic_dingus_box_cpp/build/magic_dingus_box_cpp" ]; then
    sudo systemctl stop magic-dingus-box-cpp.service 2>/dev/null || true
    for i in $(seq 1 30); do
        systemctl is-active --quiet magic-dingus-box-cpp.service || break
        sleep 0.5
    done
    sleep 2                                    # let DRM/PulseAudio teardown finish
    sudo systemctl reset-failed magic-dingus-box-cpp.service 2>/dev/null || true
    sudo systemctl start magic-dingus-box-cpp.service 2>/dev/null || true
    for i in $(seq 1 60); do
        if systemctl is-active --quiet magic-dingus-box-cpp.service; then
            echo "  Restarted kiosk — service active"
            exit 0
        fi
        sleep 0.5
    done
    echo "  ✗ Kiosk did NOT come back up. Last journal lines:"
    journalctl -u magic-dingus-box-cpp.service --no-pager -n 20 2>&1 | tail -20
    echo "  The previous binary is still in build/ only if you saved one;"
    echo "  otherwise re-deploy a known-good revision with --clean."
    exit 1
else
    echo "  Skipping kiosk restart (binary not yet built — run with --build to compile)"
fi'
# shellcheck disable=SC2087  # deliberate: ${PI_DIR} expands on THIS side
ssh "${PI_HOST}" bash <<EOF
sudo bash ${CONVERGE_UNITS} --only magic-dingus-box-cpp.service || exit 1
sudo systemctl enable magic-dingus-box-cpp.service
EOF
if [ "$BUILD" = true ]; then
    echo "  Deferring kiosk restart until after build completes"
else
    ssh "${PI_HOST}" "${RESTART_CMD}"
fi
echo "  ✓ C++ App Service installed"
echo ""

# Step 1.7b: Install CPU Performance Governor Service
echo "Step 1.7b: Installing CPU Performance Governor Service..."
# shellcheck disable=SC2087  # deliberate: ${CONVERGE_UNITS} expands on THIS side
ssh "${PI_HOST}" bash <<EOF
sudo bash ${CONVERGE_UNITS} --only magic-cpu-performance.service || exit 1
sudo systemctl enable magic-cpu-performance.service
sudo systemctl start magic-cpu-performance.service
EOF
echo "  ✓ CPU Performance Governor Service installed"
echo ""

# Step 1.7c: Install Media Browser services unit (if --media-browser)
#
# Note: the services/ directory itself (compose file + .env template)
# is synced unconditionally in Step 1.58 — it's deployed code and must
# stay current on every build. This step only handles the one-time
# provisioning bits (systemd unit + setup_services.sh) that gate on
# --media-browser.
if [ "${MEDIA_BROWSER:-false}" = "true" ]; then
    echo "Step 1.7c: Installing Media Browser services..."

    # Unit and setup_services.sh were synced by Step 1. setup_services.sh
    # runs from the tree: it reads data/ fixtures and the unit dirs next to
    # it (a /tmp copy, which this step used to stage, found neither).
    ssh "${PI_HOST}" "sudo bash ${CONVERGE_UNITS} --only magic-dingus-services.service &&
                      sudo systemctl enable magic-dingus-services.service"

    echo "  ✓ Services unit installed and enabled"
    echo "  → To initialize services, run on the Pi: sudo ${PI_DIR}/magic_dingus_box_cpp/scripts/setup_services.sh"
fi
echo ""

# Step 1.8: Install Local Cores (skip if dir not present in source tree)
if [ -d "${CPP_DIR}/libretro_cores" ]; then
    echo "Step 1.8: Installing Local Cores..."
    ssh "${PI_HOST}" "mkdir -p /home/magic/.config/retroarch/cores"
    rsync -avz --checksum \
        "${CPP_DIR}/libretro_cores/" \
        "${PI_HOST}:/home/magic/.config/retroarch/cores/"
    echo "  ✓ Local cores installed"
else
    echo "Step 1.8: Skipping local cores (source dir absent; use --cores to install from apt)"
fi
echo ""

# Step 2: Download stb_truetype.h (always update to ensure it's the real file)
echo "Step 2: Ensuring stb_truetype.h is present..."
# shellcheck disable=SC2087  # deliberate: ${PI_DIR} expands on THIS side
ssh "${PI_HOST}" bash <<EOF
cd ${PI_DIR}/magic_dingus_box_cpp/src/ui

# Check if file is just a placeholder (contains "Placeholder")
if [ -f stb_truetype.h ] && grep -q "Placeholder" stb_truetype.h 2>/dev/null; then
    echo "  Placeholder file detected, downloading real stb_truetype.h..."
    rm -f stb_truetype.h
fi

# Download if missing or if download failed before
if [ ! -f stb_truetype.h ] || [ ! -s stb_truetype.h ]; then
    echo "  Downloading stb_truetype.h..."
    wget -q https://raw.githubusercontent.com/nothings/stb/master/stb_truetype.h -O stb_truetype.h
    if [ \$? -eq 0 ] && [ -s stb_truetype.h ]; then
        echo "  ✓ stb_truetype.h downloaded"
    else
        echo "  ✗ Failed to download stb_truetype.h"
        exit 1
    fi
else
    echo "  ✓ stb_truetype.h already exists"
fi
EOF
echo ""

# Step 3: Build (if requested)
if [ "$BUILD" = true ]; then
    echo "Step 3: Building on Pi..."
    ssh "${PI_HOST}" PI_DIR="${PI_DIR}" MEDIA_BROWSER="${MEDIA_BROWSER}" FORCE_CLEAN="${FORCE_CLEAN}" MAKE_JOBS="${MAKE_JOBS:-}" bash <<'BUILDEOF'
set -e
cd "${PI_DIR}/magic_dingus_box_cpp"

# Check and install dependencies
echo "  Checking dependencies..."
MISSING_DEPS=()

# Map pkg-config names to apt package names (must match install_deps.sh —
# tests/local/system_deps_parity.bats checks it)
declare -A PKG_MAP=(
    ["libdrm"]="libdrm-dev"
    ["gbm"]="libgbm-dev"
    ["egl"]="libegl-dev"
    ["glesv2"]="libgles2-mesa-dev"
    ["libevdev"]="libevdev-dev"
    ["libgpiod"]="libgpiod-dev"
    ["yaml-cpp"]="libyaml-cpp-dev"
    ["jsoncpp"]="libjsoncpp-dev"
    ["libtorrent-rasterbar"]="libtorrent-rasterbar-dev"
    ["sqlite3"]="libsqlite3-dev"
    ["libcurl"]="libcurl4-openssl-dev"
    ["libsystemd"]="libsystemd-dev"
)

# Base dependency set. libsystemd is here because it is load-bearing even
# though CMake only auto-detects it: without it sd_notify compiles out and
# systemd kills the healthy Type=notify kiosk (v1.7.2). pugixml was dropped —
# nothing links it (install_deps.sh / README agree).
CHECK_PKGS=(libdrm gbm egl glesv2 libevdev libgpiod yaml-cpp jsoncpp libsystemd)

# Add Media Browser deps when requested. Boost (CMake REQUIRED) has no
# pkg-config file; libtorrent-rasterbar-dev pulls its headers in.
if [ "${MEDIA_BROWSER}" = "true" ]; then
    CHECK_PKGS+=(libtorrent-rasterbar sqlite3 libcurl)
fi

# Check each dependency
for pkg in "${CHECK_PKGS[@]}"; do
    if ! pkg-config --exists "$pkg" 2>/dev/null; then
        MISSING_DEPS+=("${PKG_MAP[$pkg]}")
    fi
done

if [ ${#MISSING_DEPS[@]} -gt 0 ]; then
    echo "  Installing missing dependencies: ${MISSING_DEPS[*]}"
    sudo apt update -qq
    sudo apt install -y "${MISSING_DEPS[@]}"
    echo "  ✓ Dependencies installed"
else
    echo "  ✓ All dependencies present"
fi

# Determine CMake flags
CMAKE_FLAGS=""
if [ "${MEDIA_BROWSER}" = "true" ]; then
    CMAKE_FLAGS="-DENABLE_MEDIA_BROWSER=ON"
    echo "  Media Browser: ENABLED"
fi

# ── Stale-object guard ───────────────────────────────────────────────────────
# build/ is deliberately excluded from this script's rsync, so it is a
# long-lived directory that outlives many source trees — including branch
# switches. Incremental make is not safe across a change that alters a struct
# layout: objects compiled against the old header link happily against objects
# compiled against the new one, and the resulting ODR violation corrupts the
# heap. It does not fail to build; it segfaults at runtime in an unrelated
# destructor, which is a genuinely awful thing to debug.
#
# This bit us for real on 2026-07-29: a deploy left 13 objects compiled hours
# before the headers they transitively depend on (input_manager.h had gained
# members), and the kiosk SEGV'd on startup inside std::vector<std::string>'s
# destructor. A clean rebuild fixed it outright.
#
# So: fingerprint every header plus CMakeLists.txt (contents AND the file list,
# so additions/removals/renames register too) and wipe build/ whenever it
# moves. .cpp-only edits — the common case — still build incrementally.
build_fingerprint() {
    {
        find src -type f \( -name '*.h' -o -name '*.hpp' \) | LC_ALL=C sort
        find src -type f \( -name '*.h' -o -name '*.hpp' \) -print0 \
            | LC_ALL=C sort -z | xargs -0 cat
        cat CMakeLists.txt
    } 2>/dev/null | md5sum | cut -d' ' -f1
}

FINGERPRINT_FILE="build/.mdb_build_fingerprint"
NEW_FINGERPRINT="$(build_fingerprint)"
OLD_FINGERPRINT="$(cat "$FINGERPRINT_FILE" 2>/dev/null || true)"

# Never `rm -rf build`: build/ is the running kiosk's systemd
# WorkingDirectory= and this deploy keeps the OLD kiosk up until the new
# build finishes. 2026-11-13: deleting it made the kiosk's next relative-path
# lookup fail with "cannot get current path" and abort it, and systemd could
# not exec the missing binary for 13 minutes (no picture). Move it aside
# instead — the renamed directory is the same inode, so the old kiosk's cwd
# (and ../data/... relative to it) stays valid; Step 3b deletes it once the
# new kiosk is confirmed active.
KIOSK_PID="$(systemctl show -p MainPID --value magic-dingus-box-cpp.service 2>/dev/null || true)"
KIOSK_CWD=""
SWEEP_OK=1
if [ "${KIOSK_PID:-0}" -gt 0 ] 2>/dev/null; then
    KIOSK_CWD="$(sudo -n readlink "/proc/${KIOSK_PID}/cwd" 2>/dev/null || true)"
    KIOSK_CWD="${KIOSK_CWD% (deleted)}"
    # A live kiosk whose cwd we cannot read might be standing in a leftover:
    # fail CLOSED and sweep nothing.
    [ -n "$KIOSK_CWD" ] || SWEEP_OK=0
fi
# Sweep leftovers from earlier deploys (e.g. one whose build failed), but
# never the one the running kiosk is still standing in.
for old_prev in build.prev*; do
    [ "$SWEEP_OK" = 1 ] || break
    [ -d "$old_prev" ] || continue
    [ "$(cd "$old_prev" && pwd -P)" = "$KIOSK_CWD" ] && continue
    rm -rf "$old_prev" || true
done
move_build_aside() {
    mv build "build.prev.$(date +%s)"
}

if [ "${FORCE_CLEAN}" = "true" ]; then
    echo "  Clean build requested (--clean) — moving build/ aside"
    [ -d build ] && move_build_aside
elif [ -d build ] && [ "$NEW_FINGERPRINT" != "$OLD_FINGERPRINT" ]; then
    echo "  Headers or CMakeLists.txt changed since the last build here."
    echo "  Moving build/ aside — incremental linking across a layout change"
    echo "  produces a binary that builds fine and crashes at runtime."
    move_build_aside
fi

# Build
echo "  Running cmake ${CMAKE_FLAGS}..."
mkdir -p build
cd build

# Always run cmake to ensure it's up to date
if ! cmake .. ${CMAKE_FLAGS}; then
    echo "  ✗ CMake configuration failed!"
    exit 1
fi

echo "  Compiling..."
# Parallelism is bounded by RAM, not by board model. -j4 OOMs the 1.5 GB
# Pi 4B — the OOM killer takes a cc1plus mid-build and it presents as a
# random compiler crash (update.sh:146 learned this and dropped to -j2).
#
# Keying that off the model was almost right and quietly wrong: the 2 GB
# Pi 5 fell into the "roomy" branch, but it runs the kiosk and six Docker
# containers alongside the build, and a -j4 deploy measured 688 MB into
# swap with ~30 MB free (2026-08-02). It survived on swap, but that is SD
# card thrash and one unlucky allocation away from the OOM killer taking
# the live kiosk. Memory is the axis that actually predicts this, and it
# covers every variant — 1.5 GB Pi 4B, 2 GB Pi 5, and an 8 GB Pi 5 that
# genuinely can afford -j4 — without a table of board names to maintain.
#
# Each cc1plus peaked at ~430 MB on this tree, so budget ~600 MB/job and
# leave 512 MB for the running kiosk and containers.
MEM_KB=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || echo 0)
if [ "${MAKE_JOBS:-}" ]; then
    BUILD_JOBS="${MAKE_JOBS}"
    echo "  (MAKE_JOBS override — building with -j${BUILD_JOBS})"
elif [ "${MEM_KB}" -ge 4194304 ]; then      # >= 4 GB
    BUILD_JOBS=4
elif [ "${MEM_KB}" -gt 0 ]; then
    BUILD_JOBS=2
    echo "  (${MEM_KB} kB RAM — building with -j2 to stay out of swap)"
else
    # /proc/meminfo unreadable: assume the tightest supported board.
    BUILD_JOBS=2
    echo "  (could not read MemTotal — defaulting to -j2)"
fi
if ! make -j${BUILD_JOBS}; then
    echo "  ✗ Build failed!"
    exit 1
fi

# Only record the fingerprint after a SUCCESSFUL build, so a failed or
# interrupted build re-cleans next time instead of trusting a partial tree.
printf '%s\n' "$NEW_FINGERPRINT" > .mdb_build_fingerprint

echo "  ✓ Build complete"
if [ "${MEDIA_BROWSER}" = "true" ]; then
    echo "  Artifacts:"
    ls -la test_media_browser test_media_browser_unit 2>/dev/null | awk '{print "    " $NF " (" $5 " bytes)"}'
fi
BUILDEOF
    echo ""

    # Step 3b: Now that the new binary is on disk, restart the kiosk so it
    # actually runs. Deferred from Step 1.7 to avoid the prior bug where
    # the kiosk was restarted against the OLD binary, then the build
    # replaced the file but the running process didn't pick it up.
    echo "Step 3b: Restarting kiosk service to pick up the new binary..."
    ssh "${PI_HOST}" "${RESTART_CMD}"
    # The new kiosk is active and running from build/, so any build.prev*
    # directories moved aside by the build step are no longer anyone's cwd.
    # Skip any directory the kiosk is somehow still standing in; never fail a
    # deploy over cleanup after a good restart.
    ssh "${PI_HOST}" PI_DIR="${PI_DIR}" bash <<'CLEANEOF' || true
cd "${PI_DIR}/magic_dingus_box_cpp" || exit 0
pid="$(systemctl show -p MainPID --value magic-dingus-box-cpp.service 2>/dev/null || true)"
cwd="$(sudo -n readlink "/proc/${pid:-0}/cwd" 2>/dev/null || true)"
cwd="${cwd% (deleted)}"
for d in build.prev*; do
    [ -d "$d" ] || continue
    [ "$(cd "$d" && pwd -P)" = "$cwd" ] && continue
    rm -rf "$d" || true
done
CLEANEOF
    echo ""
fi

# Step 3.5: Install RetroArch cores (if requested)
if [ "$INSTALL_CORES" = true ]; then
    echo "Step 3.5: Installing RetroArch cores on Pi..."

    # Run the core installation using the script inside the C++ project
    ssh "${PI_HOST}" PI_DIR="${PI_DIR}" bash <<'CORESEOF'
set -e
cd "${PI_DIR}/magic_dingus_box_cpp"

echo "  Installing RetroArch and cores..."
# Install RetroArch first
sudo apt update -qq
sudo apt install -y retroarch

# Run the consolidated core installer
echo "  Running core installer..."
chmod +x scripts/install_cores.sh
if sudo scripts/install_cores.sh; then
    echo "  ✓ Cores installed successfully"
else
    echo "  ✗ Core installation failed"
    exit 1
fi

echo "  ✓ Core installation complete"
CORESEOF
    echo ""
fi

# Step 4: Test (if requested)
if [ "$TEST" = true ]; then
    echo "Step 4: Testing on Pi..."
    echo "  Note: This will start the app. Press Ctrl+C in the SSH session to stop."
    echo ""
    ssh -t "${PI_HOST}" PI_DIR="${PI_DIR}" bash <<'TESTEOF'
cd "${PI_DIR}/magic_dingus_box_cpp/build"
if [ ! -f magic_dingus_box_cpp ]; then
    echo "ERROR: Executable not found. Build may have failed."
    exit 1
fi

echo "Starting app (run as root for DRM access)..."
sudo ./magic_dingus_box_cpp
TESTEOF
    echo ""
fi

# Step 5: Setup USB Gadget (if requested)
if [ "$SETUP_USB_GADGET" = true ]; then
    echo "Step 5: Setting up USB Ethernet Gadget mode..."
    echo ""
    echo "  This enables direct laptop-to-Pi USB connections for faster uploads."
    echo "  The Pi needs a reboot the first time gadget mode is enabled."
    echo ""

    # The gadget itself (dwc2 overlay + g_ether), then the current USB-C
    # design: usb-gadget-network.service (10.55.0.1 on usb0, installed by
    # Step 1.66 on every deploy) + dnsmasq's usb0.conf (DHCP 10.55.0.10-100
    # and the catch-all DNS behind http://dingus.box) + the port-80
    # redirect. Until 2026-10 this step wrote a systemd-networkd
    # 10-usb-gadget.network instead (192.168.7.1, DHCPServer=yes,
    # EmitDNS=no): a second DHCP server on usb0 that handed laptops a lease
    # with no DNS, so dingus.box never resolved on any box that ran it.
    # setup_usb_gadget_dns.sh installs the current design and moves that
    # file aside (setup_memory_tuning.sh retires it on every other path).
    ssh "${PI_HOST}" PI_DIR="${PI_DIR}" bash <<'USBEOF'
set -e
sudo bash -c '
set -e

echo "=== Setting up USB Ethernet Gadget Mode ==="

# Detect config.txt location
if [ -f /boot/firmware/config.txt ]; then
    CONFIG_TXT="/boot/firmware/config.txt"
elif [ -f /boot/config.txt ]; then
    CONFIG_TXT="/boot/config.txt"
else
    echo "ERROR: Cannot find config.txt"
    exit 1
fi

# Enable dwc2 overlay
if ! grep -q "^dtoverlay=dwc2" "$CONFIG_TXT"; then
    if grep -q "^\[all\]" "$CONFIG_TXT"; then
        sed -i "/^\[all\]/a dtoverlay=dwc2" "$CONFIG_TXT"
    else
        echo "dtoverlay=dwc2" >> "$CONFIG_TXT"
    fi
    echo "  ✓ Enabled dwc2 overlay"
else
    echo "  ✓ dwc2 overlay already enabled"
fi

# Add kernel modules
if ! grep -q "^dwc2" /etc/modules; then
    echo "dwc2" >> /etc/modules
    echo "  ✓ Added dwc2 module"
fi

if ! grep -q "^g_ether" /etc/modules; then
    echo "g_ether" >> /etc/modules
    echo "  ✓ Added g_ether module"
fi
'
sudo bash "${PI_DIR}/magic_dingus_box_cpp/scripts/setup_usb_gadget_dns.sh"
echo ""
echo "=== USB Gadget Setup Complete ==="
USBEOF

    echo ""
    echo "  ✓ USB Ethernet Gadget mode configured"
    echo ""
    echo "  ⚠️  If gadget mode was just enabled, REBOOT to activate it: ssh ${PI_HOST} sudo reboot"
    echo ""
fi

echo "=== Deployment Complete ==="
echo ""

if [ "$SETUP_USB_GADGET" = true ]; then
    echo "🔌 USB Ethernet Gadget mode configured!"
    echo ""
    echo "   After rebooting the Pi (only needed the first time):"
    echo "   1. Connect USB-C cable from laptop to Pi"
    echo "   2. Wait 5-10 seconds"
    echo "   3. Open browser to: http://10.55.0.1"
    echo "      (http://dingus.box also works when the laptop's Wi-Fi is off —"
    echo "       macOS sends name lookups through Wi-Fi first)"
    echo ""
    echo "   WiFi access continues to work at: http://<hostname>.local:5000"
    echo ""
fi

if [ "$INSTALL_CORES" = true ]; then
    echo "🎮 RetroArch cores pre-installed! Your games will launch immediately."
    echo ""
    echo "Game readiness status:"
    echo "  ✓ NES: nestopia_libretro.so"
    echo "  ✓ N64: mupen64plus-next_libretro.so"
    echo "  ✓ PS1: pcsx_rearmed_libretro.so"
    echo ""
fi

if [ "$BUILD" = false ]; then
    echo "Next steps:"
    echo "  1. SSH to Pi: ssh ${PI_HOST}"
    echo "  2. Build: cd ${PI_DIR}/magic_dingus_box_cpp && mkdir -p build && cd build && cmake .. && make -j2"
    echo "  3. Test: sudo ./magic_dingus_box_cpp"
fi
if [ "$TEST" = false ] && [ "$BUILD" = true ] && [ "$INSTALL_CORES" = false ]; then
    echo "Next steps:"
    echo "  1. SSH to Pi: ssh ${PI_HOST}"
    echo "  2. Test: cd ${PI_DIR}/magic_dingus_box_cpp/build && sudo ./magic_dingus_box_cpp"
fi
