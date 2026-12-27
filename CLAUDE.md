# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

Magic Dingus Box is a retro gaming and video playback kiosk for Raspberry Pi 4B and Raspberry Pi 5. The board is detected at runtime (`src/platform/platform_profile.{h,cpp}` reads `/proc/device-tree/model`); audio sinks, the GPIO header chip, and video-decode expectations all resolve dynamically — never hardcode Pi 4 sink names, `/dev/gpiochip0`, or `v4l2h264dec` availability. ONE golden image serves both boards: `PlatformProfile::unsupported_game_systems` + `PlaylistLoader::filter_for_platform` hide Pi 5-only systems (N64, Dreamcast) on a Pi 4B, `first_boot.sh` prunes their ROMs from Pi 4 clones, and `config.txt` uses `[pi4]`/`[pi5]` conditional sections — see `scripts/golden_image/CLONING.md` "One image, two boards". It consists of:

1. **C++ Kiosk Engine** (`magic_dingus_box_cpp/`) - Primary application using DRM/KMS for true kiosk mode with direct GPU access, no X11/Wayland
2. **Python Web Admin** (`magic_dingus_box/web/`) - Flask-based remote playlist/content management interface

## Dual-board contract (Pi 4B + Pi 5) — read before adding ANY feature

Units of BOTH board types are sold from ONE golden image and update from
ONE release artifact. Every change must compile for and run on both. The
rules, each earned by a real bug:

1. **Board differences resolve at RUNTIME, never at compile time.**
   `platform::PlatformProfile` (detected once from
   `/proc/device-tree/model`) is the only legitimate branch point. Never
   `#ifdef` a board, never hardcode a sink name, GPIO chip path, decoder
   element, or clock. If your feature needs a per-board value, add a
   field to `PlatformProfile` with explicit values for Pi4 / Pi5 /
   Unknown + unit tests in `tests/platform/` (pure logic — they run on
   the Mac).
2. **A Pi 5-only feature needs a gate, not an assumption.** Game systems:
   add the token to the Pi 4 profile's `unsupported_game_systems` (the
   kiosk menu filter), add the content paths to `first_boot.sh` Step 6e
   (Pi 4 disk pruning), and remember the OTA playlist sync's
   content-existence gate keeps the playlist off boxes without the ROMs.
   Other feature classes: branch on `profile.model` and make sure the
   Unknown (dev-machine) path does something sane. The Tube CRT engine
   is one: its gate is `PlatformProfile::tube_crt_engine` (Pi 5 true,
   Pi 4B false, Unknown true; a POLICY field, so `MDB_PLATFORM_POLICY_OVERRIDE=pi4`
   closes it), read only through `app::tube_offered(state)` — a Pi 4B
   never offers Tube, and a saved Tube draws as Enhanced there.
3. **The performance envelope is the Pi 4B's.** 1.5 GB RAM (`make -j2`
   on-Pi builds), hardware H.264 decode but NO spare CPU for software
   codecs, emulation ceiling = PS1 (N64/Dreamcast are gated OFF).
   The Pi 5 (2 GB, software-decodes everything comfortably, runs
   N64/DC) is the roomy target — if it fits the Pi 4, it fits both.
4. **New system dependencies go in THREE places or they will bite:**
   `magic_dingus_box_cpp/scripts/install_deps.sh` (on-Pi builds), the apt list in
   `.github/workflows/release.yml` (the CI release binary), and the
   README dependency list. An OPTIONAL CMake dep that silently changes
   runtime behavior is a trap — libsystemd being absent in CI compiled
   out sd_notify and made systemd kill a perfectly healthy binary on
   every box (caught live, v1.7.2). If a capability is load-bearing,
   either make the dep REQUIRED or add a release-blocking `strings`
   assertion to the workflow next to the existing ones (aarch64,
   READY=1, prowlarr, HAVE_GPIOD, /connect?code=, TUBE_GLSL_TABLE_V1 —
   the Tube shaders embedded — and the REFUSAL of any binary containing
   "TUBE PREVIEW BUILD", the marker of the TEST-ONLY `MDB_TUBE_PREVIEW`
   builds that existed before the Tube engine was switched on; the option
   is gone and the refusal stays, against an old preview binary). The same
   checks run on every push in test-local.yml's `kiosk-build` job.
   `tests/local/system_deps_parity.bats` enforces this for build-time
   (`-dev`) packages: install_deps.sh, release.yml, the `kiosk-build`
   job and `dev/pisim/Dockerfile` must install the same set; every
   `pkg_check_modules`/`find_package` in CMakeLists.txt (optional ones
   included) needs a row in its `MODULE_MAP` (module → Trixie `-dev`
   package → README name), and a `-dev` package nothing in CMake asks
   for fails it. `deploy_cpp.sh`'s `PKG_MAP` must agree with the map.
   Deliberate differences go in its commented `DRIFT_ALLOWLIST`.
   Runtime packages (`gstreamer1.0-plugins-*`, ...) are not compared.
5. **`config.txt` model-specific settings live under `[pi4]` / `[pi5]`
   conditional sections, never `[all]`.** Current split: `[pi5]` has
   `v3d_freq=1000` + `kernel=kernel8.img` (4 KB pages — flycast dies
   without it); `[pi4]` has `gpu_mem=76`.
6. **OS floor is Trixie (Debian 13) on both boards** — libgpiod 2.x API
   and the CI binary's glibc. Anything older can neither build nor run
   the kiosk (v1.6.4 was the last Bookworm release).
7. **Before a release that touches the platform layer**, run the Mac
   suites (all 9 with Media Browser ON, 8 with it OFF), and validate on real hardware of BOTH boards when the
   change plausibly differs between them — the sd_notify failure was
   invisible in every off-Pi test.

Full background: `scripts/golden_image/CLONING.md` "One image, two
boards" and `OTA_UPDATE_GUARANTEES.md`.

### Platform policy override (TEST-ONLY, pre-release rehearsal)

`MDB_PLATFORM_POLICY_OVERRIDE=pi4` makes a **Pi 5** run the Pi 4B's
SOFTWARE POLICIES while keeping its real HARDWARE facts — it exists only
to rehearse Pi 4B logic before Pi 4B hardware is on the bench. Never
ship or clone a box with it set: **`verify_box.sh` FAILS** while it is
present in either unit's Environment, `services/.env`, a running
process's environment, or `kiosk_status.json`.

- **What switches** (the POLICY rows of the classification table in
  `platform_profile.h`): N64/Dreamcast systems + cores hidden, the Tube
  CRT engine not offered, 64 MB poster budget,
  `pause_services_during_movie=true` /
  `trickle_torrents_during_video=false` (so `service_quiet_mode()` is
  always FullPause), movie-channel codecs restricted to `x264` / `h264` /
  `avc` when known, and in the web admin one concurrent transcode with
  the ultrafast/CRF 28 encoder tier. **What stays real:** model, GPIO
  chip, analog-audio availability, rotary pulse rate, and everything
  probed outside the profile (decoders, sinks, page size, DRM/Vulkan).
- **Not covered:** board-gated *setup-time* writes — `setup_services.sh`'s
  Pi 4B preferred-size quality definitions and `first_boot.sh`'s Pi 4 ROM
  pruning still key on the real device tree (they persist state that
  would outlive the rehearsal).
- Only the exact value `pi4` is honored, only on a Pi 5; any other value
  (or a Pi 4B / unknown board) is ignored with a WARN. Active state logs
  one WARN `PLATFORM POLICY OVERRIDE ACTIVE: running Pi 4B policies on
  <model>` and publishes `"platform_policy_override": "pi4"` in
  `kiosk_status.json` (null otherwise).
- The kiosk and the web admin each read their OWN unit environment, so
  set it in BOTH:
  ```bash
  # enable
  for u in magic-dingus-box-cpp magic-dingus-web; do
    sudo mkdir -p /etc/systemd/system/$u.service.d
    printf '[Service]\nEnvironment=MDB_PLATFORM_POLICY_OVERRIDE=pi4\n' \
      | sudo tee /etc/systemd/system/$u.service.d/zz-policy-override.conf
  done
  sudo systemctl daemon-reload
  sudo systemctl restart magic-dingus-web magic-dingus-box-cpp
  # (or interactively: sudo systemctl edit magic-dingus-box-cpp / magic-dingus-web)

  # disable
  sudo rm -f /etc/systemd/system/magic-dingus-{box-cpp,web}.service.d/zz-policy-override.conf
  sudo systemctl daemon-reload
  sudo systemctl restart magic-dingus-web magic-dingus-box-cpp
  ```
  Never disable it with `systemctl revert`: that deletes EVERY drop-in
  for the unit, including the memory-tuning and audio ones
  `setup_memory_tuning.sh` / `setup_audio_service.sh` installed.

## Build Commands

### C++ Build (on Pi or cross-compile)
```bash
cd magic_dingus_box_cpp
mkdir -p build && cd build
cmake ..
make -j2          # on a Pi: each cc1plus peaks near 600 MB, so -j4 pushes a
                  # 1.5 GB Pi 4B into the OOM killer and a 2 GB Pi 5 into swap
                  # while the kiosk and containers are still running.
                  # Cross-compiling on a dev machine: use -j$(nproc).
```
`deploy_cpp.sh` and `deploy_fixes.sh` pick this automatically from `MemTotal`
(>= 4 GB gets `-j4`); `MAKE_JOBS` overrides.

### Deployment (from dev machine to Pi)
```bash
# Sync code only
./magic_dingus_box_cpp/scripts/deploy_cpp.sh

# Sync + build
./magic_dingus_box_cpp/scripts/deploy_cpp.sh --build

# Sync + build + test run
./magic_dingus_box_cpp/scripts/deploy_cpp.sh --test

# Sync + build + install RetroArch cores
./magic_dingus_box_cpp/scripts/deploy_cpp.sh --cores

# Setup USB Ethernet Gadget for fast uploads
./magic_dingus_box_cpp/scripts/deploy_cpp.sh --usb-gadget
```

Environment variables: `PI_HOST` (default: `magic@magicpi.local`), `PI_DIR` (default: `/opt/magic_dingus_box`), `MEDIA_BROWSER` (default: `true` — the deploy target is the production Pi which always uses MB; set to `false` to build without it for debugging the OFF code path).

Note: rsync uses `--checksum` so file content (not mtime) determines whether to transfer. Without this, rsync's preserve-mtime default fooled cmake's incremental build into skipping rebuilds on Pi-side compilation — see commit `824ee88`.

### Running
```bash
# First-time (as root for DRM access)
sudo ./build/magic_dingus_box_cpp

# Production (add user to groups)
sudo usermod -a -G video,input $USER
# Re-login, then run without sudo
```

## Architecture

### C++ Source Structure (`magic_dingus_box_cpp/src/`)

- **`main.cpp`** - Entry point: wiring (display/GL/input/player/service clients, the hooks below) + the main loop: poll input → update state → render video → render UI → swap buffers. Playlist playback and the game hand-off live in `app/` (`playlist_playback`, `playlist_reload`, `game_handoff`) — main.cpp calls them at fixed points in the loop. **The loop pings the systemd watchdog (WatchdogSec=10), so no recurring per-frame/per-tick file WRITE may run on it**: under a big Content Manager upload the SD card is saturated and an ext4 create/rename/close waits seconds on the journal and on writeback (sampled up to ~6 s per call, 2026-10-26, 1 GB Pi 4B — five watchdog SIGABRTs in fifteen minutes from `kiosk_status.json` alone). `StatusWriter` therefore serializes on the loop and writes on its own thread (latest wins). Lowering `vm.dirty_bytes` was measured on that box and does NOT fix it — the card's own per-request latency dominates. The same pattern (build the bytes on the loop, do the file I/O on a `utils::LatestWinsWorker`, `utils/latest_wins_worker.h`) now covers the other writes that ran on the loop: `settings.json` (`SettingsPersistence::save_settings` only queues), watch history (`WatchStore`), and the phone keyboard queue's lock/read/truncate (`app/text_queue_drainer.h`). **main() ends in `_exit()`, so anything written in the background must be drained before it**: the bounded (3 s) `flush_pending_saves()` / `watch_store.flush_until()` wait just before "Shutdown complete" — a new background writer needs a line there. Deliberately still synchronous on the loop, each with a note at the site: the spdlog file sink (`utils/logger.h` — buffered, flushes on WARN+, and an async logger would lose the lines before a crash), the poke/seek marker unlinks (one per web-admin action or phone seek), and the Controller Setup wizard's profile save (once per wizard run; the operator is shown the real result). Two more, Tube-only (they run only while the Tube engine draws — a Pi 5 whose owner chose it; on every other engine and on a Pi 4B neither runs; see `tube_renderer` under `ui/`): the build guard's marker write/remove in `/dev/shm` (RAM, never the SD card; only around a shader build, never per frame in any steady state), and the bounded present-hold sleep before a held frame's flip (`utils::capped_present_hold_at`: at most `held_vblanks_at` refreshes). **Reads block too, and GStreamer state changes wait on them**: setting a playing pipeline to NULL joins the demuxer's streaming thread, which can be inside a `read()` the card holds for seconds, and starting one `open()`s the file on the calling thread. On 2026-11-15 (magicpi5, an unpaced 2.57 GB upload) the stall watchdog's channel reload sat in `stop()` past the 10 s limit and the kiosk was SIGABRTed — and a stall is exactly when a read is stuck. So **every pipeline state change, seek and volume change runs on `GstPlayer`'s control thread** (`video/pipeline_control.h`); the loop only queues them and never calls `gst_element_set_state` / `seek` / playbin's volume itself. Rules: while `GstPlayer::pipeline_busy()` the player leaves the pipeline alone (no bus drain, state poll or query; the stream was already forgotten); the renderer pulls no sample until `frames_current()` (the old stream's frames are flushed); deadlines that count from a load's return hold while busy (`PlaylistPlayback::hold_load_deadlines_while_busy`); the stop→200 ms→load settle is measured from the stop's real completion (`load_not_before`); worker-side logging goes to `std::cerr`, never spdlog (its SD-card file sink has one mutex the loop shares). `get_volume()` returns the volume last set (playbin's getter is a PulseAudio round trip). **Never query or walk the pipeline on the loop either** (2026-12-26): a position/duration query takes the object lock of nearly every element, and one held its lock for 0.8 s half a second into a film on magicpi5 — that was the 1-2 s freeze at film starts. `video/position_probe.h` asks on its own thread; the loop reads the last answer (a frame or two old) and `fire_seek()` sets the position to its target meanwhile. `dev/sd_stall_repro/run.sh --locks` holds each element's lock in turn: 17-18 of ~25 froze the loop before, none now. Only the pipeline's OWN lock still would (`gst_element_get_state` with a zero timeout). `dev/sd_stall_repro/run.sh [--ref <git-ref>]` reproduces the stall reload off the box (delayed reads on the real `GstPlayer`). A command wedged for 30 s (`video::kWedgedAfter`) makes main.cpp stop pinging the watchdog, so a deadlocked decoder or dead card still ends in a restart. The stall watchdog does not count a busy pipeline. **`utils/stall_report.h`** logs any loop iteration ≥1 s, and slow path resolution, with the thread's major page faults: `+0` = a blocking call, more = the kiosk's own pages read back from the card. Measured on magicpi5 with `dd` (2 GiB, unpaced): main was SIGABRTed, the fix ran on with a 5 s stop + 4.6 s load + 2.4 s seek absorbed by the control thread. What still holds the loop under saturation is **major page faults** (0.25–3 s each; the page-cache flood evicts the kiosk's pages) plus `load_item_media`'s bounded 200 ms settle + ≤1 s start poll — path resolution measured fast. **Kiosk journal timestamps lag 5–11 s under write saturation (journald stamps on read): use the logged durations, not timestamps** (`docs/superpowers/validation/2026-11-16-watchdog-sd-saturation.md`).
- **`media_browser/mb_host`** - `MediaBrowserHost`: the kiosk side of the Media Browser — owns the MB screens, modals and dispatcher; main.cpp's loop calls it at fixed points (unlock sequence → `handle_input` → redraw-gate inputs → `render` → `tick_watch_state`). main() keeps the service clients/stores and passes references in. Screen-to-screen hand-offs are the pure table in `media_browser/ui/mb_transition.h` (unit-tested).
- **`media_browser/mb_services`** - builds the service clients main() owns: `make_service_clients()` (Radarr/Sonarr/TMDB/Prowlarr/qBittorrent with the three-stage API-key chain `MDB_*_API_KEY` → `*_API_KEY` → `services/.env`, the Radarr/Sonarr mock fallbacks + `sonarr_configured`, Sonarr's TV path prefixes derived from the movie vars), `bootstrap_qbit_alt_limits()` (boot alt-limit rate convergence, gated on `services/.env`) and `start_vpn_health_monitor()` (Layer 3 monitor); owned crash recovery is serialized by `MovieQuietMode`. Renderer-free; the env lookup is injected so it is unit-tested on the Mac (`tests/media_browser/test_mb_services.cpp`).
- **MB screens are "spawn, drain and paint"** — decisions live beside them in Renderer-free, I/O-free units compiled into `test_media_browser_unit` (the screen `.cpp`s are kiosk-only and never reach a Mac test): `series_detail_logic.h` + `series_detail_view.h` + `../series_mutations.{h,cpp}` + `../season_delete.{h,cpp}` (SeriesDetail), `detail_logic.h` + `../movie_remove.{h,cpp}` (Detail), `browse_logic.h` + `browse_view.h` (Browse), `queue_groups.h` + `queue_view.h` (Queue), `episode_logic.h` + `still_watching.h` + `playback_view.h` (Playback). Worker bodies that do I/O take the client by reference and return an outcome struct (mockable via `SonarrMockClient` subclasses); text colors cross the boundary as `MbTone` (`mb_tone.h`), buttons/hints as `chrome::ButtonKind` / `chrome::Hint`. New decision logic goes in these units with a test, not in the screen.
- **`platform/`** - Hardware abstraction
  - `drm_display` - DRM/KMS display init, mode setting, CRTC management
  - `gbm_context` - GBM surface for EGL
  - `frame_presenter` - scan-out of each rendered frame (kiosk-only): locks the GBM front buffer, wraps it in a cached DRM framebuffer (`fb_cache.h`) and makes the DRM calls. `present()` returns false for a DROPPED frame (not on screen, never will be); main.cpp then forces the next iteration to draw (`redraw_dropped_frame`) — the redraw gate would otherwise leave that frame's content unshown. A dropped frame is also not a present for pacing: `last_present_done` stays at the last frame that was shown and `TubePacingMonitor::on_present` is not called (a held Tube frame after it is not held again; the next shown frame reads as late). A flip requested but not completed inside the budget (`true`) is a present
  - `flip_sequencer` - WHEN to SetCrtc, page-flip, wait or drop a frame (`FlipSequencer`) and which GBM buffers the kernel still has (`ScanoutBuffers`). Pure, header-only; the kernel is behind `FlipBackend`, so the real sequence runs on the Mac against a fake kernel (`tests/platform/test_flip_sequencer.cpp`). Rules: every flip carries its own never-reused token and ONLY the event with that token completes it; no flip is requested while one of ours is outstanding (take queued events, wait inside the frame's single 100 ms budget, else drop the frame — the watchdog bound); kernel EBUSY drops the frame, any other flip error is answered with SetCrtc in the same frame (the EINVAL on the first flip after a game); SetCrtc also for the first frame, 10 frames after `reset()`, and after 2 s of a flip still outstanding; a buffer goes back to the surface only when the flip that replaces it has COMPLETED. One journal line per episode (`Page flip recovered after ...`), never one per frame. Origin: until 2026-11 one timed-out flip wait left the loop one event behind for good — every other frame EBUSY + SetCrtc until the kiosk restarted (owner's Pi 5: ~110,000 an hour for ten hours; trigger: the Media Browser containers starting again after a game)
  - `egl_context` - OpenGL ES 3.0 context, swap chain
  - `input_manager` - evdev event processing, joystick/keyboard mapping, rotary encoder support. A pad with no captured profile gets an AUTOMATIC menu overlay (`set_auto_overlay_fn`, installed by main.cpp from `retroarch::standard_profile`); an overlay entry mapped to `InputAction::NONE` suppresses that code's built-in action
  - `input_device_info` - which nodes are controllers (`is_joystick_device`: a stick or hat, and NOT a touchpad / digitizer / accelerometer — mirrors the kernel joydev blacklist; a DualSense's "Motion Sensors" and "Touchpad" devices both report ABS_X and used to be opened as pads, so tilting it scrolled the menu) + `read_sysfs_input_info` (driver, bus, capability bitmaps) for the launcher
  - `bt_pairing` - Bluetooth controller pairing, pure half (Mac-tested): `PairingFlow` reads BlueZ snapshots/results and decides the next command — power on, discover, pick the strongest advertising GAMEPAD (class/icon/appearance, name only when nothing else is known; never phones/headsets), Remove a stale pairing first (a pad in pairing mode again has dropped its keys — e.g. re-paired to a PS5), stop discovery, Pair, Trust, Connect; one retry then FAILED. `BluetoothPort` is the seam
  - `bluez_worker` - the kiosk's `BluetoothPort` (sd-bus, kiosk-only): one detached thread + system-bus connection per pairing session, snapshots via GetManagedObjects every 500 ms, Pair/Connect async, a NoInputNoOutput default agent (PIN "0000" for legacy pads) for the session only. **Never blocks the render thread**: `stop()` detaches instead of joining (a wedged bluetoothd must not outlast the 10 s watchdog); sync calls capped at 5 s. Needs a running bluetoothd (`scripts/setup_bluetooth.sh`, run by `setup_memory_tuning.sh` step 1h, enables it and unblocks the radio). Trixie's BlueZ D-Bus policy lets any local user call `org.bluez`, so the `bluetooth` group membership that script also adds is only a fallback for older policies
  - `gpio_manager` - GPIO access (power button, LEDs)
- **`video/`** - Video playback (GStreamer backend)
  - `gst_player` - GStreamer pipeline management, playback control. State changes, seeks and volume run on its control thread (`pipeline_control.h`, pure + Mac-tested: coalescing, the post-stop settle, a stuck command never blocks the caller) — see the main.cpp bullet. GStreamer WARNING messages are logged at WARN with their source element, at most one per element per 5 s (`log_rate_limit.h`, cleared per load); `describe_state()` is a zero-timeout current/pending state read for the stall watchdog's log line
  - `gst_renderer` - GL texture rendering from GStreamer video frames
  - `picture_placement` - pure, header-only placement of playlist/intro video in the 4:3 area (`video::four_by_three_rect`: 960x720 at 720p, 1440x1080 at 1080p; the whole framebuffer, shown as 4:3, in CRT Native): `place_picture` crops to cover or fits inside the visible opening, all in DISPLAY aspect (pixel aspect ratio included); `picture_crop` draws a source known to be 4:3 cropped whatever is stored; `intersect` clamps a bezel opening to the 4:3 area. Unit-tested in `test_video_unit`.
- **`ui/`** - User interface
  - `renderer` - Immediate-mode 2D renderer (quads, text, alpha blending), implemented across `renderer.cpp` (core/primitives), `renderer_shaders`, `renderer_text`, `renderer_main_menu`, `renderer_channel_guide`, `renderer_settings`, `renderer_mb`, `renderer_crt` and `renderer_batch`; private shared bits in `renderer_internal.h`. Primitives inside a `Renderer::BatchScope` (the whole `render(state)` pass, the MB screen + modals, the toast) accumulate into one CPU vertex batch (`ui_batch.h`, GL side `renderer_batch.cpp`) and are submitted per texture run; every non-batched GL site in the `renderer*.cpp` files calls `flush_ui_batch()` first, so draw order is unchanged. `MDB_BATCH_UI=0` restores one draw per primitive for A/B; the journal logs UI draw calls/frame per minute.
  - `tube_renderer` (`tube_renderer.{h,cpp}`, `tube_renderer_passes.cpp`, private `tube_renderer_internal.h`; kiosk-only GL) - the Tube CRT engine's GL side: it draws what `tube::FrameDriver` decides, with the programs of the fixed table, through the scene FBO the Enhanced engine already uses; when it cannot draw a frame (not built yet, a failure, a refused input) the Enhanced composite draws that frame. Wired in `renderer.cpp` / `renderer_crt.cpp` / `main.cpp`. **A box that is not offered the engine constructs and runs none of it** (a Pi 4B; a Pi 5 under `MDB_PLATFORM_POLICY_OVERRIDE=pi4`): `main()` calls `Renderer::enable_tube()` — which constructs the `TubeRenderer` (no GL; one stat of the guard's marker) and its `FrameDriver` — once, right after the platform profile is detected, only when `app::tube_offered(state)`, and `allow_tube_builds()` (which reads `MDB_TUBE_VALIDATE`) under the same condition; the gate cannot change while the kiosk runs. The main loop's per-iteration tube block runs only under `if (app::tube_offered(state))`; elsewhere the loop reads only the block's "not drawing" defaults (`tube_now.drawing`, `tube_redraw_now.hold_present`, `tube_frame_held`, behind `if constexpr (app::kTubeRendererReady)` constructs left in place, now always true), and every Renderer tube method is a no-op on a null `tube_`. Where offered, nothing is built or drawn unless the effective engine is Tube, so on Classic and Enhanced the other engines' GL calls are what they were. Rules, each load-bearing:
    - **The build guard** (`app/tube_build_guard`, marker `/dev/shm/mdb-tube-build`): Mesa's compiler has hung for minutes inside a shader build, and the watchdog then kills the kiosk. The marker names the programs being built and stays until every one has been DRAWN through its real pass — V3D compiles the real variant at the first draw, so a program counts as built only then. A kiosk that starts and finds the marker trips the guard ("build_hung"): Tube draws as Enhanced until REBOOT (`/dev/shm` survives a kiosk restart; nothing clears a marker this process did not write). The marker is removed on a failure (a failure is not a hang), when Tube stops drawing, and by `release_gl()` — which is how a clean shutdown removes it: main.cpp's `ui_renderer.cleanup()` runs `release_tube_gl()`, and main() then ends in `_exit()`, so `~TubeRenderer` (which would also remove it) never runs. A tripped guard never writes or removes it; a write that fails part-way removes its partial file (and disarms); an open that fails touches nothing, so the guard and the recorded file stay as they were (an earlier `begin()`'s marker is still ours and `end()` still removes it), and `end()` removes the marker only while the path is still a regular file whose content is exactly what the last SUCCESSFUL `begin()` wrote (identity by content, not device + inode: ext4, tmpfs and overlayfs reuse a freed inode number at once, so a look-alike written right after our marker was removed had the same inode and was deleted on Linux, caught by CI; a file with our exact content from someone else is indistinguishable and removed, harmlessly). No program is built before `READY=1` (`Renderer::allow_tube_builds()` right after it): the intro's first-frame wait sits before READY and must not compile.
    - **The fixed program table** (`tube/tube_programs.h`, 19 programs): never build a program from an arbitrary combination of features. Measured hazard: the Pi 5's compiler hung, 4 runs of 4, on a signal program with chroma bleed AND convergence and no sharpness path (`docs/engineering/measurements/2026-11-15-tube-hang-isolation.txt`; a test pins that every signal program has the sharpness path). A program outside the table needs a hardware run of `MDB_TUBE_VALIDATE=1` (the developer switch, below) on a Pi 5 first.
    - **Pairing**: `TubeRenderer::release_gl()` is ALWAYS followed by `FrameDriver::gpu_lost()` (never `start()`: that replays the warm-up), and `start()` + `retry_builds()` run only on the first Tube frame after boot and on an engine change into Tube (the first Tube scene with `tube_engine_was_tube_` false). `release_gl()` runs on `reset_gl()` (a game), on any scene-FBO destroy (resize) and when the engine changes AWAY from Tube — nothing is held while another engine draws. When Tube stops drawing with the engine still Tube (the Media Browser took the screen) only the render targets go (`release_targets()`; at 1440x1080 about 32 MB worst case — a full-width signal, the afterglow pair and the glass — as COMPUTED in the design, `docs/superpowers/specs/2026-11-15-tube-crt-engine-design.md`, not measured); the programs stay, so the return has no build and no marker. Both start from a cleared afterglow history.
    - **Shaders** are files under `src/tube/shaders/`, embedded at configure time (`cmake/EmbedTubeShaders.cmake` → `generated/tube/tube_shader_sources.h`) and assembled per program by `tube/tube_shader_assembly.h`. CI's `tube-shaders` job writes every assembled source (`MDB_WRITE_TUBE_GLSL=<dir> test_app_unit "[tube_shaders]"`) and runs `scripts/dev/check_tube_shaders.sh` (glslangValidator, GLSL ES 3.00): 29 files — 19 programs + the 9 scene readers with shader decode + the vertex shader; a count that drifts fails it.
    - **Frame class and pacing**: a setting draws at 60 fps (Lean60) only when every row needing a pass the measured lean set lacks is neutral; otherwise 30 fps (Rich30). The lean set and both budgets (11.8 / 23.1 ms) are MEASURED values in `tube/tube_budget.h`, which names its source (`docs/engineering/measurements/2026-11-15-tube-lean-pricing.txt`); change them only from a new measurement. As measured, all six shipped looks are 30 fps and 14 rows force 30 fps (`forces_30fps`). A held frame renders straight after the last flip and only its FLIP is held (`app/tube_redraw.h` `hold_present` + `hold_fps`; `utils::capped_present_hold_at`, then only `utils::held_frame_sleep_at`'s floor at the bottom of the loop), so it lands `utils::held_vblanks_at(hold_fps, hz)` vblanks after the last. Rich30 is held at >= 48 Hz: 2 vblanks at 50/60 Hz, 4 at 120 Hz. Lean60 is held only where the loop's 60 fps cap spans two or more vblanks (`utils::frame_pacing_for(60, hz)`, `lround(hz / 60) >= 2`: 90 Hz and up, so 90, 100, 120, 144 Hz), at 2 vblanks — without it the cap's post-flip sleep left a lean frame (10.6–12.3 ms) about 7 ms at 120 Hz and it landed on the 3rd vblank; at 50/60 Hz a lean frame is one vblank, never held, and paced by the ordinary cap. The 90 and 120 Hz cases are arithmetic and Mac tests only (no display above 60 Hz has run it). `app/tube_pacing.h` counts late presents per class against the same cadence (`cadence_vblanks`: Lean60 the 60 fps cap, two refreshes at 120 Hz; Rich30 `held_vblanks`); with video playing throughout, on the streak's 60 s buckets, either more than HALF late in each of 3 consecutive minutes or more than 5% late in each of 10 consecutive minutes shows "This CRT look is too heavy for smooth video" once per look/class and sets `too_heavy` in the status block. Only persistence tells a busy box from a heavy look (Pi 5, 1080p, 2026-11-16): the first rule, more than 5% over 30 s, fired against SHIPPED looks while the Media Browser containers restarted after a game (12-13% late for two minutes, 20% for half a minute, against 0.3-0.8% in quiet minutes); the second, more than half over 30 s, fired on PVM while the containers restarted (40% then 20% a minute) and on Monitor, the lightest look, in about a minute of unexplained box load (Docker logged an exec error on one container; nothing restarted: 38% in one minute, no flip over 100 ms). No measured busy-box minute reached half late and no burst lasted over three minutes; a really too-heavy look is late on nearly every frame, every minute, 77% for TV on a film. A present interval over 100 ms (up to the 250 ms gap) is a STALL: counted late in the per-minute line but it clears the streak, because the PVM look (19 of 23 ms) latched the old half-late-over-30-s rule on that Pi 5 while the Media Browser containers restarted (page flips waiting 48-514 ms), and a really too-heavy look presents every 50 ms, at worst 66-83 ms.
    - **Why the looks were slow, and the two savings** (Pi 5, 1440×1080, video playing, kiosk GPU timers). History: in the first window (`docs/engineering/measurements/2026-11-15-tube-programs-pi5.txt`) PVM (22.4 ms) and Monitor (19.9 ms) held 30 fps and Trinitron (27.2), TV (29.0), Arcade (28.0) and Everything (28.9–31.5) drew at 20 fps, the output pass being what exceeded the rich budget. Today, after the two savings below, four looks hold 30 fps as asked and TV and Everything exceed the budget as asked; the drop rule (next bullet) handles those two. Three raster output programs compile in V3D's 2-thread mode, but that is NOT the cause: a pixel-identical rewrite putting every output program at 4 threads measured about 6 % SLOWER with the on-Pi tool (`out_rich_raster_ag` 15.77 → 16.75 ms). The output pass's time follows its per-pixel instruction count (exp/sqrt/divide most of all). So the values that depend only on uniforms are computed once per frame on the CPU (`tube/tube_derived.h`, `TubeDerived`: reciprocals of the picture, line, mask and signal sizes, the power/degauss/ABL/roll/purity/hum/grain/history factors, uploaded by name through `kDerivedFields`; measured off-screen about 10 % off the output programs, which leaves the four raster looks short of 30 fps), while the flash-safety caps (`min(noise, 0.2)`, `min(flicker, 1.0)`, `min(hum, 1.0)`, `min(jitter, 1.0)`) and every clamp on an uploaded amount deliberately stay in the GLSL on the raw uniform, as does the bend (worked out on the CPU it moved edge pixels across the `lit` test). The one exception is a GLSL bound on a DERIVED value: `min(dPowerGain, 3.5)` in `output.frag` (the power-off gain was structurally at most ~3.49 before it moved to the CPU; the shader keeps the ceiling). Second saving: a WIDE glow (`tube::glow_is_wide`, sigma >= `kGlowHalfSigma` = 1.9 quarter-resolution pixels) is blurred on targets half the quarter's size (`PassPlan::glow_half`; the same `blur` program, its horizontal pass box-filtering the quarter 2x2 through the one uniform `uDown`, both passes at half the sigma). The decision is made ONCE, in the pure plan (`plan_passes`); the renderer only follows it, never decides it. Kiosk-measured on a Pi 5 with both savings (window 4, binary b5f67d2, `docs/engineering/measurements/2026-11-15-tube-budgets-pi5.txt` section 7): PVM 19.1, Monitor 17.1, Trinitron 22.6 and Arcade 22.9 ms hold 30 fps; TV 24.5 and Everything 24.4 ms do not as asked, so they give way automatically (next bullet). A shader change is proven with the developer tool `magic_dingus_box_cpp/scripts/dev/tube_shaderstat/` (run on the Pi as an ordinary user beside the running kiosk: it uses the render node off-screen, never DRM master or KMS, so the kiosk keeps the display; it prints V3D's statistics, times a program with `--time` — relative and noisy, never the kiosk's GPU time — and pixel-compares two variants with `--compare`): there are TWO rules for what ships. A change meant to be result-NEUTRAL ships only after `--compare` shows no pixel more than 1/255 apart over the uniform files (`MDB_WRITE_TUBE_UNIFORMS=<dir>`). A change that is ALLOWED to alter the picture needs the controller's / owner's ruling on the tolerance first and a tool proof of exactly that tolerance; the existing example is the half-size wide glow, proven with `--glowchain` (the final output with the old chain's glow against the new one's) at no more than 1/255 on every shipped look and no more than 3/255 on at most 17 rim pixels with GLOW pushed to 100 (figures: `docs/engineering/tube-perf-2026-11-15.md`). Below a glow sigma of 1.9 the chain stays at full size because it measured worse (GLOW 100 reached 4/255 at GLOW SIZE 5).
    - **When a look cannot afford an effect** (owner's decision, 2026-11-15): the box draws afterglow whenever the look can afford it at the current picture size; when it cannot, afterglow is dropped first, then glow, automatically, with no look's or row's value changed, and the controls say so. He chose this from three measured ways to bring TV and Everything under the ceiling (the measurement file's RESULT): afterglow off (TV 22.6 / Everything 22.5 ms), the cheap beam on the rich outputs (22.6 / 22.7 ms, but it changes pixels by up to 9-33/255) and chroma bleed off (23.0 / 22.8 ms). The rule is decided ONCE, in `tube::plan_passes_and_drops()` (`plan_passes()` is its plan): at EVERY picture size (not only above the 1440x1080 reference), when the plan as asked predicts over `kRichBudgetMs` (23.1) it takes the plan without afterglow if that fits, else the plan without afterglow and glow if that fits, else the plan AS ASKED with nothing dropped — dropping what does not get the look under the budget buys nothing visible (the frame rate is the same), so the look runs late and the pacing monitor's "too heavy" notice tells the truth. The frame class is decided before the ladder and kept (a dropped plan is re-planned with Rich30 forced, so a look that drops afterglow is still a rich, 30 fps look; a test sweeps it). It reads the setting and the picture only, never live timing, so it cannot flap frame to frame; a slider dragged across the line switches the effect at that step, and the renderer follows the plan (a plan without afterglow frees the history pair; when afterglow comes back `TubeRenderer::Impl::ensure_targets` makes them again cleared to black with `history_index = 0`, `tube_renderer.cpp`). `apply_plan` zeroes the dropped rows' uniforms. Predicted (`test_tube_programs.cpp` pins each): at a 1440x1080 picture (1080p Modern TV) TV and Everything drop afterglow and keep glow (24.3 -> 22.7 ms); PVM, Monitor, Trinitron and Arcade drop nothing. At 960x720 (720p Modern TV) and the 1280x720 CRT Native picture no shipped look drops anything. Window 5 (`docs/engineering/measurements/2026-11-15-tube-budgets-pi5.txt` section 8, binary d45fee7) ran the rule built in: at 1440x1080 TV and Everything measured 22.59 ms with `not_drawn` ["afterglow"] and held 30 fps, Trinitron 22.87 and Arcade 22.93 kept everything. **Films yield to Enhanced** (owner's decision, 2026-11-15, after a REAL full-screen 1920x1080 film in window 5: PVM 23.22 ms without afterglow and Monitor 22.76 held 30 fps; Trinitron 30.72, Arcade 30.70, TV 32.73 and Everything 32.85 ms drew at 20 fps with the "too heavy" notice, every prediction within 0.4 ms; he declined leaving the film at 20 fps): an ACTUAL full-screen film (`app::movie_full_screen`, the fact `video::content_rects` is given and the renderer is told with its picture) whose picture is larger than the reference and whose plan does not fit even after the ladder is not drawn by Tube; the Enhanced engine draws the film, and the controls say so. The rule is `tube::tube_yields_to_enhanced(resolved, picture, full_screen_film)` over `plan_passes_and_drops()`'s `over_budget`; the renderer calls it through `tube::YieldDecision` (cached on setting, picture and film fact). A large picture that is NOT a film (CRT Native into a 1080p framebuffer until the restart that applies the mode: its menus and normal channels) never yields: it keeps the ladder and, if nothing fits, draws as asked, late, with the notice; at or below the reference nothing ever yields either. Full-screen films exist only in the Channel Guide style (`app::full_screen_films_possible`, which `movie_full_screen` checks first). The hand-off has NOT yet been run on hardware. The shipped looks on a 1920x1080 film: PVM (without afterglow) and Monitor draw with Tube; Trinitron, Arcade, TV and Everything yield. On a film a setting that does not fit after the ladder now yields instead of running late as asked: PVM with TRUE RASTER raised on a film draws with Tube without afterglow at 0, and with Enhanced once it no longer fits. **The hand-off is the Media Browser's, not an engine change:** `Renderer::tube_frame_wanted()` = `tube_engine_frame()` (every old condition) and not `tube_yields_now()` (the pure decision `tube::YieldDecision`, cached on the setting, the picture (width, height, CRT Native) AND whether the picture is an actual full-screen film, from the same `tube_picture_` the composite uses), so the status (`tube_status()`: drawing false, `yielding` true), the redraw gate (no present hold) and the composite cannot disagree. A yielded frame goes through `begin_scene_fbo()`'s "tube stopped, engine still Tube" branch: `end_tube_scene()` (scene texture back to RGBA8, FRAMEBUFFER_SRGB on, the guard's marker dropped), `release_targets()` (programs, drawn flags and mask kept), degauss resync; the Enhanced composite then draws under its own gates 1 and 4 (with every Enhanced slider at 0, gate 4 skips the FBO: a plain picture, which is correct). Back on a normal picture: no `FrameDriver::start()` (no warm-up), no rebuild, no marker (every program still drawn), the targets made again cleared. One exception: when Tube becomes the engine in effect while a heavy look's film is full-screen (a box that boots straight into such a film channel, or an engine switch from the TV menu or the web during the film), its FIRST Tube frame is deferred to the first frame that is not a full-screen film (a flip to a normal channel, or opening the channel guide over the film, where `movie_full_screen` is false), so the warm-up (`start()`) and the first program builds, under the guard's marker, happen at that frame — once, as at any first Tube frame. That is why it is not an engine change: an owner flipping between a film channel and a normal one would otherwise replay the warm-up and rebuild every program on each flip. Status: `effective_engine` is now the engine drawing the screen right now (`app::tube_engine_on_screen`: Enhanced while yielding, and while `unavailable` is set — it used to read "tube" under `build_hung`), plus `"yielding": true|false` and `"film_engine": "tube"|"enhanced"|null` (what a full-screen film would get with the setting at the current output, `app::tube_film_engine`, from `state.tube_render.film_picture` = `app::full_screen_film_picture(fb_w, fb_h, mode)`; null — no note anywhere — in the List style, with Classic or Enhanced in effect, or before the loop has run). The TV menu's Look label adds ` · films: Enhanced` and always fits its row (`app::tube_look_label`'s ladder: 47 characters in Modern TV, 30 in CRT Native; "(n moved)" -> "(+n)" -> dropped, then " · films: Enh.", then the rate, then the note); the Display page is rebuilt when that answer or the Degauss state changes. **Degauss** counts only while the tube draws the screen (`app::tube_degauss_live`): while Enhanced draws it (a yielded film, `build_hung`, `build_failed`) the TV shows the Degauss row greyed ("the tube is not drawing now") and the web page greys its button on the same answer (`effective_engine`). The web page shows "Full-screen films use the Enhanced look with this setting (it is too heavy for a film)." under the look picker and, while yielding, "A full-screen film is playing: drawn with the Enhanced look." instead of a Tube frame rate. The prices are `kPassCosts` in `tube_budget.h`, KIOSK-measured in window 4 (each signal program at the width it runs at; each output program to the screen and into the history separately, plus the copy pass: the output costs more to the screen, so dropping afterglow saves the copy pass less that difference; the half-size glow blur priced by its radius), each pass scaled by what its own target scales with (the picture's pixels; the lines pass its lines target; the brightness probe, a fixed 64x64 target, not at all), except: `out_lean` (round 3), the full-size `glow_blur` (window 2, the same chain), guns at full width (7.60, the first window), the widths no window ran (derived with `kHalfWidthFactor` = 4.03 / 7.60, guns measured at both widths in that same first-window run; the 0.56 it replaced was the plan's round-2 prediction), `sig_sharp_chroma` (derived, never measured), `out_rich_raster_only.to_screen` (derived from window 2's measured difference for that program) and the scene output (not measured, priced as the signal output). The prediction reproduces the window-4 totals within 0.2 ms (a test pins all eight); that is MORE than Arcade's margin (22.91 against 23.1), so Arcade is the fragile look (any one of its prices 0.19 ms higher flips it), and the pacing monitor's notice is the backstop. **Telling the truth:** `app/tube_not_drawn.h` `tube_not_drawn(state)` runs the same `plan_passes_and_drops()` for the saved setting and the picture the renderer reported (`Renderer::TubeStatus::picture` -> `state.tube_render.picture`), empty while the tube is not drawing (the Media Browser, a film it does not draw, another engine). `tube::not_drawn_rows()` lists every row a dropped effect silences (AFTERGLOW; GLOW and GLOW SIZE). The status block publishes exactly those keys as `"not_drawn"` (`[]`, `["afterglow"]` or `["afterglow","glow","glowSize"]`, after the not-offered early return); the TV menu's rows in that list append ` · not drawn` (`app::tube_value_sublabel`; shortened from "not drawn at this size", which made GLOW's sublabel 62 characters against 47 elsewhere), and an open Tube group rebuilds when the answer changes (`SettingsMenuManager::update`); the web page marks exactly the keys listed with "Not drawn at this picture size" beside the label and keeps the slider editable (`tubeRowNotDrawn`; an older kiosk without the field marks nothing). No copy of the rule, the budget or the row list exists outside `tube_programs.h`.
    - **Developer switches** (environment variables, read once, absent on every customer box — NEVER set one there): `MDB_TUBE_VALIDATE=1` (read by `Renderer::allow_tube_builds()`: the first Tube frames build and draw all 19 programs through their real passes, ONE decode path per frame — Shader, then Hardware where the context has it — so the loop pings the watchdog between them; logs "tube validate: <program> first real draw <ms> ms", "N of 19 programs OK" and each pass's time; the frames it draws are synthetic and a pass costs about half a second — 648 ms and 409 ms measured on the Pi 5 — so it is the hardware validation run a new program needs, never a production setting) and `MDB_TUBE_GPU_TIMING=1` (per-pass GPU timers; they cost frames). The preview build option `MDB_TUBE_PREVIEW` and the forced-hang hook `MDB_TUBE_FORCE_HANG` were removed when the engine was switched on (a deliberate hang must not exist in a shipped binary; the forced-hang result stands in `docs/engineering/measurements/2026-11-15-tube-programs-pi5.txt`). Operational lesson from the hardware sessions: a test kiosk run from a transient unit REPLACES what the owner's TV shows and a person can start using it mid-window, and systemd refuses to change `RuntimeMaxSec` on a running unit — so never give a TV-driving test unit a hard time limit, and check `kiosk_status.json` for use before and during a window.
  - Redraw gate (`app/redraw_gate.h`, wired in `main.cpp`): render/swap/flip are skipped on iterations where nothing on screen can change — the main menu, an idle open Settings menu (`SettingsMenuManager::is_static_for_redraw`), and MB Browse/Search/Library/Detail/SeriesDetail when idle (`MbScreen::wants_continuous_redraw` + `redraw_signature`). The static menu with CRT flicker/interlacing draws every other vblank (`ui/crt_time.h`). `MDB_REDRAW_GATE=0` disables. A new screen or animation must either keep `wants_continuous_redraw()` true or put its state in the signature. The Channel Guide does NOT use `wants_continuous_redraw`: main.cpp adds a guide-inputs signature (canvas, channel rebuild count, tuned/pending channel, cursor, Picture control, source aspect, zone offset, the playing item, the local minute and the UTC second) to the gate, so it redraws when those change — at most about once a second while painted with nothing else animating. A drawing Tube replaces the Enhanced time effects in the gate (`app/tube_redraw.h`): a moving Lean60 tube draws at field rate (the same path as `crt_time_effects`), a moving Rich30 tube draws every iteration (`MainMenuActivity::tube_rich_motion`) with the flip held, and a still tube rests like any static menu; whether it moves comes from `FrameDriver::peek()` (const). The Tube setting, engine and degauss counter are in the gate's signature (`app::add_tube_redraw_signature`).
  - `theme` - Color palette and layout constants
  - `font_manager` - stb_truetype font rasterization → GL textures
  - `settings_menu` - Settings UI state machine. The Display submenu carries the Tube controls (only where `app::tube_offered`): an engine row (Classic / Enhanced / Tube), a Look row naming the six looks with "(n moved)", Reset to look, Degauss, and ten group submenus (`tube::kGroups`) whose rows show value + hint as a sublabel. SELECT on a row enters edit mode: knob / D-pad step the value (`tube::step_row`: 5s, 10 on size rows, MASK cycles its five words), SELECT or BTN4 leaves and saves once, and BTN4 pressed again leaves the group. CRT Native rows read as not applicable. The decisions are Renderer-free and Mac-tested in `tube/tube_edit.h` and `app/tube_menu_logic.h`; `settings_menu.cpp`, `settings_input.cpp` and `renderer_settings.cpp` only spawn, drain and paint.
  - `controller_wizard` - Settings → Controller Setup (capture wizard) AND Settings → Pair Wireless Controller (same wizard, `open_for_pairing`; Green on PICK_DEVICE too). Pairing phases: PAIR_SEARCH (shows `PairingFlow`; BlueZ session runs only here) → PAIR_PRESS ("press any button on it"; other pads ignored when BlueZ's modalias gave the IDs) → DONE "Ready to play!" (saved/builtin profile) / AUTO_READY (automatic layout's lit-control test screen; Start on the pad or the knob finishes, Yellow maps by hand; nothing is saved) / PICK_STYLE (no automatic layout). A wired pad with an automatic layout and no saved profile also lands on AUTO_READY from PICK_DEVICE
  - `virtual_keyboard` - On-screen QWERTY keyboard
  - `qrcodegen` - QR code generation for WiFi setup
  - `picture_control_layout` - pure placement of the overlay's CROP checkbox in the now-playing block: left of the title, or on its own line above it when a long title would push it into the playlist half (both logical canvases). Unit-tested.
  - `channel_guide_view` - pure view model of the Channel Guide (`layout_channel_guide`, header-only, unit-tested at 960x720 and 640x480): picture window, now-playing panel, logo, the 5-row grid with its time ticks, now line and cells (labels and artists pre-truncated), and the bottom strip (`GuideBottom`: Picture / PressToWatch / None). The grid is always the schedule; the tuned channel's panel describes the PICTURE — a playing item (`GuidePlaying`, from main.cpp once a stream is on screen) that is not the on-air airing's is named with times and progress from its own position, NEXT being what the channel joins when it ends; the on-air airing's own item also takes its bar and start/end from the position (the lag to the whole second, so on-time playback keeps the schedule's exact minutes), NEXT staying the schedule's next airing, at that derived end (the next airing, loaded in the on-air one's last 2 s, is that airing: the schedule's times). "joins at m:ss" uses `app::join_point`, the tune's own rule. `renderer_channel_guide.cpp` only paints it (kiosk-only), fitting the panel strings with `text_fit.h` (pure, header-only width fitting against the font manager's measurement; Zen Dots is proportional); what it measures (fits, letter-spaced labels) is kept per layout revision. Grid text is never under 14 px on the 720 canvas; 13 px is for the hint row and the panel's small labels only. CRT Native channel names are 12 px (`GuideGrid::name_px`, x 36, 4 px right margin: ~12 letters in the 132 px column; the view truncates for the size the painter draws at). The tuned video keeps its picture window through the 300 ms fade-out. The guide is drawn whenever the overlay is up — in the load gap of a tune or a boundary too (indexes set, no video yet), where the List's "between items, draw nothing" early-out does not apply to it — whenever nothing plays or loads, and through a Close's fade-out (`app::guide_painted`). The redraw gate reads its inputs signature (see Redraw gate).
- **`app/`** - Application logic
  - `app_state.h` - Global state (playlists, playback, settings)
  - `controller` - High-level video/audio control, RetroArch launch/return orchestration. Split in two TUs: `controller.cpp` (kiosk-only: `load_item_media` — stop/settle/load/play and the game hand-off) and `controller_playback.cpp` (player pass-throughs, `update_state`'s `video_active` debounce, `load_playlist_item`'s dispatch, NEXT/PREV/Master Shuffle stepping), which talks to the player only through `video::VideoPlayer` and is unit-tested in `test_app_unit` against a fake player (`tests/app/test_controller_playback.cpp`, link doubles in `controller_test_doubles.cpp`). A missing file is refused before anything stops the stream; `load_next_item` retries at most `kMaxSyncLoadRetries` loadable-but-failing items per call, then hands off via `AppState::playlist_item_load_failed` to `PlaylistPlayback::tick_pipeline_error` / `PlaybackErrorPolicy::on_load_failure` (an unbounded retry run once blocked the render thread past the watchdog).
  - `playlist_loader` - YAML playlist parsing
  - `settings_persistence` - `config/settings.json` storage (JSON). Channel Guide keys: `display.menu_style` (`list` default / `channel_guide`), `display.guide_mode` (`live` default / `pick_ahead`; invalid values read Live), and `playback.last_channel` (the channel id last tuned; `first_boot.sh` clears it on clones). `save_settings()` serializes on the caller and queues the durable write (tmp + fsync + rename + dir fsync) for a background thread, latest snapshot wins — so the file lands a moment AFTER the call returns. A reload of a file something else replaced (the web admin's restore poke) must go through `reload_from_disk()`, which writes the loaded state back if one of our own saves was still in the air; tests call `flush_pending_saves()` before reading the file
  - `sample_mode` - Sample/demo mode for kiosk auto-play
  - `playlist_playback` - `PlaylistPlayback`: main-menu playlist control — SELECT start/switch (row 0 = Master Shuffle), NEXT/PREV and Master Shuffle stepping, play/pause, natural-end auto-advance, the 2 s stuck-switch timeout, failed-item skip/give-up (`video::PlaybackErrorPolicy`) and the playback stall watchdog. Every Controller/GstPlayer call goes through `PlaylistTransport`; `controller_transport.h` is the kiosk's 1:1 adapter, the Mac tests use a recording fake (`tests/app/test_playlist_playback.cpp`). **Nothing in it may sleep on the render thread:** a mid-playback switch does its stop in `on_select()`, then waits (200 ms settle, up to 10 × 50 ms "still playing?" re-polls) as a per-frame state machine advanced by `tick_switch_timeout()`, which runs the load when due and only then the 2 s timeout check. Time comes from `PlaylistTransport::now()` (the tests advance a fake clock). While a switch is pending, SELECT/NEXT/PREV/PLAY_PAUSE are dropped, the load uses the row SELECTED at the press (not the cursor), and MB entry / a game session / the intro abandon the load — rules in the header. The redraw gate keeps drawing throughout (`is_switching_playlist` counts as video activity). **Channel Guide (live tuning):** `set_channels(const std::vector<Channel>*)` (nullptr = List style; call it after EVERY rebuild, even into the same vector) switches it to `tune(channel, keep_overlay)` — join the channel's schedule at the wall-clock offset (`app::join_point`), rejoin at each item boundary (`app::boundary_join`: never the airing that just ended — playback can be ahead of the schedule there, after a keyframe snap or a knob seek forward — but the one after it, from its start) — and `on_channel_step(delta)` (PREV/NEXT, wraps, `keep_overlay=true`). `on_select()` stays List-only. A failed ordinary playlist item is NOT skipped ahead: playback stops until its scheduled slot ends, at most its own length from the failure (`AppState::guide_wait_until_utc`), then the nothing-playing rule re-tunes; a stream that never comes up within `kChannelStartTimeout` (8 s from the load call's RETURN, tunes and boundaries alike — the SD card can stall for seconds under an upload; the 2 s stuck-switch timeout only releases a tune's switch flag, it neither fails nor stops the stream) counts as a failed item, failures run per channel, and a give-up marks the channel in `AppState::guide_gave_up`, which auto-tune skips. `guide_gave_up` is cleared only once a channel plays (`kChannelPlaysS`: 5 s of real progress past the join, or a natural end). A stall the watchdog sees on a channel load is not met with `play()`: the first one on an airing reloads the channel at its live point (`join_point`, the boundary's load, no failure counted); ANY later stall on that same airing (`stall_reloaded_`: channel, slot index, item, start — not reset by a load) is a failed item (the slot's wait / a give-up), and another airing gets its own one free reload. List style keeps `play()` x3 then a skip. A failed channel film requests a worker drive check and advances immediately to the following airing from its start; a final failed film excludes that channel and falls back to another on-air channel/00. Given-up identities survive row reordering and temporary removal. Selected programmes use whole-programme playback and bounded recovery, described below.
  - `channel_schedule` - the Channel Guide's pure daily schedule: every video playlist is a channel; channel 00 = Master Shuffle (`kShuffleChannelId` "shuffle") excludes movie rows. Ordinary playlists retain written succession, rotated to a date-seeded start at **4:00 AM local**. Master Shuffle and all movie channels shuffle every pass using channel identity + local lineup date + pass, portable FNV-1a seed / `std::mt19937` / hand-written Fisher–Yates. Movie days run **6:00 AM–1:00 AM**. Live loads carry file cuts and civil UTC deadlines, so a boundary cuts the current live item; Pick Ahead bypasses both. `on_air`, `lineup`, `join_point` and `boundary_join` use injected UTC-offset rules, including DST (first repeated 1 AM starts off-air; nonexistent boundaries resolve at the first valid instant). Needs `media_info` durations; items under `kMinScheduledItemS` (3 s) are left out, and a channel with none is "No schedule yet" and untunable. `guide_clock.h` caches local offset per minute and invalidates after `tzset()`; warmed localtime facts keep new schedule logic free of time-zone file reads on the render loop.
  - `auto_tune` - the Channel Guide's "nothing playing is never a resting state" rule (pure): picks the channel to tune (`playback.last_channel`, else — after a give-up — the next schedulable one up from the last given-up, else channel 01 / the lowest; given-up channels are skipped) when guide style has nothing playing or loading (set playing indexes count as loading), no pending/in-flight tune, no game loading or post-game restore pending, the intro over (`intro_complete`), the media info store's first read attempt over, in any outcome (`MediaInfoStore::first_read_finished` — before it only trimmed items have a length; a failed read lifts it too, so an unreadable file never stops auto-tune), on the main screen, and no failed item's wait running (`guide_wait_until_utc` is global: it holds the whole rule, not one channel). Never opens the guide (`keep_overlay=false`); logs `Nothing playing: tuning channel N`. main.cpp resolves the last channel's row only when its id or the channel list changes (`LastChannelRowCache`).
  - `guide_nav` - the guide's pure cursor/input rules: row, 5-row scroll window, Picture stop above 00, and optional selected programme UTC start (`pick_at`). Live mode turns move rows and SELECT tunes/closes; Pick Ahead also watches on one short SELECT, while a 500 ms SELECT hold (`GuideSelectHold`, steady-clock timing) or RIGHT enters the row. Knob/up-down or LEFT/RIGHT then steps programmes. The held release is consumed without tuning, and context changes cancel pending holds. Back or stepping before on-now leaves the row. Future SELECT issues `play_on_demand`; on-now retains normal Tune/Close behavior. Main gathers the 24-hour lineup only on input, never per frame; the painter receives pure layout facts.
  - `playlist_reload` - `split_for_ui_with_master_shuffle` (boot AND the web-admin `playlists_reload_request` reload — one sequence) plus the reload's identity re-anchoring: playing item, shuffle queues, auto-advance guard, menu cursor, open Settings game list. main.cpp keeps only the marker poll and the Settings-menu calls.
  - `game_handoff` - non-drawing half of a game session, unit-tested in the RetroArch suite: `GameSessionBracket` (the controller's begin/end session hooks — loading state, media-stack quiet, GPIO restart-button thread, watchdog off/on, "retroarch" status, `PostGameGate` arm; `begin` also drops `guide_opened_by_viewer`, so after a game the post-game auto-tune's load closes the Channel Guide and the video comes back full screen), `notify_session_watchdog`, the generic `make_game_quiet_actions` / `TorrentResumeRecovery` APIs (retained for existing callers/tests). Kiosk runtime game hooks use a Game claim on the shared `MovieQuietMode` executor, never a competing pause owner. `game_handoff_kiosk` is the GL/DRM half (kiosk-only): Settings game-browser launch behind the loading plate, the post-game display restore (`state.reset_display`), and the post-game ready edge.
  - `intro_sequence` - the boot intro video's pure decisions (unit-tested): end detection (`intro_video_ended`: within 50 ms of the end, or the player stopped after progress), the 300 ms fade-out volume ramp, `hand_intro_to_menu` (stopped/de-indexed state + menu fade-IN — deliberately not `stop_to_menu`) and the per-frame `should_render_video` decision. `intro_sequence_kiosk` is the GStreamer/GL/LED half (kiosk-only): `find_intro_video`, `start_intro` (the blocking ≤10 s first-frame wait before READY=1) and the per-frame `tick_intro`.
  - `media_info` - the kiosk's copy of `<data>/media_info.json` (per-video `crop`, `duration_s`, `display_aspect`; see "Per-video info" under Web Admin): `MediaInfoStore` reads and writes on a `LatestWinsWorker` thread under the sidecar `flock` the web admin shares — the render loop only swaps in maps and records edits, never touching the file. `first_read_finished()` turns true once the first read attempt is over in any outcome (read, no file, corrupt, an I/O error) and `poll()` has published it with that read's map — the Channel Guide's power-on tune waits for it; a stalled read keeps it false. A job whose edits cannot take the sidecar lock still reads the file (a read takes no lock) and keeps the edits for the next write. Unit-tested against the shared fixture `tests/app/fixtures/media_info.json`.
  - `overlay_nav` - the list overlay's cursor (row, scroll window, and the Picture/crop control one stop below the last row): `rotate_overlay`, `clamp_overlay` (shared with `playlist_reload`), and `picture_control_visible` / `picture_focus_may_stay` (focus survives the load gap between items). Pure, unit-tested.
  - `bezel_catalog` - `parse_bezel_catalog` for `assets/bezels/bezels.json`. Each bezel with art declares its visible `opening` (x,y,w,h in its 1920x1080 image px; `bezels_json_schema.bats` keeps it inside the 4:3 area): fit-mode video is placed inside the opening (main.cpp scales it with `video::scale_image_rect` and clamps it to the 4:3 area), not the full 4:3 area. A refused opening falls back to the whole 4:3 area and is logged. Unit-tested against the PNGs.
  - `settings_input` - the Settings-menu input dispatch (kiosk-only), called per event from main.cpp's loop in this order: `handle_menu_button` (BTN4 toggle + hold-for-volume) → `dispatch_overlay_input` (on-screen keyboard, then the Settings menu: game browser + ROM launch, Controller Setup wizard, pairing screen, top-level/submenu rows, MB entry rows — entering the MB is a callback to `MediaBrowserHost::enter_from_settings`) → main-menu input. Both return "consumed". Pure decisions in `settings_input_logic` (unit-tested): `MenuButtonHold` (300 ms: `<` toggles on release, `>` shows the slider; any volume change saves instead of toggling), `volume_after_hold_step`, the game browser's SELECT row classification.
  - `tube_ops` / `tube_live` - live Tube tuning from the web admin through `data/tube_request.json`, an op log written ONLY by the web (`admin_display.py`) and read ONLY by the kiosk: `{"version":1,"ops":[{"seq":N,"op":"row|mask|look|reset|engine|degauss",...}]}`, `seq` strictly increasing, whole file refused over 16 KiB or on one bad op (`parse_tube_ops` never throws). The kiosk ADOPTS the file at its first look after boot (marks every op in it handled, applies none) and afterwards applies each op above `TubeLiveState::handled_seq` in order, through the core's own setters (`tube::set_row` etc.), so an applied op is never applied twice across a restart. `TubeRequestPoller` (`tube_live`, called from main.cpp's loop) does nothing at all where `tube_offered` is false (every Pi 4B, and a Pi 5 under `MDB_PLATFORM_POLICY_OVERRIDE=pi4`: the gate cannot change at run time, so those boxes do no added loop work). Where offered it does ONE `::stat` every 100 ms and reads only when the version key (inode + mtime + size) changed — the web replaces the file with `os.replace`, whose new inode differs from the file it replaced, but the poller compares with the version it last READ (possibly two replaces back), so an inode could in theory come round again; with the size and nanosecond mtime in the key a miss is negligible and the next write recovers it — and it never writes, renames or deletes the log. Anything at the path that is not a regular file (a directory, a FIFO) is never opened — warned once per version and treated as no file — and the open is `O_NONBLOCK`: a FIFO's blocking open would stall the loop into the 10 s watchdog on every restart. After applied ops main.cpp rebuilds the open Settings page only when it shows Tube state (`SettingsMenuManager::page_shows_tube_state`: Display or a Tube group). A changed setting is saved through `SettingsPersistence::save_settings` (async worker) 1 s after the last change and again at shutdown. Known and accepted: an op written in the moment before the kiosk restarts is adopted without being applied, and a change applied less than about a second before a crash may not have been saved. Degauss is COUNTED (`tube_live.degauss_requests`, from the TV row or the web button) and `tube::FrameDriver` degausses on a rise above the value it last saw; a rise while the tube was not drawing with the engine still Tube (the Media Browser had the screen) is skipped on the way back (`FrameDriver::skip_degauss_to`), never fired later unprompted. The file is runtime state like `seek_request.json`: excluded from deploy/OTA rsyncs and the OTA rehearsal comparisons, wiped by `first_boot.sh` and `prepare_for_cloning.sh`, and deliberately NOT in the diagnostics bundle.
  - `tube_pacing.h` / `tube_redraw.h` / `tube_build_guard` - the Tube renderer's main-loop helpers, Mac-tested (the first two pure; the guard does the marker's file I/O): late-present counting and the too-heavy latch (`TubePacingMonitor`; its per-minute "Tube pacing" line is INFO only for the first report after the tube starts or its look/class changes and when video was late, DEBUG otherwise), what a drawing tube asks of the redraw gate and the flip (`tube_redraw`), and the shader-build marker (see `tube_renderer` under `ui/`).
  - **Renderer-ready gate** - `app::kTubeRendererReady` (`app_state.h`) is `true` in every build since the engine was switched on (2026-11; until then it was false outside a TEST-ONLY preview build), copied into `AppState::tube_renderer_ready` so tests can still close it. `app::tube_offered(state)` (that flag AND the Pi 5 `tube_crt_engine` profile gate) is the ONE test the menu, the poller, the status block and the renderer's drawing use; `tube_not_offered_reason` says why (`needs_pi5` / `not_ready` — the second now only in tests). Never read the profile field or the constant directly. So a Pi 5 offers Tube (Settings → Display, the Content Manager's CRT Look tab) and a Pi 4B, or a Pi 5 under `MDB_PLATFORM_POLICY_OVERRIDE=pi4`, offers nothing new. Tube is offered, never selected: a box with no saved engine, a saved Classic or a saved Enhanced draws what it drew before (`test_settings_persistence.cpp` pins every case); only a box that saved `crt_engine: tube` draws Tube. Run on a Pi 5 with the shipping-shaped binary on 2026-11-16 (`docs/engineering/measurements/2026-11-16-tube-switch-on-pi5.txt`): a box that never picked Tube, picking it, the film hand-over to Enhanced, the TV menu, a game and return, pacing with the guide and Settings open, a ten-minute Arcade soak, and the `pi4` policy override (which rehearses the POLICY only). A second window the same day ran the changed too-heavy rule (a game's container restart made 14% of presents late for a minute and no notice was shown), a display-mode change with Tube picked, and CRT Native at 1280x720. A third window ran ten-minute soaks of all six looks, a degauss during a film handed to Enhanced, and a joint check with the page-flip and pipeline-control-thread fixes in the build. A Pi 4B (the owner's bench board, 2026-11-16) ran the switch-on binary: the engine is not offered, no tube code or log line runs (also with `MDB_TUBE_VALIDATE=1`), the web tab is absent and refuses an engine op, and the hardware OTA rehearsal from v1.11.0 installed and rolled back on it (without Movies). STILL NOT run on hardware: 50, 90 and 120 Hz; the OTA rehearsal on a Media Browser box and on the Pi 5.
- **`retroarch/`** - Game emulation
  - `retroarch_launcher` - DRM/KMS handoff, config generation (incl. video config via `write_video_config()`), process lifecycle. It no longer owns button mappings: it resolves one mapping per controller port and emits the `input_playerN_*` lines through `write_player_binds()`.
  - `controller_mapping` - the mapping layer, in two halves. **Semantic tables** (`semantic_n64_style()` / `semantic_ps_style()`) say which *logical* control drives each RetroPad slot for a given core — "RetroPad B ← the Cross button" — using `LogicalControl` values, never physical button numbers. **`build_mapping(SemanticMapping, PhysicalProfile)`** marries a semantic table to a concrete pad's physical layout to produce the `ControllerMapping` the launcher emits. `get_mapping(ControllerType, core_name)` remains the public dispatch entrypoint (signature unchanged); `resolve_mapping_for_pad()` is the per-pad form used at launch. Also owns `write_player_binds()`.
  - `controller_profile` - `PhysicalProfile`: where each `LogicalControl` physically lives on one pad model (evdev code + RetroArch bind token). Ships `builtin_n64_adapter_profile()` / `builtin_dragonrise_profile()` for the two known pads, and loads/saves operator-captured profiles keyed by USB VID/PID in `config/controller_profiles.json`. Resolution order is captured → builtin → legacy fallback. Also derives the kiosk's menu-navigation overlay for a pad.
  - `logical_controls` - the `LogicalControl` vocabulary (separate PS-style and N64-style sets) plus the wizard's per-style prompt order.
  - `joydev_index` - converts a raw evdev code + the device's capability lists into the RetroArch udev bind token (`"5"`, `"h0up"`, `"+2"`). The kiosk reads evdev codes; RetroArch configs want joystick indices — nothing else bridges the two.
  - `capture_session` - pure state machine behind the Controller Setup wizard: walks the per-style prompt list, decides when a press or stick deflection counts, rejects duplicates, supports skip/redo. No I/O.
  - `standard_layout` - AUTOMATIC PS-style profile for modern pads, so PS4/PS5, Xbox, Switch Pro and 8BitDo (X-input or Switch mode) need no Controller Setup. They all have the DualShock's shape, so they use the PS-style semantic tables, matched by POSITION (bottom face button = Cross whatever it is labelled). Which evdev code sits at each position is fixed by the KERNEL DRIVER: `playstation`/`sony`/`nintendo` are positional (BTN_NORTH 0x133 = top), `xpad`/`xpadneo`/`microsoft`/VID 045e put Xbox X (left) on 0x133; Xbox triggers are axes (ABS_Z/RZ on xpad, ABS_BRAKE/GAS over BLE). `hid-generic` pads get NONE (report order says nothing about position). Also requires the full modern button set. Resolution everywhere: captured → builtin → automatic → legacy N64 (`resolve_mapping_for_pad(const DetectedPad&, ...)`). An axis-kind control in a RetroPad BUTTON slot is emitted as `input_playerN_<slot>_axis` (`ControllerMapping::btn_axes`, outside the frozen snapshot format) — that is how an Xbox trigger drives N64 Z
  - `controller_detector` - USB controller probing (vendor/product IDs → `ControllerType` enum). `detect_primary_controller()` returns the first recognized pad; `detect_connected_controllers()` returns one entry per `/dev/input/js*` in port order, which is what per-port resolution consumes. Split out of `retroarch_launcher` in v1.4.0.
  - `sink_suspension` - the PulseAudio → RetroArch audio hand-over: `SinkSuspension` suspends every sink before the fork and resumes them after the reap; `retry_resume_if_needed()` (post-game) and `resume_all_sinks()` (kiosk start-up) recover a resume that did not land. Pure, injected pactl runner, unit-tested. See Audio System.
- **`tube/`** - the CRT "tube" engine's settings model, ported from Sound Factory (`engine/src/data/DisplayCrt.h`, `CrtLooks.h`, `panel/TubeInputs.h`, `panel/CrtGeometry.h`). Header-only, namespace `tube`, standard library only, no I/O, unit-tested in `test_app_unit` (tag `[tube]`). The 44 effect row keys, their order, the 0-100 range and the six look / five mask names are Sound Factory's character for character and append-only (order is the look table's column order); `tube_looks.h` is the look table (one row per look, name in a leading comment so a script can read it) and differs from Sound Factory in exactly two columns, `lineSize` and `maskSize` (a TV is not a 2048 px panel). A new Sound Factory row arrives by manual port, then `python3 magic_dingus_box_cpp/scripts/dev/check_tube_parity.py [--sf PATH]` (default `../mdb-sound-factory`; stdlib only, dev-only, not CI) compares keys, names and every look value except those two columns. `display.crt_engine` (`classic` / `enhanced` / `tube`) is the saved choice; `enhanced_crt_enabled` is kept in step with it by `DisplaySettings::set_crt_engine` — set the engine through that, never the flag directly. `app::effective_crt_engine(saved, app::tube_offered(state))` is the function the renderer and the menu MUST use to apply the board gate (a saved Tube on a Pi 4B draws as Enhanced; the saved value is never rewritten) — and the Settings menu now calls it (through `app/tube_menu_logic.h`'s `display_crt_rows` / `next_crt_engine` / `crt_engine_label`, with `tube_offered(state)` as the gate argument), as does the status writer for the `tube` block, and the renderer (`renderer_crt.cpp`: `tube_frame_wanted`, `begin_scene_fbo`). `tube_offered` is the board gate alone in every build (`kTubeRendererReady` is true), so a saved Tube draws as Tube on a Pi 5 and as Enhanced on a Pi 4B. Per frame (`tube_inputs.h`): `tube_uniforms_for` gives the still uniforms and may be cached; `tube_frame` is the per-frame entry point — never run `tube_signal_motion` twice on the same uniforms (it scales them in place). The renderer's pure core lives here too, Mac-tested like the rest: `tube_budget.h` (the measured lean set and budgets, and the pass prices — kiosk-measured in window 4, `docs/engineering/measurements/2026-11-15-tube-budgets-pi5.txt` section 7, except the derived / earlier-round ones named in "When a look cannot afford an effect" above), `tube_frame_class.h` (Lean60 / Rich30, `forces_30fps`), `tube_programs.h` (the fixed 19-program table, `plan_passes` / `plan_passes_and_drops` — the one place a look gives way —, target sizes — the glow targets carry their own size, the quarter's or half of it rounded up, `glow_w` / `glow_h`), `tube_shader_assembly.h` (a program's GLSL from `shaders/`), `tube_driver.h` (`FrameDriver`: the per-frame clocks, warm-up, degauss, limiter, settle debt and what changed; a frame with nothing changed allocates nothing) and `tube_gpu_timing.h`. The generated `static/tube_rows.json` carries each row's `forces_30fps` and each look's `fps`.
- **`debug/`** - `screenshot_capture`: `touch <data>/screenshot_request` and the next drawn frame (the full composite, read back before the swap) is written to `<data>/screenshots/<UTC>.bmp`, newest 10 kept. The directory is excluded from deploy/OTA rsyncs and scrubbed from golden images (personal content).
- **`utils/`** - Utilities
  - `config` - Centralized path configuration (base paths, RetroArch paths, save dirs)
  - `path_resolver` - Asset path resolution
  - `time_format` - `iso8601_utc(std::time_t)`: the one ISO-8601 UTC formatter. Lives here because its callers are in `retroarch/` (the wizard's `captured_at` stamp) and `media_browser/` (the "recently added" cutoff), and neither subsystem should depend on the other. Output is fixed-width so lexicographic order equals chronological order — both callers compare the result as a plain string. Returns `""` on failure, which callers MUST branch on rather than compare: `""` is less than every non-empty string, so letting it flow into a date comparison silently turns a filter into a pass-everything filter.
  - `wifi_manager` - WiFi scanning/connection via nmcli

### Rendering Pipeline

Both video and UI render to the same OpenGL ES context:
1. Video: GStreamer renders frame to default framebuffer
2. UI: Renderer draws overlay with alpha blending
3. EGL swaps buffers

This guarantees correct compositing without X11/compositor overhead.

### RetroArch Launch/Return Flow

1. Stop GStreamer pipeline → Release input devices → Suspend every PulseAudio sink (`retroarch/sink_suspension.h`) → Release DRM master (keep CRTC for Vulkan)
2. fork/exec RetroArch DIRECTLY (no bash wrapper — `retroarch/game_session.{h,cpp}`) with the generated config, per-core controller mapping, and `input_playerN_reserved_device` pinning each player to its pad
3. Supervise (waitpid WNOHANG/WNOWAIT loop, ~50 ms) until RetroArch exits, pinging the systemd watchdog. Every stop — SIGTERM (`systemctl stop`, OTA, reboot, the GPIO restart button), startup timeout — goes through ONE `stop_game_session()`: SIGTERM RetroArch, ≤5 s for its auto-save, then SIGKILL the process group. The SIGTERM handler only sets `retroarch::request_session_stop()`; never kill from the handler
4. Resume the PulseAudio sinks (right after the reap, and on every early return; retried once before the post-game `apply_output()` when a call timed out or failed) → Re-acquire DRM master (5 retries) → Re-init input (3 retries) → Restore EGL context → Rebuild GL resources

### Audio System

- PulseAudio for routing (HDMI/Headphone/Auto selection)
- **The TV may be on EITHER HDMI port.** Never hide, ignore or prefer a port by name: the empty port's "Failed to find a working profile" log line is harmless; a hidden real port is a silent box (a `PULSE_IGNORE` rule for vc4hdmi1 did exactly that on a Pi 5, 2026-10-03 — `audio_service.sh prepare` now removes it). Games pick the card whose ELD lists audio descriptors (`retroarch::eld_reports_monitor`); `verify_box.sh` fails a box whose default sink is `auto_null`.
- **PulseAudio is its own system unit, `magic-dingus-audio.service`** (User=magic, Restart=always, `StartLimitIntervalSec=0`), ordered `Before=` the kiosk; the kiosk has `Wants=`+`After=` on it (Wants, never Requires — a sound failure must not block the picture, and Requires would restart the kiosk with every audio restart). Until 2026-10 `init_audio.sh` (kiosk ExecStartPre) ran `pulseaudio --start`, which daemonized INTO the kiosk's cgroup: every kiosk stop/restart/crash SIGKILLed the sound server (tdb corruption risk), every start logged "Found left-over process (pulseaudio)", and the kiosk's MemoryLow/OOMScoreAdjust silently covered it. `scripts/audio_service.sh` does the work: `prepare` (root, `ExecStartPre=+`: mask user-session PA/PipeWire FIRST — they raced and wedged, keep them masked — then linger, remove the old HDMI-hiding udev rule, start `user@<uid>` so `/run/user/<uid>` is logind's tmpfs, wait for the HDMI card), `run` (writes `~/.config/pulse/{default.pa,daemon.conf,client.conf}` with `autospawn = no` so no client can spawn a rogue PA inside its own cgroup, then `exec pulseaudio --daemonize=no --exit-idle-time=-1`; it WAITS for, never kills, a PulseAudio it did not start), `set-sink` (`ExecStartPost=-`: wait for PA, resolve the sink from settings.json via `resolve_audio_sink.sh`). The uid is resolved at runtime — never hardcode it, and `%U` in a system unit is the manager's uid (0), not User='s.
- **Delivery:** `setup_audio_service.sh` installs + enables the unit and writes the kiosk drop-in `magic-dingus-box-cpp.service.d/audio-service.conf` (`Wants`/`After`, an empty `ExecStopPost=` that clears old units' `pulseaudio --kill`, and `XDG_RUNTIME_DIR` from the real uid). It never starts or stops anything. It rides `setup_memory_tuning.sh`, the root hook every path runs (deploy, OTA — including the OLD update.sh on the first OTA that ships it — first_boot, sync_source_box). The unit's `ConditionPathExists=` on `audio_service.sh` makes a rollback to an older tree skip it cleanly.
- `init_audio.sh` (kiosk ExecStartPre) only confirms PA answers and sets the default sink. **Fallback:** if `/etc/systemd/system/magic-dingus-audio.service` is absent (or masked), it runs `audio_service.sh legacy-start` — the old kill-and-start inside the kiosk — so a box without the unit still has sound. Always exits 0.
- **Games get the audio device by an explicit hand-over, not a timer** (2026-11): games use ALSA directly (`sysdefault:CARD=vc4hdmiN`, or the Pi 4B jack) and an ALSA device has one owner. PulseAudio's module-suspend-on-idle only lets go of it 5 s after the kiosk's last stream closed, and a fast core (FBNeo) opened audio ~4-4.5 s after the video teardown: "Device or resource busy", silent game, 1 launch in 4 with sound (Pi 5, 2026-11-13). So the launcher `pactl suspend-sink <sink> 1`s EVERY sink `pactl list short sinks` reports (both HDMI ports, the jack — never only the default sink) just before the display handover, and resumes them right after RetroArch is reaped (`retroarch/sink_suspension.{h,cpp}`, unit-tested in `test_retroarch_unit`; the controller passes `app::audio::default_runner()` via `LaunchOptions::pactl`). **A sink suspended that way stays suspended until `suspend-sink <sink> 0` — streams do not wake it, and the kiosk's own pulsesink WEDGES on it: frozen video (the stall watchdog loops `play()` with no way out — CHANGELOG, stall-watchdog entry) and no sound, until a restart.** So every return out of `launch_drm` after the suspend calls `give_back_audio()` (the `SinkSuspension` destructor only backs up a forgotten early return — a throw on the launch chain is `std::terminate`, never unwound); a session resume that timed out or failed is retried once just before the controller's post-game `apply_output()` (`retry_resume_if_needed`, no pactl call when the resume completed); and kiosk start-up runs `resume_all_sinks()` (sinks listed SUSPENDED only) for a kiosk that died mid-game. A failing pactl is logged, never fatal (the idle timer is then the fallback); all of it is logged (journal: `[audio] suspended|resumed N PulseAudio sink(s): ...`, `[audio] post-game retry: ...`, `[audio] start-up: ...`; `~/retroarch_launcher.log`: `Audio hand-over: ...`). Which cgroup PA lives in does not change the handover. Clone prep (`prepare_for_cloning.sh`, `prepare_golden_image.sh`) stops the audio unit explicitly, since stopping the kiosk no longer stops PA.
- Runtime one-shot `apply_output()` moves active GStreamer stream to correct sink
- Per-game volume offset for RetroArch (dB conversion from system volume)
- Settings persist in `config/settings.json`

### Save System (RetroArch)

- SRAM saves: `data/saves/<CoreName>/` (e.g., `data/saves/PCSX-ReARMed/game.srm`)
- Save states: `data/states/<CoreName>/`
- `sort_savefiles_by_content_enable = true` auto-creates core subdirectories
- Auto-save on exit and auto-load on start enabled for seamless kiosk experience

### Web Admin (`magic_dingus_box/web/`)

- **Module map** (split out of one 6,800-line `admin.py` in 2026-10, no
  behavior change). `admin.py` keeps `create_app()` — the once-per-process
  startup work (secret key, status broadcaster, uinput gamepad,
  upload_temp + `.part` sweeps), the storage/reload helpers, the shared
  maintenance-job launcher (`detached`, `_launch_maintenance_job`), the
  Media Browser unlock gate (`_media_browser_unlocked`) — and calls each
  area's `register(app, ctx)` in the order the routes were once defined
  inline, so the URL map, hook order and endpoint names are unchanged
  (vpn_settings.py was the precedent). Route modules:
  `admin_security` (Host/Sec-Fetch-Site/token hooks, `require_csrf`, CSRF
  store, `_is_within` — registered FIRST so its hooks run first),
  `admin_system` (device info/name, the browser time zone
  `POST /admin/system/timezone`, health, backup/restore),
  `admin_playlists` (CRUD + `format_playlist_yaml`, emulator_core checks),
  `admin_playlist_import` (YAML + package import), `admin_media` (video
  library, uploads, transcode pipeline + per-board policy), `admin_roms`,
  `admin_support` (Network Doctor, Box health, diagnostics bundle),
  `admin_updates` (`/admin/update/*`, `_OTA_VERSION_RE`),
  `admin_media_browser` (visibility, Prepare Drive, setup, status,
  credentials; calls `vpn_settings.register`), `admin_media_browser_ops`
  (health summary, TMDB key, restarts, reset), `admin_display` (GET/POST
  `/admin/display/tube`: the CRT Look tab's state and `append_ops` onto
  `tube_request.json`; it never writes settings.json), `admin_remote` (`/`,
  `/connect`, manifests, `/admin/remote*` incl. the WebSocket, `/static`).
  Pure helpers: `admin_common` (response envelopes, sysinfo, atomic/staged
  writes, capped ZIP reads, `_sanitize_filename`), `admin_vpn_config`
  (WireGuard/provider/`.env` rules), `admin_tmdb`, `timezone_apply`
  (zoneinfo validation + legacy aliases, the UTC-report guard, `timedatectl`,
  the `.env` `TZ=` rewrite). Rules: route modules
  never import `admin` (cycle) — `ctx` (a SimpleNamespace) carries
  create_app state in and publishes shared closures out (`require_csrf`,
  `get_device_info`, `_prune_terminal_jobs`, ...); a new route goes in its
  area's module, never a lazy import inside a request (an OTA rsyncs the
  tree under a running process). **Test seams:** tests monkeypatch names
  on `admin`; names listed in `admin._ROUTE_SEAMS` reach the route modules
  as late-binding shims, so `monkeypatch.setattr(admin, "get_free_bytes",
  ...)` still works. Module STATE cannot be shimmed — patch it on its
  owner (`admin_security._csrf_tokens`,
  `admin_media_browser.PLAYBACK_PAUSE_MARKER`; deliberately not
  re-exported, so a stale `admin.` patch fails loudly).
- `static/` front end — plain classic scripts, no bundler, loaded by
  `index.html` in a fixed order sharing one global scope: `manager.js`
  (core: AppState, CSRF/API helpers, config, init, `escapeHtml`/`escapeJs`,
  modals — `test_escape_js.py` runs the real `escapeJs` from it),
  `manager_devices.js`, `manager_media.js`, `manager_roms.js`,
  `manager_playlists.js`, `manager_import.js`, `manager_settings.js`
  (backup, health, OTA, Network Doctor, Box health),
  `manager_media_browser.js`, then `vpn_settings.js`, then
  `manager_display.js` (the CRT Look tab, last; hidden while the kiosk
  reports Tube not offered). Inline `onclick=`
  handlers call global functions from any of them. Hoisting does NOT cross
  files: code that runs while a file loads (a top-level `const`
  initialiser, a top-level call) may only use names from that file or an
  earlier one. Bump a file's `?v=` in `index.html` whenever it changes.
- Features: video transcoding, playlist package import/export (ZIP), system monitoring
- **Transcode presets are MASTERS, not display formats** (retuned 2026-07-26).
  The kiosk scales stored content to whichever display mode is active, so
  keep the best master storage allows and let playback derive the rest.
  Aspect: playlist video is drawn in a **4:3** area (`video::four_by_three_rect`
  → 960x720 at 720p, 1440x1080 at 1080p output) — the deliberate CRT look.
  Since 2026-11 a master KEEPS THE SOURCE'S ASPECT (`media_probe.master_size`:
  covers the preset's 4:3 box, never upscaled, capped inside 1920x1080) and
  the kiosk places each video per video with the pure `video::place_picture`:
  **crop** (default) fills the 4:3 area, trimming the overflow; **fit** shows
  the whole frame inside it. Non-4:3 masters are never stretched (the old
  renderer stretched them) and never letterboxed inside a pillarbox. The
  choice is the video's `crop` flag (below); the upload's Framing option is
  only its starting value.
  | preset | 4:3 source stored at | note |
  |---|---|---|
  | `crt` | 640x480 | legacy / smallest files |
  | **`crt_hd`** | **960x720** | **default** — 1:1 at 720p output (a 16:9 source: 1280x720) |
  | `crt_fhd` | 1440x1080 | max detail, 1:1 at 1080p output, ~2.25x the files |
  | `modern` | = `crt_hd` | alias, kept for old clients |
  Note 640x480 was never a pixel-exact CRT path: the Pi 5 has no composite
  output, so CRT rigs go through an HDMI→composite converter and the signal
  is downscaled regardless — a higher-resolution master is strictly better
  for CRT too. Default changes affect NEW uploads only; existing files
  cannot regain detail they never had.
  **Every encode forces a keyframe at least every 2 s** (`-force_key_frames
  expr:gte(t,n_forced*2)`, frame-rate independent; scene-cut keyframes
  kept, since 2026-11): the Channel Guide joins a channel with a KEY_UNIT
  seek, which on the Pi 5 lands on the keyframe BEFORE the target, and
  libx264's default 250-frame GOP (~8.3 s at 30 fps) started channels up
  to 8 s behind their schedule. Existing files are not re-encoded, and a
  smart-upload that is already compatible is stored as-is (its own GOP).
  `test_upload_compatibility.py` measures the gaps with the real ffmpeg.
- **Per-video info `<data>/media_info.json`** (2026-11; kiosk ⇄ web file channel): `{"version":1,"videos":{"media/x.mp4":{"duration_s","display_aspect","crop":false}}}`, keyed by data-dir-relative playlist path or `movie:<tmdb_id>` for channel films. Only nondefault crop values are written: playlist paths default cropped (store `false` for whole), films default whole (store `true` for fill). Writers — the kiosk (`app/media_info.{h,cpp}`, background writer, never on the render loop) and the web admin (`web/media_info.py`, `media_probe.py`, `media_record.py`) — serialize on `flock` of the sidecar `media_info.json.lock`, never on the data file (replaced by rename). A web-side change touches the `media_info_reload_request` marker and the kiosk re-reads it. Videos with no length/shape recorded (on the box before the store existed) are filled once per web-admin process by `web/media_backfill.py` (a nice-10 thread, one ffprobe at a time, waiting while `/tmp/mdb_playback_services_paused` exists; `MAGIC_MEDIA_BACKFILL=0` disables, as the test conftest does). A playlist source known to be 4:3 is never stored or drawn uncropped (no control is offered for one). Clone prep ships a copy pruned to the shipping videos (`mdb_prune_media_info`). Backup/restore/import/migrate carry it; every deploy/OTA/release exclude list keeps it. Updaters older than the store (v1.11.0 and before — a box meets one again after a rollback) delete it on install, after backing it up: `web/media_info_recovery.py` (one daemon thread per web-admin start, waiting while the OTA marker exists; `MAGIC_MEDIA_INFO_RECOVERY=0` disables, as the test conftest does) merges `<BACKUP_DIR>/magic_dingus_box_cpp/data/media_info.json` back under the same lock — only missing entries/fields, never a value the live store has, never a playlist path whose file is gone — and records the copy's sha256 under the top-level `ota_backup_merged` key so a stale copy (newer updaters exclude it from the backup, so it lingers) is never merged again. Both writers must keep unknown top-level keys for that record to hold. The kiosk's CROP checkbox lives in the List overlay (past the last playlist) or the guide's Picture stop (above 00); the guide window always keeps a channel film whole.
- Data directory: `/opt/magic_dingus_box/magic_dingus_box_cpp/data` (configurable via `MAGIC_DATA_DIR`)
- **Uploads are paced so the kiosk's video reads go first** (2026-11,
  `web/upload_io.py`). The Content Manager and the kiosk share one SD card.
  - `create_app` sets `app.request_class = PacedUploadRequest`. A file part
    in any request over 1 MiB spools to a named `upload_temp/spool_<hex>`.
    The spool is written back with `sync_file_range` every
    `MAGIC_UPLOAD_FLUSH_MIB` (default 1; 0 = off) and then dropped from
    the page cache.
  - A route keeps an upload with `save_upload()`: a hard link to the spool,
    or a copy only where the link is refused. Never `f.save()` a spooled
    upload — that copy was half of the problem.
  - The upload routes carry `@background_io`: the thread's I/O runs in the
    idle class, restored when the route returns.
  - Measured on magicpi5 (`docs/superpowers/validation/2026-11-15-upload-sd-contention.md`):
    - main's spool + copy stalled kiosk-like reads up to 4–7 s, reloaded
      channels, blanked one for 3.7 min and once had the kiosk killed by
      its watchdog;
    - 1 MiB slices + idle class: worst read 0.35 s, no stall, and the
      2.57 GB upload took 236 s instead of 463 s.
  - What a kiosk read waits behind is how much write the card already has
    queued, so **any new bulk writer to the SD card must pace itself the
    same way**: `upload_io.WriteBackPacer`, as a package import's extraction
    does.
  - The kiosk unit's `IOWeight=1000` does nothing on the Pi kernel (no
    `io.weight`, no `io.cost`, no BFQ groups; kept as harmless, and the
    unit's comment now says so). Putting the kiosk in the
    realtime I/O class, or switching to the BFQ scheduler, was measured and
    does not fix this.
  - `IMPORT_PEAK_MULTIPLIER` stays 2. The startup `upload_temp` sweep
    removes spools left by a crash.
- **Server: gunicorn, ONE worker, gthread threads** (`web/serve.py`, since
  2026-10). `magic-dingus-web.service` still runs
  `python3 -m magic_dingus_box.web.wsgi` — that line stays: boxes ran it
  frozen until the 2026-10 unit converge, and an older updater's
  failed-install rollback can still leave any installed unit in place —
  and `wsgi.py`'s `__main__` hands over to `serve.main()`, which runs
  gunicorn when `python3-gunicorn` imports and **falls back to the
  Werkzeug server** otherwise
  (`MAGIC_WEB_SERVER=werkzeug` forces it). Rules, each load-bearing:
  - **`workers` must stay 1.** The uinput virtual gamepad, CSRF tokens,
    transcode/update job registries, pairing lock, Network Doctor and
    health single-flights and the live WS connection list are all
    per-process; two workers = two gamepads and half-working CSRF.
  - **Threads (default 32, `MAGIC_WEB_THREADS`)** bound concurrency; each
    connected phone holds one for the life of its WebSocket. Idle
    keep-alive connections don't hold a thread in gthread.
  - **`--timeout` (120 s) is a worker heartbeat, not a request deadline**
    in gthread — multi-GB uploads and all-evening WebSockets are never
    killed by it. `max_requests=0`: never recycle the worker.
  - **`create_app()` runs once, in the worker** (the arbiter never imports
    `admin.py`; `wsgi.py` builds `app` only when imported, not under
    `__main__`). Its startup work — upload_temp sweep, `/dev/uinput` open —
    must not run twice. `tests/test_serve.py` boots the real launcher under
    both servers and asserts this, plus Host/Sec-Fetch-Site checks, a WS
    reconnect storm and a streamed upload.
  - Delivery: `install_deps.sh` (fresh installs), `update.sh`
    `ensure_web_server_dep` (OTA — narrow `apt-get install
    python3-gunicorn`, never fatal, run only after the kiosk's verified
    start; the download is `timeout`-bounded, the dpkg install never is),
    and `deploy_cpp.sh` (calls the same function). Heartbeat file in `/dev/shm`, not the SD-card `TMPDIR`.
- **Box health + diagnostics** (Settings tab). `POST /admin/health/run`
  (CSRF) starts `sudo -n /usr/bin/timeout --kill-after=10 <secs> /bin/bash
  scripts/verify_box.sh [--with-services]` (the deadline enforced as root —
  a Python-side kill only reaches `sudo`, leaving the root run alive beside
  the next one) in a single-flight background thread (`box_health.py`; `--with-services`
  only when the Media Browser is unlocked); `GET /admin/health/status`
  returns the parsed sections/checks, counts and a plain-language
  `headline`, cached in `data/box_health_last.json` (wiped by
  `first_boot.sh` on clones; the OTA's rsync --delete drops it on update,
  deliberately). `GET|POST /admin/diagnostics/bundle` (`diagnostics.py`)
  streams a zip of system info, unit status, journal tails, the health
  result, kiosk_status.json, launcher logs and the VPN tunnel event log.
  **Everything in it passes
  `redact.py`**: exact values from `services/.env` / `flask_secret.key` /
  the TMDB key file, secret shapes (env assignments, JSON, headers, URL
  params, JWT, WireGuard keys, long hex), and a whole-line drop for any
  remaining password/psk/secret/token mention; `kiosk_status.json`'s
  `text_input.buffer` (the live TV keyboard — Wi-Fi password screen
  included) is blanked. Never add a file to the bundle without a redaction
  test; `FORBIDDEN_NAMES` refuses the known credential files outright.
- **VPN tunnel line**: native Proton WireGuard + forwarding uses the
  fresh sanitized `vpn_recovery/status.json` snapshot through
  `vpn_recoveryctl.py status --summary`. Ready requires current tunnel
  generation, verified traffic, a positive forwarded port and qBit readback;
  stale/missing/future snapshots are unknown. Box Health/Content Manager
  must not borrow success from old event logs. Unsupported configurations
  retain `vpn_events_summary.py` and the legacy seven-day/2000-line event
  log. Recovery/unknown does not disable cached local movie playback.

- **Time zone (Channel Guide clock)**: the Content Manager page posts the browser's `Intl` zone to `POST /admin/system/timezone` (`admin_system.py`, `timezone_apply.py`: validates against `/usr/share/zoneinfo` and aliases legacy names such as `Asia/Calcutta`, then `sudo -n timedatectl set-timezone`, rewrites `services/.env` `TZ=` when that file exists, and touches `RELOAD_MARKERS["timezone"]` = `timezone_reload_request`). A UTC report (`UTC`, `Etc/UTC`, `GMT`, `Etc/GMT`, … — what Firefox resistFingerprinting, Tor and Brave strict send whatever the real zone) never moves a box already on a named zone: `{"changed": false}`, `.env` untouched (`timezone_apply.keeps_named_zone`). **It runs on EVERY box, List style included** (clarified 2026-11-13): a correct system clock zone is right for the whole box, so the zone — and `services/.env` `TZ=` — follows the browser even on a box that never touches the Menu Style setting. The kiosk `unsetenv("TZ")`s at start-up so `/etc/localtime` decides, and the main loop's marker poll calls `tzset()` + `GuideClock::invalidate()` — no restart. The guide's clock/ticks follow the phone after the Content Manager is opened once.

## Key Dependencies

C++ (via pkg-config): `libdrm`, `libgbm`, `libegl`, `libgles2`, `libevdev`, `libgpiod`, `yaml-cpp`, `jsoncpp`, `gstreamer-1.0`, `gstreamer-app-1.0`, `gstreamer-video-1.0`, `gstreamer-gl-1.0`

Header-only: `stb_truetype.h`, `stb_image.h` (in `src/utils/`), `spdlog` (fetched via CMake FetchContent)

Python: Flask (for web admin only)

## Playlist Format

YAML files in `data/playlists/`. Item types accepted by the loader:
- `source_type: local` - Local video file (default when `source_type` is absent)
- `source_type: video` - Legacy alias for `local`; still accepted by the playback dispatch
- `source_type: youtube` - YouTube URL
- `source_type: emulated_game` - RetroArch game (path to ROM, `emulator_core`, `emulator_system`)

Prefer `local` when authoring — that's the canonical default and what `playlist_loader` produces when serializing. The schema is enforced inline in `magic_dingus_box_cpp/src/app/playlist_loader.cpp`; no JSON Schema file is tracked.

`magic_dingus_box_cpp/docs/PLAYLIST_FORMAT.md` exists only in some local checkouts (that directory is git-ignored), so treat `playlist_loader.cpp` as the schema of record.

## Controls

### Main UI
- **DPad/Axis X**: Navigate playlists
- **A/Enter/Space**: Select playlist item
- **Z**: Play/Pause
- **L/R Triggers**: previous / next item while a playlist plays (shuffle history in Master Shuffle); seek ±10s otherwise
- **Channel Guide style** (Settings → Display → Menu Style): PREV/NEXT (yellow/green, L/R, phone) = channel down/up, wrapping, with the guide open or closed; knob/D-pad up-down moves the cursor one row (clamped, onto the Picture/crop control above row 00); knob press / SELECT on a row tunes it and closes the guide, on the tuned row closes the guide while video plays, and retries that channel when nothing is playing; SELECT while the video is full-screen opens the guide
- **Pick Ahead controls** (Guide Mode: Pick Ahead): one short knob press / SELECT watches the highlighted channel; hold SELECT for **500 ms** to enter its on-now cell, then release without tuning. From full-screen playback, a tap opens the guide; a hold opens it and enters the tuned channel when eligible. Turn the physical knob or use up/down to step programmes; phone/pad left/right enters and steps along the row directly. A short SELECT on a future cell starts it whole from the beginning. Back (short Settings-button release) or stepping left before on-now returns to rows. PREV/NEXT still changes channels. Live mode, List style, menus and games keep their existing Select behavior; black/menu hold-volume remains independent.
- **PS-style pads**: Cross = select, Circle = settings, Triangle = play/pause, L1/R1 = previous/next (`input_manager.cpp` `map_button_to_action`)
- **C-Stick**: Seek ±5s
- **Rotary Encoder**: Velocity-sensitive video seeking with progress bar
- **B**: Settings menu
- **Q/Esc**: Quit

### In RetroArch
- Per-core button mappings live in `controller_mapping.cpp` (semantic tables) combined with a pad's `PhysicalProfile`; player 1 and player 2 resolve independently from whichever pad is on each port
- Modern pads (DualSense/DS4, Xbox, Switch Pro, 8BitDo) use the PS-style tables automatically (`retroarch/standard_layout.h`), wired or Bluetooth; exit = hold Select (Share/View/−) + press Start (Options/Menu/+)
- **Exit a game — direct quit, no RetroArch menu** (owner decision 2026-08-03; the RA menu "isn't needed at all" on a kiosk): N64-style pads = **Z + Start together, either order** (verified on a Pi 5, 2026-10-27); PS-style pads = hold **Select + press Start**. Bound from PHYSICAL controls in the style preambles (`SemanticMapping::exit_emulator`) so per-core RetroPad slot remaps can never move the gesture — the mupen table repurposes the select SLOT for N64 L, which is exactly how the old start+select combo silently became Start+L1 in N64 games. RetroArch honors these hotkeys from the PLAYER 1 pad only (accepted limitation with two pads). Auto-save-on-exit makes direct quit safe. **On N64-style pads Start is the hotkey-enable modifier and Z the exit button, never the reverse**: RetroArch withholds every other button from the game while the modifier is held, and Z is held during play (with Z as the modifier, Mario 64's Z+A backflip did nothing — owner report, Pi 5, 2026-10-27; `test_exit_gesture_binds.cpp` pins it).
- Auto-save state on exit, auto-load on start

## RetroArch Cores

10 cores installed via `--cores` flag (`magic_dingus_box_cpp/scripts/install_cores.sh`) — the 9 systems below, plus `parallel_n64_libretro` as the N64 backup. OTA also self-heals cores: `update.sh` scans the box's live playlists for referenced `emulator_core` values and runs `install_cores.sh` if any `.so` is missing from the runtime cores dir.

| System | Core | Notes |
|--------|------|-------|
| NES | `nestopia_libretro` | Digital input, analog-to-dpad mapping |
| SNES | `snes9x2010_libretro` | Digital input |
| Genesis/Mega Drive | `genesis_plus_gx_libretro` | 3/6-button support |
| PS1 | `pcsx_rearmed_libretro` | Analog pad type, requires BIOS (`scph5501.bin` in system dir) |
| PC Engine | `mednafen_pce_fast_libretro` | I/II + turbo buttons |
| Atari 7800 | `prosystem_libretro` | 2-button |
| Arcade | `fbneo_libretro` | 6-button layout |
| N64 | `mupen64plus_next_libretro` | Primary N64 core (`parallel_n64_libretro` is the backup with the identical core-option contract); per-title overscan crop in `launch_contract.cpp` |
| Dreamcast | `flycast_libretro` | Requires the 4 KB-page kernel (`kernel=kernel8.img` on Pi 5); no BIOS shipped — falls back to REIOS |

BIOS location: `~/.config/retroarch/system/`
Core location: `libretro_cores/` (app directory) or `/usr/lib/aarch64-linux-gnu/libretro/` (system)

## OTA Updates

- `scripts/update.sh` checks GitHub API for latest release
- Downloads tarball, backs up current installation, extracts update
- Rollback support if update fails
- **Never leaves a box without a kiosk** (2026-10): builds in `build.new/` and swaps it in only after `verify_kiosk_binary`; an "install in progress" marker (`/home/magic/.magic_dingus_box_backup.ota_in_progress`) + `magic-dingus-ota-recovery.service` restore the backup at the next boot after a power cut. The kiosk exits **69** (`src/platform/kiosk_exit.h`) when no display is connected — `update.sh` accepts that as a good start; keep the two in sync. rsync exit 23 is a FAILURE. Details: `OTA_UPDATE_GUARANTEES.md` "2026-10 hardening".
- **System units converge** (2026-10, `scripts/converge_system_units.sh`):
  every delivery path makes `/etc/systemd/system` equal to the tree's unit
  files — `setup_memory_tuning.sh` step 1a runs it (deploy, OTA incl. the
  OLD updater's first hop, first boot, source-box sync), and a rollback
  run by an updater that has the converge runs the RESTORED tree's copy
  (or a stashed copy with `--tree` when that tree predates it;
  `rollback_internal` only after a complete restore). Rules:
  - **A unit fix is a unit-file edit, never a drop-in.** Drop-ins are only
    for per-box values (`audio-service.conf`'s real uid) and posture tied
    to other state (`memory-protect.conf` + the slice companion). An
    operator's own drop-ins are never touched.
  - **A new unit needs a `POLICY` row** (gate base/mb, if-absent
    skip/install/enable/enable-now, on-change none/try-restart/rearm,
    redundant drop-in); `tests/local/converge_units_table.bats` fails
    without one, and refuses `install`/`enable` for a unit whose ExecStart
    is a `/usr/local/bin` helper (only `setup_services.sh` creates those).
    Unit files live in `systemd/`, `magic_dingus_box_cpp/systemd/` or
    `magic_dingus_box_cpp/scripts/{missing_search,episode_priority}/` only.
  - Installed units' enablement is never changed; masked (symlinked)
    units are never written; the kiosk, web admin and OTA recovery are
    never restarted or retired; MB units are installed/started only with
    `services/.env`; every start/stop is `--no-block` (it runs at boot).
  - A unit the tree stops shipping is disabled and removed (from
    `/var/lib/magic-dingus/system_units`, the installed set of the last
    run) — that is what makes a rollback remove a unit the rolled-back
    release added.
  - **Deleting a unit from the tree retires it on EVERY box** (the next
    converge disables and removes it), and nothing brings it back
    reliably: a rollback to the release that still shipped it reinstalls
    it only when the RESTORED tree's `POLICY` row installs it when absent
    (`install`/`enable`/`enable-now`; an `mb`-gated one only with
    `services/.env`), and never restores its previous enablement — an
    `enable` row comes back enabled even if the owner had disabled it, an
    `install` row comes back disabled. A `skip` row (the harness units,
    the port-80 redirect, cpu-performance, wifi-powersave, the
    `/usr/local/bin`-helper MB units) is never reinstalled at all. So keep
    a deleted unit's file for one release, or accept that a rollback won't
    bring it back.
  - **It is the only writer of unit files.** Every other script that
    installs a unit — `setup_services.sh`, `deploy_cpp.sh`,
    `setup_ota_recovery.sh` (still run by `update.sh` before it writes the
    in-progress marker), `setup_audio_service.sh`,
    `setup_harness_services.sh`, `install_deps.sh`, the clone tooling,
    `scripts/setup_pi.sh` — calls `converge_system_units.sh --only <unit>`
    (writes that unit from the tree whatever its row says, daemon-reloads
    if it wrote; never enables, starts, retires or touches drop-ins) and
    keeps its own enable/start. `converge_units_table.bats` fails on any
    other script writing a `.service`/`.timer` into `/etc/systemd/system`,
    and on a tracked unit whose name fails `UNIT_NAME_RE`. `deploy_cpp.sh`
    syncs the git-tracked root `systemd/` into the box tree and deletes the
    copies of `magic_dingus_box_cpp/systemd/` units that deploys before
    2026-10 staged there (the converge's directory precedence still
    resolves such a shadow to the `magic_dingus_box_cpp/systemd/` file).
  - `verify_box.sh` FAILs drift (`--check`: DRIFT/MISSING/STALE; a leftover
    fix drop-in is a WARN); `sync_source_box.sh` pushes every repo unit
    file into the source box's tree and refuses an image without converged
    units.
  - A failed-install rollback and the power-cut recovery (which runs the
    backup's `update.sh`) are run by the OLDER updater, so on the hop INTO
    the release that ships the converge, or from any release ≤ v1.10.0,
    they cannot converge back; only the user-initiated rollback (the
    installed, newer updater) always can. So the release that ships the
    converge must change no installable unit: every unit an install path
    can put on a box stays byte-identical to the previous tree's (it only
    deletes the six legacy `magic-mpv*`/`magic-ui*` files, which nothing
    ever installed), which makes "kept the new units" equal "converged to
    the restored tree". The same holds for any unit-changing release a box
    on ≤ v1.10.0 can reach in one hop (boxes skip releases): until no such
    box remains, a release that changes a unit must also be safe with a
    pre-converge tree.
- **The kiosk is stopped once, only for the swap + restart** — not before
  the rsync. A source build (no usable pre-compiled binary) compiles in
  `build.new/` while the OLD kiosk keeps the TV on, when the box can
  afford it: `build_memory_plan` (pure, table-tested in
  `test_update.bats`) decides from board + `MemAvailable` measured with
  the kiosk up — ≥1300 MiB → `-j2`, ≥700 MiB → `-j1`, else pause the Media
  Browser services via `playback_services_pause.sh` and re-measure, else
  the old behaviour (stop the kiosk first, `-j2`). Unknown board or a
  kiosk that isn't `active` → old behaviour. Paused services are resumed
  on every exit path (post-compile, `fail_install`, EXIT trap). The
  compiler runs at `oom_score_adj 1000` + nice 19; an OOM-killed build is
  retried once with the kiosk stopped at `-j1`. The stop must stay BEFORE
  the swap: `build/` is the kiosk's `WorkingDirectory=`. Details:
  `OTA_UPDATE_GUARANTEES.md` "The TV stays on while a source build
  compiles".
- Triggered via web admin `/admin/update/*` endpoints (`version`, `check`, `install`, `status/<job_id>`, `rollback`, `channel`) — NOT `/api/update/*`
- **Update channels: `stable` (default) / `beta`** — one word in `<install>/config/update_channel` (absent = stable; `/config/*` is excluded from every OTA rsync). Stable queries `releases/latest` (GitHub never returns prereleases there — the request is byte-identical to pre-channel updaters, which is why boxes on ≤1.10.0 can never see a beta). Beta queries `releases?per_page=20`, ignores drafts, takes the highest version across stable + beta. Versions are `X.Y.Z` or `X.Y.Z-beta.N` ONLY (`VERSION_RE` in update.sh, `_OTA_VERSION_RE` in admin_updates.py, the tag check in release.yml — change all three together), ordered by update.sh's pure-bash SemVer `version_cmp` (never `sort -V`: it ranks `1.10.1` below `1.10.1-beta.1`). No channel ever offers a downgrade. Set via `update.sh channel [stable|beta]` or the Content Manager's Advanced toggle. Tag `vX.Y.Z-beta.N` → release.yml publishes a GitHub prerelease; betas reuse `## [Unreleased]` (no beta changelog headings). Clones: `prepare_for_cloning.sh` refuses a beta box, `first_boot.sh` deletes the flag, `verify_box.sh` WARNs. Operator workflow: `magic_dingus_box_cpp/docs/RELEASING.md`. Never mention betas in `OWNER_GUIDE.md` (customer-facing).
- **Rehearsing an OTA before a release** (`tests/ota_rehearsal/README.md`): `tests/ota_rehearsal/run.sh` replays OLD→NEW→rollback in arm64 containers (no Pi); `PI_HOST=magic@<ip> tests/ota_rehearsal/hw_rehearsal.sh --yes` does it on ONE real box — downgrade to OLD from real GitHub, strip the system state a field box lacks (`field_state_<old>.txt` + git-derived units/drop-ins), install NEW through the OLD web admin against an on-box fake GitHub, verify, roll back, then restore this checkout and diff against the pre-run snapshot. `--dry-run` prints every command and touches nothing; an aborted run prints its remaining steps and `--restore-only <logdir>` finishes them. A new OLD baseline needs its own `field_state_<X.Y.Z>.txt`.

## Media Browser (Movie Playback + Downloads)

The Media Browser is a sub-mode of the kiosk that provides movie discovery, downloads, and playback through a Radarr / Prowlarr / qBittorrent / Gluetun stack. Architecture summary:

### Data flow

- TMDB → BrowseScreen / SearchScreen (movie discovery)
- Radarr → DetailScreen (library state, queue management). An unanswered library read is never "not in your library" (`decide_library_verdict`): the page uses the last list Radarr gave it, else shows CHECKING YOUR LIBRARY with no buttons, and re-asks every 2 s until answered. Radarr is stopped for every FullPause movie, so this is the normal state for the 20-40 s after one
- Prowlarr → AVAILABILITY readout on Detail (release-search seeders, async background thread). Counts only what `release_playability.h` says this box can play, and gives way to "Not out at home yet" when `detail_logic.h` `not_out_at_home()` says so (TMDB `release_dates` types 4-6, else 90 days after cinemas; never on missing data or an unset clock)
- qBittorrent → QueueScreen live overlay (real-time progress; Radarr's queue cache is 30-60s stale)
- Gluetun → VPN tunnel for all torrent traffic with NAT-PMP port forwarding
- GStreamer playbin → PlaybackScreen (hardware H.264 decode on Pi 4, software decode on Pi 5, software HEVC fallback on both)

**TV playback (Phase 3):** TV is fully play-capable, not just browsable.
SeriesDetailScreen offers a per-episode picker backed by a live Sonarr
`/episode` fetch (files land between polls, so the picker never trusts a
cached season map), and PlaybackScreen resumes mid-episode via the
`load_file` start parameter. Watch state persists through `WatchStore` —
30-second checkpoints during playback plus mark-on-EOS — into the SQLite
`media_browser.db` (schema migration v3). The store's API is
main-thread-only by contract and does no disk I/O after `open()`: reads
are served from an in-memory mirror of the table (loaded once), writes
update the mirror and are queued per key for the store's own writer
thread (latest position wins, watched only ratchets up), which is the
only thread that touches SQLite while the store is open. A write that
fails on disk is logged once and stays visible in the mirror until the
kiosk restarts. The DB file is deploy-excluded so a redeploy never wipes
watch history. At episode end, a next-episode countdown (8 s) reloads the
pipeline in place — no screen transition — and at season end an offer
card feeds the existing Start-Season-N monitor+search flow. The Library
grid mixes movies and TV in one rail; its Unwatched filter uses real
per-series watched counts with season 0 (specials) excluded from the
episode totals. The Library keeps every Sonarr series, including
shows with nothing on disk (drawn dimmed with a NOTHING DOWNLOADED tag) —
only Remove takes a show out; origin: Game of Thrones vanished from the
grid after its last season was deleted (2026-08-22).

### Movie channels, daily lineups and Pick Ahead

Movie channels are synthesized from downloaded Radarr films only when
`MEDIA_BROWSER_ENABLED`, `playback.media_browser_unlocked` and
`MenuStyle::ChannelGuide` are all true. They are absent in List style and
MB-OFF builds; daily lineups and Pick Ahead work in both builds. Relocking
or leaving guide style promptly exits a playing channel film. A healthy
VPN is required to refresh Radarr, but cached locally available films can
remain on the guide while the tunnel is down.

Every channel needs **at least 3 eligible films**. At most **8** survive:
MOVIE MIX always stays, followed by the seven fullest eligible categories
(stable table order breaks ties); display order stays as below. Genres and
certifications match case-insensitively. Pi 4B's runtime profile permits
known `x264`, `h264`, `avc` codecs; empty (unreported) codec metadata remains
eligible. Pi 5/Unknown have no codec allowlist.

| Channel | Membership |
|---|---|
| MOVIE MIX | Every eligible downloaded film |
| KIDS | G or PG **and** Family or Animation; never PG-13, R, NR or unrated |
| CLASSICS | Known year before 1980 |
| COMEDY / DRAMA | Comedy / Drama respectively |
| ACTION & ADVENTURE | Action or Adventure |
| SCI-FI | Science Fiction or Fantasy |
| THRILLERS & CRIME | Thriller, Crime or Mystery |
| HORROR / ROMANCE | Horror / Romance respectively |
| WAR & HISTORY | War, History or Western |

Stable saved identities are `movies:<type>` (`movies:mix`, `movies:kids`,
`movies:classics`, `movies:comedy`, `movies:drama`, `movies:action`,
`movies:scifi`, `movies:thrillers`, `movies:horror`, `movies:romance`,
`movies:war`). Movies never enter channel 00's Master Shuffle pool.

`MovieLibraryStore` reads `data/movie_library.json` at boot, fetches once
the tunnel is healthy and then every **15 minutes**, and atomically writes
snapshots on its worker. The same cadence revalidates the cached drive
mount and files even offline; playback failures request an immediate worker
check. Fetch failures retain the full cache, while an absent drive publishes
no available films. Ordinary refresh/reordering/removal preserves the
already loaded film by identity/copy through its end. Snapshot, drive/file
checks, Radarr requests and quiet-mode memory reads run on workers; the new
render-loop paths only publish cached facts and schedule pure decisions.
Shutdown includes a bounded snapshot flush before `_exit()`.

Movie rows read **OFF THE AIR · BACK AT 6:00 AM** from **1:00–6:00 AM
local** and cannot be tuned. A live movie cuts at 1 AM, parks on 00 and
remembers its movie-channel identity for 6 AM return. A viewer channel
choice cancels automatic return. Settings → Display → **Guide Mode:
Live / Pick Ahead** is shown only in Channel Guide style, default Live.
Pick Ahead browses programme starts before the exclusive **now + 24 h**
horizon; one short SELECT watches, and a **500 ms** hold enters programme
selection without tuning on release. SELECT on a future cell starts at
zero with **ON DEMAND** above the title. The shared timeline always spans
**20 minutes on Modern TV / 15 minutes on CRT**, with five-minute ticks.
Future selection pans that fixed window to the selected programme
start's local five-minute floor; long films stay clipped, with continuation
chevrons at either visible edge they cross. Playlist cells keep their
widths on the same time axis.

When the visible window crosses 1 AM, the movie-channel gap reads
**OFF AIR · BACK AT 6:00 AM**, or **OFF AIR** where the full label will not
fit at the existing text-size floor. The gap cannot be tuned. The panel
supplies the return time and the last film's NEXT identifies the actual
next film at 6 AM (CRT retains its reduced panel detail). These are guide
presentation changes; the live 1 AM cutoff and whole selected-programme
playback are unchanged.

A chosen programme plays whole across day/time-zone changes and 1 AM,
then rejoins live programming while boundedly skipping the programme just
watched (including adjacent shuffle-pass repeats). With no distinct film
left tonight it parks on 00, preventing an early-end bounce into the same
film until its airing closes, then returns at 6 AM. With no playable
fallback it stops/excludes exhausted channels instead of retrying forever.
The tuned panel retains the actual chosen title/progress and ON DEMAND
after 1 AM, while schedule rows stay OFF THE AIR.

Full-screen channel films use the screen without 4:3 confinement or bezel
art, preserving the whole picture by default (source-aspect bars may
remain). Picture/fill is remembered per film as `movie:<tmdb_id>` in
`data/media_info.json`; a film in the guide window always shows whole.
Channel viewing never writes `WatchStore`, resume positions or watched flags.

**Privacy:** the library snapshot contains private titles. Deploy/OTA and
release archives exclude it and its `.tmp`; CMake staging excludes them too.
Live-clone prep, first boot and destructive golden-image prep remove them.
The exact qBit ownership journal, `.services`, `.services.claims` and their
`.tmp` siblings receive the same delivery exclusions; live-clone prep stashes
and restores the source's committed journals, while new clones discard them.
The existing TMDB metadata network privacy note still applies below.

### When a service doesn't answer

Radarr and Sonarr are stopped for every FullPause film and unreachable while
the VPN is down; TMDB needs the internet. **An empty screen may only ever mean
"empty"**, never "no answer":

- `media_browser/saved_lists.{h,cpp}` keeps the last good body of Radarr's and
  Sonarr's library and the first page of the four charts, in memory and in
  `data/media_browser.db.saved-<key>.json`. The name is deliberate: every
  updater, deploy, clone and first-boot script already keeps or wipes
  `media_browser.db*`. `get_library_checked()` still reports a failure as a
  failure; `last_known_library()` / `saved_chart()` are the explicit fallback.
- **Library** starts from the last known lists and keeps each service's last
  good one while that service is down, with a line saying it may be old.
- **Detail** opens an owned film at once from its library record, Play
  included; TMDB only decorates it (`detail_page_mode`).
- **Marquee** puts the saved chart up at once and refreshes behind it, keeping
  the cursor on its title. A failed load is `LoadFailed` ("trying again"), not
  "No movies in this category", and retries every 10 s; a library that didn't
  answer is re-asked every 5 s.
- Not covered: TV episodes. SeriesDetail needs Sonarr's episode list to play.

### Playback hardware notes

- **Pi 4**: `v4l2h264dec` (hardware H.264) is rank-promoted and used by default
- **Pi 5**: has NO hardware H.264 decoder (BCM2712 dropped the block); the rank promotions are no-ops there and playbin falls through to `avdec_h264` (libav software, ~20% CPU for 1080p on the A76s — validate headroom on the 2GB board)
- `v4l2slh265dec` (V4L2 stateless hardware HEVC, both boards) is **disabled** — SAND pixel-format negotiation bug with GStreamer 1.22-era Bookworm; falls back to `avdec_h265` (software, ~30-50% of one core for 1080p 8-bit Main profile). NOTE (2026-07-22): production Pis actually run **Trixie** with GStreamer 1.26, where the SAND fix landed — the disable is now conservative and re-testable (see CLONING.md "HEVC experiment")
- AV1 has no hardware decoder; software-decode at 1080p+ is unwatchable
- Required system package: `gstreamer1.0-libav` (codified in `magic_dingus_box_cpp/scripts/install_deps.sh`)

### Playback contention guard (torrents vs. the video pipeline) — memory-gated

Torrent traffic and the resident service stack contend with the video
pipeline, so playback quiets them — and since 2026-08-11 the HOW is
decided **per session from measured memory**, not statically per board:
`platform::service_quiet_mode(profile, read_mem_available_kib())`,
selected on `MovieQuietMode`'s worker for Media Browser and movie-channel sessions. History: the old static
"Pi 5 trickles" split shipped a stutter regression when the stack
outgrew the July measurement behind it (768 MB in zram swap, 300k major
faults in the kiosk mid-movie — freeze, then silent fast-forward
catch-up).

- **FullPause** (Pi 4B/Unknown always; ANY trickle-profile board whose
  MemAvailable at play start is under `kServiceQuietMemFloorKiB` =
  1.5 GiB): qBit stops only currently active hashes + `playback_services_pause.sh pause`
  stops the arr/Byparr containers. The floor is deliberately above a
  2 GB board's reachable ceiling (~1.3 GiB fresh-boot): Trickle was
  HARDWARE-DISPROVEN there — with upload choked, cgroup MemoryLow
  protecting the kiosk, and zero active downloads at 940 MiB available,
  resident service ticks alone still froze the pipeline ≥3 s about once
  a minute; only the full pause ran clean. Do not lower the floor
  without an equivalent hardware session behind you.
- **Trickle** (trickle-profile boards with ≥1.5 GiB available — i.e.
  4 GB+ units): qBit's *alternative speed limits* engage instead, and
  downloads keep progressing through the movie. Rates are converged at
  every kiosk startup via `configure_alt_speed_limits(2 MiB/s down,
  8 KiB/s up)` (bytes-unit fields — see qbittorrent_client.h). Upload
  is near-zero by design: seeding is the expensive direction (8x read
  amplification measured with no page cache — 122 GB read to upload
  18 GB off the same SSD the movie streams from). Near-zero, not zero:
  0 means UNLIMITED to qBit. qBit 5.x has no explicit-set endpoint for
  the mode, so `set_alt_speed_limits_enabled()` reads first, toggles
  only on mismatch, and re-verifies.
- **Games: FullPause on EVERY board** through a Game claim on the same
  `MovieQuietMode` executor. Channel grace and MB releases cannot resume
  services while that claim survives.
- **Startup recovers only kiosk-owned changes:** the executor reads
  `data/qbit_paused_by_kiosk` (version-2 JSON: exact hashes and owned alt cap)
  and `data/qbit_paused_by_kiosk.services` (owned container names), with
  `.services.claims` tracking the kiosk and process-scoped OTA leases. Recovery
  is serialized before claims, with idle retries. Legacy bool markers
  never authorize resume-all; a fresh pause may migrate one by observing
  current activity, leaving old stopped torrents unowned.
- **Shared claims:** MediaBrowser, MovieChannel and Game use one executor.
  A channel film claims while actually playing and releases only after
  **120 seconds** continuously without a channel film; channel surfing
  retains the claim. MB leave releases its own claim, and so does an MB film
  paused (or left on a season-end card) for **10 minutes**; play claims it
  again (`kPausedFilmGraceS`, `PlaybackScreen::tick_quiet_hold`). Before
  that, a film paused overnight kept every download and service stopped for
  14 hours (2026-12-21). Only the final claim
  restores accumulated consent; a FullPause escalation survives weaker
  claims until then. Pending selections are conservative and cancellable;
  deferred adds wait for aggregate FullPause to clear before readiness checks.
- **Exact ownership:** qBit records observed active hashes and kiosk-owned
  alt-cap intent before mutation, under the existing marker's version-2
  journal. It starts only those hashes and clears only that owned cap.
  The service helper records only running, unpaused allowlisted containers;
  operator-stopped/paused work remains untouched. HTTP observation and a
  simultaneous operator edit cannot be atomic (qBit has no compare-and-set).
  Unreadable/legacy records never authorize blanket restoration.
- **OTA overlap:** `update.sh` passes `ota:PID`; the helper serializes kiosk
  ownership and PID/birth-time OTA leases in `.services.claims`. A live
  updater's claim survives kiosk startup recovery; stale leases can retire.
  Services resume only when the last claimant releases, using the exact
  recorded set and the existing recreated-netns fallback.
- **Box-side half of the same fix** (`setup_memory_tuning.sh`, run by
  deploy_cpp.sh, update.sh OTA hook, first_boot.sh, and
  sync_source_box.sh): kiosk `MemoryLow=512M` drop-in + system.slice
  companion (slice-level protection is REQUIRED or the service-level
  one is silently inert), `vm.page-cluster=0` for zram, and
  `cgroup_enable=memory cgroup_memory=1` appended to cmdline.txt (the
  Pi firmware disables the memory controller by default; reboot
  required to arm). `verify_box.sh` fails a box whose controller or
  kiosk memory.low is missing. The same kiosk drop-in carries
  `OOMScoreAdjust=-500` (the OOM killer takes a self-restarting
  container, never the kiosk; `verify_box.sh` checks it). It is also
  where installed systemd units converge to the tree (step 1a,
  `converge_system_units.sh`, 2026-10 — see "System units converge" under
  OTA Updates): unit fixes ship as unit-file edits and every delivery path
  installs them. The hand-written fix drop-ins it used to write
  (`stop-timeout.conf`, the storage-attach and smoke-test
  `mdb-timeout.conf`, the missing-search `mdb-boot-delay.conf`) are removed
  by the converge once each unit matches the tree — one of them, an empty
  `OnBootSec=` that resets EVERY trigger, stopped the missing-search timer
  for 10 days (2026-10-14).
- **No grace period on that stop** (`docker stop -t 0`, 2026-12-26): Radarr,
  Sonarr and Prowlarr had outlasted the old 2 s 24 times out of 24 on
  magicpi5 and were killed anyway. Services gone 1.0-1.3 s after the script
  starts, was 3.9-7.4 s. It does not change how fast a film opens; what does
  is services having been (re)started in the minute before (0.45 s against
  1.1-2.5 s to the first picture, real films, player run on its own).
  Freezing them instead (`docker pause`) brings Movies back in under 1 s
  rather than about 12 s, but keeps their memory resident: that was the
  original design and it froze films on a 2 GB Pi 4B. Don't bring it back
  without a full-length film on the TV.
- **The kiosk's own memory** (`utils/malloc_tuning.h`): two glibc arenas for
  the whole process (`limit_malloc_arenas()`, first line of `main()`) and
  `release_free_memory()` on the pipeline control thread after every Stop.
  Before that 29 per-thread arenas held 234 of the kiosk's 345 MB. The VPN
  controller's catalog reads do the same (`catalog.release_memory`).
- **Byparr is the one capped container** (`mem_limit: 700m`,
  `memswap_limit: 1400m` = RAM + swap). Uncapped, its browser ran a 2 GB
  Pi 5 out of memory 15 times in five days (2026-12-17 to 21): every
  >10 s kiosk freeze (13-33 s) and all six watchdog restarts that week
  were those global OOM kills, set off by opening a film page (the
  availability search) or the 4 h missing search. The process was always
  the browser's add-on host at 1.6-2.1 GB. By elimination that is uBlock
  Origin, which Camoufox force-loads and whose background page is the only
  one there (the runaway was not reproduced on a test page); the compose
  entrypoint replaces its manifest with one that runs nothing. Sizes measured on hardware without it: 530 MB for
  one page, 1250 MB for three at once. qBittorrent stays uncapped (its
  ~1 GB peak is reclaimable page cache). Ranking for a global OOM: Byparr
  `oom_score_adj: 800`, qBittorrent `300`, kiosk `-500`. To count kills use
  `journalctl _TRANSPORT=kernel | grep "Killed process"`; `-k` shows only
  the current boot. `CONSTRAINT_MEMCG` = contained, `CONSTRAINT_NONE` = the
  whole box ran out.

### Quality configuration (3-layer enforcement)

1. **Quality profile "Any"** — only allows 720p/1080p HDTV/WEB/Bluray (no SD, no 4K, no Remux)
2. **Custom Format scoring** (sums vs `minFormatScore = -200`):
   - AV1: -1000 / Remux: -500 / HEVC 1080p+: -500 / HDR: -500 (all rejected even with the full +80 preference bonus)
   - **Release groups, RETUNED FOR PI 5 (2026-07-26)**: split into
     `Quality release groups` (+30: RARBG/SURGE/EVO/FGT/TGx) and
     `Low-bitrate size-optimized groups` (**-30**: YIFY/YTS/GalaxyRG/
     ION10/QxR). These were ONE format at +30, which stacked with
     x264's +50 so a low-bitrate YIFY encode scored +80 and beat a
     better release at +50 — the rules optimized for file SIZE while
     claiming to optimize quality. Correct on the Pi 4B (hardware
     H.264, tight storage); wrong on Pi 5, where 1080p software decode
     measured 36% of 400% CPU (H.264) / 41% (HEVC) — ~3.5 of 4 cores
     idle. YIFY still nets +20 so it stays eligible when nothing
     better exists; it just stops winning. The pre-split format name
     is kept in `SCORE_MAP` scored **0** to neutralize it on boxes
     provisioned before the split (the profile reconciler only
     rescores formats named in the map, so removing the line would
     leave those boxes on the old +30 bias forever).
   - **Scam executables: -10000** (regex matches `.exe/.bat/.scr/.cmd/.com/.vbs/.lnk/.msi/.ps1/.app/.jar/.hta` in title — observed live: malware .exe payloads posted by trash indexers for new theatrical releases)
   - **Scam aggregator branding: -10000** (regex matches `uindex.org`, `fxnow`, `123movies`, `fmovies`, `gomovies`, `putlocker` in title — these prefix patterns reliably correlate with content-is-garbage releases)
   - **English-audio rule: TWO formats at -10000 each** (owner decision
     2026-08-13, "no foreign audio on English content"), in Radarr AND
     Sonarr — Sonarr had no language gate of any kind before this.
     `Release language is not the original` is a **LanguageSpecification**
     with `value: -2` (Original) + `exceptLanguage: true` — it fires when
     any language other than the title's own original language is present,
     so an English show rejects a French release while *Parasite* still
     accepts its Korean one (verified live: 118 Korean-tagged Oldboy
     releases, zero language-rejected; the English-dubbed ones all -10000).
     `Non-English title signals` is the title-regex backstop: non-Latin
     script plus foreign-dub and **multi-audio** markers (`MULTi`,
     `TRUEFRENCH`, `VOSTFR`, `SUBFRENCH`, `VFF/VFQ/VFI/VFB`, `DUAL AUDIO`,
     `GERMAN.DL`, `iTA.ENG`-style language pairs). Both are load-bearing:
     `Game Of Thrones S03 MULTi (1080p) BluRay x264 PopHD` (French audio)
     was parsed as **English** — i.e. as the Original — so the language
     spec passes it and only the regex catches it; conversely
     `Game of Thrones S03 FRENCH LD HDTV` matches no marker the regex
     dares carry (a bare language name marks the ORIGINAL on a foreign
     film, so blanket-rejecting it would make world cinema unobtainable)
     and only the language spec catches it. Both verified against live
     indexer searches on 2026-08-13. **Bare `Dual` / `DUB` / `3xDUB` /
     `MVO` / `AVO` / `DVO`** count too since 2026-12-26, only AFTER a year,
     SxxEyy or resolution ("Dual" is also a 2022 film): `x264.Dual`
     copies scored +50 and played their other language. Radarr matches a name with
     everything before the year cut out (`/api/v3/parse` →
     `simpleReleaseTitle`), so labels in front of the year are invisible.
     Hence two more layers that read the real tracks: the player picks the
     English one (`video/audio_track.h`; also over a foreign film's own
     first track, when the file carries an English dub), and the
     auto-blocklist script replaces an English film that arrived with none.
   - x264: +50 / Trusted groups (YIFY/GalaxyRG/RARBG/SURGE): +30 (preferred)
3. **Quality definition size limits**: 720p ≤60 MB/min, 1080p ≤100 MB/min.
   *Preferred* sizes raised 2026-07-26 for Pi 5 (720p 25→40, 1080p
   40→70 MB/min): the box is not decode-limited and the library SSD
   had 175GB free, while actual grabs were landing at 2.5-3.4 Mbps
   against a ~13 Mbps ceiling.
4. **Post-completion auto-blocklist** (`magic-dingus-auto-blocklist.timer`): catches the long-tail of scams where the release title is legit-looking and slipped past layers 1-3, but the actual downloaded content is junk (executable file, "no videos in folder", "unsupported extension"). See Service operations below.

Net effect: every grab is x264 H.264 in the 720p-1080p range, 1-3 GB typical, hardware-decoded smoothly. Scams that get past pre-grab filters are auto-blocklisted within 15 minutes post-completion.

### Family-safe filter (R-rated kept, porn blocked, 3 layers)

1. **TMDB request-side**: `include_adult=false` on all list endpoints
2. **TMDB parser-side**: drops entries with `adult: true`; `parse_movie_detail` returns `nullopt` for adult IDs
3. **Prowlarr search-side**: restricted to Newznab Movies categories (2000-2080); `kAdultMarkers` regex filter on result titles drops porn-studio watermarks (`brazzers`, `bangbros`, `naughty america`, `evil angel`, `kink.com`, `pornhub`, `blacked.com`, `vixen.com`, `xxx parody`, `pornstar`, etc.). Bare anatomical terms intentionally excluded so legitimate films like "Deep Throat (1972)" and "Sex and the City" still surface.

### Confirm Remove flow (4-step orphan-proof cleanup)

1. Cancel any active Radarr queue items for the movie
2. Walk Radarr history → ask qBit to delete every torrent ever associated with the movie (catches finished+seeding torrents that step 1 misses). Use `/api/v3/history/movie?movieId=N`: the paged `/api/v3/history` filters on `movieIds` and silently ignores `movieId`, so until 2026-12 every Remove purged the last ~24 torrents of OTHER movies with their data. `get_movie_download_hashes_checked` also drops any record that names another movie
3. `Radarr.remove_movie(deleteFiles=true)` — removes movie record + library file
4. Return to Library

### Confirm delete Season N flow (per-season orphan-proof cleanup)

TV's episode picker offers a trailing "Delete Season N…" row (arm on
first press, confirm on second — `series_detail_logic.h`) that runs
the same orphan-proof shape as Confirm Remove above, scoped to one
season instead of the whole series, on a background worker so the
render thread never blocks:

1. Unmonitor the season AND its episodes individually — the two flags
   are independent and `SeasonSearch` skips unmonitored episodes, so a
   season-only unmonitor would leave the episodes armed and make the
   re-monitor on the way back in meaningless. **This does NOT stop the
   re-grab** — see the guard in step 3b
2. Read the season's Sonarr history (authoritative; a failed read
   aborts here, before anything destructive)
3. Cancel the season's live queue rows with `blocklist=true`
   (which already carries `skipRedownload=true`)
3b. **Hold an `AutoRedownloadGuard` across steps 3-6**: switch Sonarr's
   global `autoRedownloadFailed` off, and restore the original value on
   EVERY exit path — normal, abort, and exception. Hardware, 2026-08-13:
   step 4's mark-as-failed makes Sonarr fire an **explicit
   `EpisodeSearch` by episode id**, which bypasses `monitored=false`
   entirely; live deletes re-grabbed 5 s and 4 s later, telling the user
   to press a button to download a season already reading `downloading`.
   There is no per-request opt-out — `skipRedownload` binds on the queue
   DELETE but is silently ignored on `POST /history/failed/{id}` — so
   the global flag is the only lever. If the guard cannot arm, ABORT:
   deleting without suppression is the defect. If the restore is
   defeated after 3 retries, the toast must SAY so — a stuck-off flag
   stops auto-retry of failed downloads for every SERIES on the box
   (Sonarr's `autoRedownloadFailed` is a Sonarr-only config field;
   Radarr has its own separate config and is unaffected), and no
   kiosk screen shows it
4. Mark the season's history records failed, which blocklists the
   release(s) so the same bad copy can't be the answer to the next
   search. **Grabbed records, with imported as a FALLBACK** — not
   both: probe P2 verified `POST /history/failed/{id}` against a
   GRABBED record only, so imported ids are used solely when there is
   no grab record at all (a manually imported release). Trying
   imported first would put the one scenario the fallback exists for
   — Sonarr refusing an imported id — in front of the grabbed ids the
   abort-on-refusal rule would then never reach
5. Purge the season's torrents from qBittorrent with their downloaded
   data (warn-and-continue — a torrent already gone doesn't block the
   rest)
6. Delete the season's episode files, from a fresh listing taken at
   this point — the only destructive step, and always last
7. Return to the season list; toast confirms the season was removed

**Abort rule**: any read or mutation in steps 1-4 that can't get an
authoritative answer aborts before step 6 runs and says why in a
toast — retry is always safe, since nothing destructive has happened
yet. Every abort message is composed by ONE lambda that reads both
cleanup counters, so a step-4 abort still discloses that step 3's
cancels (`removeFromClient=true`) already took their partial data,
and a step-6 abort still discloses step 5's torrent purge. The
success toast likewise names what did NOT happen: with no grabbed and
no imported history record, nothing was blocklisted and the same copy
can come back. A `std::exception` from either client is an abort like
any other (same disclosures, same stuck-OFF warning), never the screen's
generic "something went wrong". The whole sequence lives in
`src/media_browser/season_delete.{h,cpp}` (`run_delete_season` +
`compose_season_delete_toast`), renderer-free and unit-tested in
`tests/media_browser/test_season_delete.cpp`; the screen only spawns,
drains and paints.

**Re-downloading a deleted season**: SELECT on a season row with
nothing on disk and nothing in flight starts that season's download
(`start_season_download`, which monitors the season, re-monitors its
EPISODES — probe P3: season→episode does NOT cascade and SeasonSearch
skips unmonitored episodes — then searches). The season LIST is the
path that matters for a season the button does not propose. The
primary button targets `suggested_season(rows_, episode_watch_)`
(`season_choice.h`: the first season with nothing on disk or in flight
past the furthest one watched or on disk, else the lowest eligible) and
takes two presses — the first opens a `SeasonChooser`
("‹ Season 5 · ~22 GB ›", knob/D-pad steps, SELECT confirms, BTN4
cancels), so any eligible season, including a deleted season 3 above a
never-downloaded 2, is reachable. A show not yet in the library adds
Season 1 with `add_series(monitor=true)`; "Add Season N" with N>1 adds
with monitor `none` and, once the record settles, runs
`start_season_download(N)` — so Season 1 is never grabbed as a side
effect. `set_season_monitored(id, season, true)` also flips the
SERIES-level monitored flag: an unmonitored series has every release
rejected by Sonarr, so a monitor=none add would otherwise download
nothing, invisibly. The same
episode re-monitor runs in the whole-series worker
(`monitor_episodes_for_seasons` is shared by both); without it "Whole
series…" downloaded nothing for a previously deleted season while
reporting success. Whole-series Remove and `WatchStore` history
are untouched by this flow — origin: a Game of Thrones season grabbed
in the wrong language had no smaller unit to remove than the whole
series, which would have destroyed already-watched seasons too.

### Service operations

- **qbit-port-sync.timer** (systemd, on Pi host) — retains the storage guard and 60s safety cadence; native VPN configuration delegates port changes to the same generation-fenced Python writer used by the 10s controller, with cookie-authenticated readback. Legacy configurations retain the shell path. The timer syncs qBit's listen_port to Gluetun's NAT-PMP forwarded port. Without this, incoming peer connections fail when Gluetun reconnects. Tolerates `port=0` (NAT-PMP not currently leased) by leaving qBit unchanged. Also hosts the **drive-absent guard** (runs before the port fetch, every tick): while `/mnt/ssd` is not a mountpoint — or is mounted but qBit cannot read a token written on the drive through its `/downloads` bind (stale bind awaiting storage-attach) — it stops every *active* torrent on EVERY tick (the kiosk's `resume_all` at game/movie exit and boot recovery, and newly added downloads, would otherwise write into the SD card until full), records the hashes it stopped in `/var/lib/magic-dingus/drive_guard/stopped_hashes` (persistent — the old tmpfs marker was lost on reboot, stranding torrents stopped), and turns on qBit's add-stopped pref (`add_stopped_enabled` / 4.x `start_paused_enabled`, original saved alongside). Release starts exactly the recorded hashes and restores the pref; operator-stopped torrents are never started. The legacy `/tmp/mdb_drive_guard_paused` marker is folded in as an "ALL" sentinel.
- **Gluetun pin: v3.41.3** (`@sha256:fa19cc76…e027`, the multi-arch index digest; `tests/local/compose_image_pins.bats`). Bumped from v3.41.1 on 2026-10-05 after a live capture (18:00–20:15) showed every one of 9 consecutive full-stack restarts was PORT FORWARDING, not the tunnel: Proton's NAT-PMP gateway refused a renewal minutes after granting a port (`[port forwarding] adding port mapping: ... read udp 10.2.0.2:x->10.2.0.1:5351: recvfrom: connection refused`, once `external port changed: 60551 changed to 35802`), v3.41.1's loop logged `[port forwarding] starting` and never obtained a port again, the healthcheck's port clause (`/tmp/.pf_seen`) went unhealthy ~5 min later and the cascade watcher restarted gluetun + 5 dependents ~5 min after that — while in-tunnel traffic (ping 1.1.1.1 ~170 ms, WireGuard handshakes) worked throughout. v3.41.2 "no longer stuck after failed port forwarding" + v3.41.3's deadlock fix let gluetun re-acquire the port itself; the healthcheck's port requirement stays as the backstop. The watcher now records which kind each unhealthy was (`portfwd` = the healthcheck's DNS+TCP+TLS probe still passes inside the tunnel, `tunnel` = it does not) in the VPN event log (Box health above). `WIREGUARD_PERSISTENT_KEEPALIVE_INTERVAL=25s` (Go duration; Proton configs ask for 25, gluetun's default is 0 and it ignores the .conf line).
- **Gluetun control-server access file**: native provisioning generates a
  per-box 0600 `services/config/gluetun/auth/recovery.key` and scoped API-key
  role for GET/PUT `/v1/vpn/settings` and `/v1/vpn/status`; only the three
  existing public GET routes remain unauthenticated. Port 8000 stays
  unpublished. `ControlClient` uses bounded host Python in the inspected
  network namespace, stdin-only credentials and generation-fenced partial
  selection PUTs; never round-trip settings or print complete responses.
  `setup_memory_tuning.sh` quiesces an old watcher before auth activation
  and converges the existing watcher unit. Reset/clone remove the local
  credential, intent/history and fallback policy; rollback converges units
  against the restored tree. See the
  [VPN validation runbook](docs/superpowers/validation/2026-11-14-vpn-reliability.md)
  for the opt-in cached-image/dummy-key contract test and live gates.
- **VPN server country**: desired primary remains `VPN_COUNTRIES` in
  `services/.env`; explicitly allowed fallback countries live separately
  in `config/vpn_recovery.json`. Content Manager Advanced saves both under
  maintenance/compose fencing. Omission preserves current policy, and
  other boxes default to no fallback. The approved magicpi5 policy is
  Canada then United States. Applying settings to an explicitly stopped
  stack keeps it stopped; apply occurs at the next supported start.
  Automatic recovery never rewrites desired country settings.
- **Required Gluetun setup**: WireGuard config from ProtonVPN dashboard MUST have NAT-PMP toggle ON when generated. `FIREWALL_OUTBOUND_SUBNETS` MUST NOT include `10.0.0.0/8` (would block NAT-PMP routing to the VPN gateway at 10.2.0.1).
- **TorrentDownload is picked by hand only** (owner decision, 2026-12-22): 5 of its 11 grabs arrived on the reference box, 54 of 54 from the other sites; its seeder counts are often made up. The switch is the Prowlarr app profile "Manual only" (no RSS, no automatic search, interactive on), set from `"app_profile"` in `prowlarr_indexers.json`; never set it in Radarr/Sonarr, Prowlarr's full sync overwrites that. Everything that reasons about automatic grabs must skip such sites: `verify_services.sh`'s expected set, the DB fallback in `setup_services.sh`, `has_alternative()` in the auto-blocklist script, and the kiosk's availability count (`scripts/tests/test_manual_only_sites.py`). Boxes set up earlier keep it on automatic until setup runs again.
- **Active indexers** (Prowlarr → Radarr): TPB, YTS, LimeTorrents, TorrentDownload, Knaben (the latter two with `cloudflare` tag → Byparr, which replaces FlareSolverr for current Cloudflare challenge formats). Plus 5 pre-configured but disabled (Demonoid, EZTV, Internet Archive, Magnetz, Torrent Downloads) for future enable.
- **qBittorrent auth hardening** (Step 7.5 of `setup_services.sh`): the docker image's "bypass authentication for clients on localhost" preference is disabled programmatically and the WebUI password is set to a random value from `services/.env`. Without this, anything connecting from 127.0.0.1 (Radarr, the kiosk binary, anyone with shell) bypasses auth entirely. Step 7.6 mirrors the password to `MDB_QBIT_PASS=` in `.env` so the kiosk's QbittorrentClient (which reads that var via systemd EnvironmentFile=) keeps authenticating. It restarts the kiosk ONLY when the running kiosk's `MDB_QBIT_PASS` (from `/proc/<MainPID>/environ`; fallback: did this run change the line) is missing or stale — it used to restart on every run, killing a movie/game in progress on each Content Manager Reconfigure.
- **Gluetun DNS**: `DNS_SERVER=off` in docker-compose.yml (spelled `DOT=off` before 2026-10-04; gluetun v3.40+ deprecated that alias and maps it to `DNS_SERVER=off`) — switches Gluetun from DNS-over-TLS to plain UDP DNS (1.1.1.1). The DoT path maintains a long-lived TLS pipe to the upstream resolver; when that pipe stalls (observed ~daily on this Pi pre-fix), all DNS queries inside the netns time out for hours and Gluetun's internal healthcheck stays green because it queries a cached-IP endpoint that needs no DNS. Plain UDP is stateless — no pipe to wedge.
- **Gluetun healthcheck**: `wget https://one.one.one.one/cdn-cgi/trace | grep '^ip='` — actually exercises DNS + TCP + TLS through the tunnel. Cloudflare's official `one.one.one.one` hostname never blocks its own infrastructure (no rate-limit flapping). Failure of any layer → unhealthy. Replaces the older `localhost:8000/v1/publicip/ip` check which returned a cached value with no DNS lookup and missed the DNS-wedge state entirely.
- **Native VPN recovery**: the existing `gluetun-cascade-restart.service`
  execs one host stdlib Python controller for Proton WireGuard+forwarding;
  unsupported configurations alone retain the legacy watcher below.
  Observe port/qBit every 10s, DNS/TCP/TLS traffic every 30s; first port and
  candidate grace 120s, established port loss 90s, traffic loss 60s. Try at
  most two distinct preferred-country hostnames before explicitly allowed
  fallback; healthy fallback stays selected. Within a country the next
  candidate avoids the /24 (IPv6 /48) of anything that just failed or was
  tried this round: Proton lists same-block neighbours together
  (node-ca-59/60 are both 84.20.16.x) and a site fault takes the block; a
  pool never falls through to the fallback country just to diversify. A
  rotated-to candidate whose own new tunnel shows 60 s of verified traffic
  loss is judged then (dead-candidate rule, `rotated_at`), not after the
  full 120 s grace, which stays for a slow first port lease; container
  starts, restarts, maintenance resets and failed rotation PUTs keep the
  full grace. A failed rotation PUT (api_failed) leaves no candidate, so it
  escalates to the one container restart one loss window after the
  rotation instead of after the grace: Gluetun v3.41.3 hung that PUT for
  2 min on magicpi5 (2026-11-15) while rotating away from a server with
  traffic but no port. A server that recovers first is Ready and is never
  restarted. A server that failed twice, each failure within 24 h of the
  one before (the history entry's `count`, capped at 16; only
  `catalog.record_failure` increments it), goes to the back of its pool
  for as long as the count lasts, never out of it, so a server first in
  catalog order is not re-picked the moment its exclusion lapses. A record
  inside the previous
  one's 30-min exclusion is the same incident and does not count again:
  a failed rotation PUT leaves the server as `attempted`, so the rotation
  away and the escalation restart both record it. Exclusion 1800s, bounded 24h
  history/newest 256 endpoints, failed-round backoff 120/300/600s and at
  most one disruptive restart per 600s. API success alone is not Ready.
  Host WAN classification uses a certificate-verifying stdlib HTTPS child
  (1.3s parent cap per provider, tighter shared observation deadline), so
  host wget/curl is not a hidden dependency; subprocess timeout kills and
  reaps blocked DNS. In-container probes retain pinned GNU wget/BusyBox
  timeout. Native actions read-open the shared compose lock and defer on
  unusable/busy locks; no unlocked mutation or health wait under lock.
  Supported lifecycle commands publish durable intent/inhibition; explicit
  stop/ambiguous 137 never authorize resurrection. Loaded catalog identity
  requires a new container-start and INFO file-wins proof, independent of
  downloaded data. One worker handles bounded actions while polling stays
  live. Existing playback/SSD/torrent ownership remains authoritative.
  Hard-won on magicpi5 (2026-11-15), each a live failure first:
  - **Gluetun restart-loops a dead endpoint every ~6 s inside the SAME
    container** (new tun0 ifindex each time; 4→30 in 150 s). Only a new
    container start (id/pid/start) may reset failure clocks or grant a fresh
    candidate grace; tun0-only changes keep them, ≤30 s of unknown samples
    keep loss evidence, a tick that misses tun0 within 30 s of seeing one
    waits a tick instead of spending the container restart, and the rotation
    PUT is fenced on container identity. Pre-fix the controller sat in
    "Waiting for candidate" on a dead server forever.
  - **A round is one incident**: the two-preferred-servers budget closes
    after 30 min of continuous Ready; a shorter success keeps it so a flapping
    country still reaches the fallback. Pre-fix it never closed, so every
    later incident skipped straight to the fallback country.
  - **Catalog INFO attestation reads Gluetun's 121 s startup log window**
    (`--since start --until start+121s`), never `--tail`: a restart loop
    scrolls past the line within minutes, and Docker 26 returns nothing for
    `--tail` combined with `--until`.
  - **Polling cost is part of the Pi 4B budget.** Identity `docker inspect`
    and `docker ps` queries are answered in-process from the Engine socket
    (`vpn_recovery/docker_api.py`, CLI-identical stdout, CLI fallback for a
    PATH shim/`DOCKER_HOST`/unreachable socket); root reads tun0 with
    `nsenter --net ip`; the firewall endpoint parse is cached per generation
    once two reads agree. Measured 16.7% → 6.1% of a Pi 5 core (controller +
    containerd + dockerd). Don't add per-tick processes casually.
  - **Per-server evidence**: a container restart drops `attempted` (Gluetun
    reverts to `.env`; a healthy restarted server was once rotated away as a
    "failed attempt"); lease `losses` are cleared on an issued rotation; any
    intent-revision change (maintenance owners/lifecycle only, never routine
    ticks) re-evaluates the current selection with first-lease grace.
  - **The 1.3 s in-tunnel probe takes 650–750 ms idle** and starves under a
    heavy indexer search. For a tunnel generation our own probe already
    verified, a Docker in-tunnel healthcheck success ≤45 s old (after that
    proof, not followed by a failure) counts as traffic; a new candidate never
    borrows it. Don't "fix" this with a longer in-tick retry: it starves the
    host-WAN check, and a starved WAN check suppresses real recovery.
  - **Gluetun v3.41.3 can wedge** after a sub-second startup-check restart
    loop: the settings PUT blocked 2 min and shutdown timed out. The
    api_failed → single container restart escalation is what recovers it.
  - Never run `scripts/tests` suites that write `/tmp/mdb_*` on a box:
    `test_gluetun_cascade.py` used to create/delete the real playback-pause
    marker (it now uses a private `PAUSE_MARKER`).
  - **One restart authority: Gluetun's own health restart is OFF where
    the controller owns recovery.** The compose `entrypoint` wrapper
    exports `HEALTH_RESTART_VPN=off` exactly when provider = protonvpn,
    type = wireguard and forwarding = on (the controller's `supported`
    gate and the healthcheck's native branch; `compose_image_pins.bats`
    runs the wrapper). Every other configuration keeps Gluetun's
    self-restart. Takes effect when the container is next created (the
    boot-time `compose up -d`, a reconfigure, `recreate_gluetun.sh`).
    Consequence: Gluetun no longer self-hops under its `.env` selection
    (before, it picked another server of the country within ~45 s of a
    fault); a dead server waits for the controller's loss window. A
    container restart still returns to the `.env` selection, which is why
    the restart escalation reverts country.
  - Live proof uses `tests/vpn_fault/` (attended, magicpi5-only, opt-in;
    see its README): `check_network_fault.py` modes capability /
    port-loss / first-lease / fallback, plus a read-only `soak.py`. The
    fallback window is 600 s and any allowed US server counts as proof.
    **Why Gluetun's self-restart is off (magicpi5 2026-11-15, 4 of 4
    fallback runs before the fix):** a settings PUT is stop + start
    (`state.SetSettings`). On a dead server Gluetun's ~6 s startup health
    check is almost always in flight; the stop cancels it, Gluetun takes
    the cancellation for a health failure and fires its own stop + start
    (`restartVPN`), and the two restart sequences then cancel each other's
    checks ("lookup …: operation was canceled", 19 and 236 sub-second
    restarts). Port forwarding never started, the next PUT hung ~2 min,
    and only the escalation restart recovered, on the `.env` country:
    after a traffic-loss rotation no server ever leased (node-us-119 and
    node-us-390 were wrongly blamed) and the fallback country never
    engaged. A rotation whose old server still carries traffic (port-loss)
    was always clean: port 7 s after the PUT. With the restart off, the
    fallback test PASSED on the first run (18:58: `ca-44` → `ca-37` →
    `us-391`, port 7 s after the switch, 0 cancelled checks, no container
    restart). A new policy timer must be added to
    BOTH `policy.py`'s `timers` and `runtime.restore_policy`; kept raw it
    becomes a future timestamp after a reboot and the policy discards
    all of its state.
- **Legacy gluetun-cascade-restart.service** (unsupported VPN configurations;
  systemd, on Pi host) — long-running watcher subscribed to `docker events --filter container=mdb_gluetun --filter event=start --filter event=health_status`. Four roles:
  - **netns re-link**: On Gluetun `start` events, runs `docker compose restart` then `up -d` on the four netns-sharing dependents (Radarr/Prowlarr/qBit/Byparr) to refresh port-forwarding DNAT rules that get torn down with the old netns. The restart-then-up-d sequence handles both Gluetun-was-just-restarted (dependents still running but disconnected) and Gluetun-was-recreated (dependents crashed with exit 128, need to be brought back up) cases. **Playback-pause aware**: while `/tmp/mdb_playback_services_paused` exists (maintained by `playback_services_pause.sh` during games/movies), the cascade re-links qBittorrent ONLY and enforces `docker stop` on Radarr/Prowlarr/Byparr — pre-fix, the cascade's `up -d` revived the paused three mid-game and defeated the RAM-freeing pause on the 2 GB boxes (observed live 2026-07-31). The paused three re-link via the kiosk's unpause, which falls back to `compose up -d` when plain `docker start` fails (network_mode pins Gluetun's container ID at create time, so a Gluetun RECREATE mid-pause invalidates plain start).
  - **VPN event log** (2026-10): appends every transition to `/var/lib/magic-dingus/vpn_events.log`, probing in-tunnel traffic once per unhealthy event to tag it `portfwd` or `tunnel` (see Box health + diagnostics).
  - **Auto-recover from unhealthy**: On Gluetun `health_status: unhealthy` events, waits 5 minutes for confirmation (transient DNS blips self-recover), then if still unhealthy issues `docker restart mdb_gluetun`. The resulting `start` event re-enters the netns-relink branch above. Event-parsing uses `IFS= read -r line` + `event_action="${event_action// /}"` to normalize whitespace — Docker formats `health_status: healthy` (with space) which would otherwise miss the case-statement match.
  - **Dependent convergence** (2026-10): on every Gluetun `health_status: healthy` event and every `CONVERGE_INTERVAL_S` (300 s, background loop), `compose up -d` any dependent that is missing/created/exited/dead (e.g. left "Created" when `magic-dingus-services`' `TimeoutStartSec=300` cut a boot-time `compose up` short), and `docker restart` a running dependent whose OWN healthcheck has been unhealthy for `UNHEALTHY_CONFIRM_S` (first sighting stamps `/run/mdb-cascade/unhealthy_since.<svc>`, the next pass ≥5 min later restarts). Skipped while Gluetun is not healthy or `services/.env` is gone (Content Manager reset); paused-for-playback containers are never touched (qBittorrent still is). Pre-fix the healthy branch only logged, so removed/wedged containers stayed down until reboot. Decision function `dependent_action` is unit-tested in `tests/local/cascade_converge_decision.bats`.
- **Shared compose lock** `/run/lock/mdb-compose.lock` (fd 9, `flock`): every actor that starts/stops/recreates the stack's containers takes it — `gluetun_cascade_restart.sh` (cascade 120 s, gluetun restart 120 s, convergence 60 s then skips the round), `playback_services_pause.sh` (20 s, matching the kiosk's cross-worker bound), `storage_attach.sh` (120 s), `migrate_hardlink_layout.sh` (60 s, held from its stop until Radarr is back), `clear_radarr_cooldowns.py` (30 s), `recreate_gluetun.sh` (120 s, released before it waits for healthy). Waits are bounded. `playback_services_pause.sh` fails on timeout/unavailable lock without changing containers or ownership journals (its early visibility marker can remain for recovery); it never mutates ownership unlocked. Other actors retain their existing timeout policy, including pre-lock fallback where implemented. The pause marker is re-checked INSIDE the lock; `playback_services_pause.sh pause` writes it BEFORE waiting so a lock holder honors it. A new container actor must take the same lock.
- **magic-dingus-clear-cooldowns.service** (systemd oneshot, on Pi host) — runs after `magic-dingus-services` on every boot. For Radarr AND Sonarr (same `IndexerStatus` shape; schema-checked, an unrecognized table is never written): stops the container, nulls out `IndexerStatus.DisabledTill / MostRecentFailure / InitialFailure` and resets `EscalationLevel`, starts it again — in a `finally`, and only if it was running (a paused-for-playback container is cleaned but left stopped). The *arrs persist per-indexer cooldowns up to 24 hours after consecutive failures; without this oneshot, a brief 3 AM network blip locks the indexer chain out until the next morning even though containers report healthy and smoke test passes. Idempotent — an app with no active cooldowns is not touched. Readiness waits share one 90 s deadline so the installed unit's `TimeoutSec=180` still covers the worst case. **Also run after every tunnel recovery** (2026-10-04): the cascade watcher's `health_status: healthy` branch launches the same helper (`clear_cooldowns_after_recovery`: 60 s settle, backgrounded, `flock`-single-flight) — a tunnel that blipped every ~10 min had left the indexers in cooldown for hours with only the boot-time clear.
- **magic-dingus-sync-qbit-password.service** (systemd oneshot, on Pi host) — runs after `magic-dingus-services` on every boot. Re-applies Step 7.5's qBit password sync logic: try login with `.env` value first (happy-path no-op), fall back to docker default `adminadmin`, then `setPreferences` to set the `.env` password and re-disable localhost-auth-bypass. Recovers from the drift state where `docker compose up -d` on a config change SIGKILL'd qBit before it flushed its pending password change to disk — the new container then comes up with the old persisted password and Radarr 401s. It preserves alt-mode ownership and re-pins the alt RATES to exactly the kiosk's `configure_alt_speed_limits` values (2 MiB/s down, **8 KiB/s up**, bytes) — it pinned 1 MiB/s up until 2026-10, and since it runs after the kiosk's startup call it silently overrode the trickle on every box (`qbit_password_fallbacks.bats` asserts both sides agree).
- **magic-dingus-storage-attach.service** (systemd oneshot, `WantedBy=mnt-ssd.mount`)
  — re-links the media containers when the movie drive is attached AFTER
  the Docker stack started. Radarr/qBittorrent bind SUBDIRECTORIES of
  `${STORAGE_ROOT}` (`/library`, `/downloads`) and Docker resolves a bind
  source once, at container start. If the stack came up with the drive
  unplugged, those binds point at empty placeholder dirs on the SD card;
  plugging the drive in later mounts it on the HOST but the running
  containers keep seeing the empty dirs — Radarr reports an empty library
  and imports fail with nothing in any log to explain it. **Mount
  propagation cannot fix this**: the mount event is at the PARENT
  (`/mnt/ssd`) while the binds are on its CHILDREN, and propagation
  carries events down into a bind, never up from above. The unit fires on
  every mount activation and is guarded to no-op unless genuinely stale
  (host library has entries AND the container sees none), so the ordinary
  drive-present boot costs one comparison. It uses explicit
  `compose rm -s -f` + `up -d`, **never `--force-recreate`**: that works
  by renaming the old container to a hash-prefixed name before removing
  it, and a leftover rename makes every subsequent recreate die on
  "Conflict. The container name ... is already in use" — observed on
  hardware, and it would have made the re-link fail permanently and
  silently. Orphaned renames are swept first so an affected box heals
  itself. It probes when EITHER Radarr or qBittorrent is running (Radarr
  alone skipped the re-link whenever the drive came back mid-movie, with
  Radarr paused and qBit still downloading onto the SD card), and under
  the playback pause re-creates Radarr/Sonarr with `compose create`
  (stopped) and starts only qBittorrent. `TimeoutStartSec=600` (was 180,
  which killed the script mid-`up` and left the containers removed): it
  must exceed lock wait 120 + `timeout 120 rm` + `timeout 300 up`.
- **magic-dingus-auto-blocklist.timer** (systemd, on Pi host) — runs every 15 minutes (OnBootSec=90s for cold-boot catch-up; TimeoutSec=300). A third class, films only (2026-12-26): an English-original film Radarr picked by itself and imported in the last 3 days whose audio tracks ALL name a language and none is English is blocklisted, its file deleted and a search started; a copy picked by hand, an unnamed (`und`) track or an older file is never touched. Two failure classes, for BOTH Radarr and Sonarr: (1) `trackedDownloadStatus=warning` items whose `statusMessages` match known-bad signatures (executable extensions, "no videos in folder", "invalid video file", "unsupported extension", "sample file too large") — the scam-completion case; (2) stuck downloads (2026-08-02 GoT case: TorrentDownload advertised 24 seeders on a 0-seed swarm; the stalled item then rejected all 213 live replacements with "Release in queue already meets cutoff", and neither *arr ever recovers because qBit stalls surface as WARNING, never FAILURE). Read from qBittorrent, not from the *arrs' message (rewritten 2026-12-22, `scripts/tests/test_auto_blocklist.py`): **nothing arrived** (<=2%, no new byte in 45 min, `metaDL` magnets included) is swapped at once; **part-way** (<1% gained in 3 h) is swapped only after the *arr's own `/release` search shows a copy whose only rejection is the queue (for a season pack, a `fullSeason` one) — a 90% download is never thrown away for nothing. One such look per run (up to 110 s against `TimeoutSec=300`), one per 3 h per download. Part-way stalls used to be "left for the operator", but the stall prompt was switched off at the owner's request, so nobody handled them: a film sat 38 h through 150 runs. Only running time counts (qBit's `time_active`, and only while Gluetun is healthy at both ends of the interval): paused for a film/game, queued, box off and VPN down stop the clock, which is why it needs no two-strike rule and can live on disk in `/var/lib/magic-dingus/stall_watch.json` (hashes and counters only; removed from images and by `first_boot.sh`). qBit not answering skips class 2 for that run. Condemned items are DELETEd with `blocklist=true + removeFromClient=true + skipRedownload=true`, then an explicit `MoviesSearch` / per-season `SeasonSearch` fires (with an idempotence guard that skips when an equivalent Sonarr search is already in flight). Season packs are N queue rows sharing one downloadId — exactly one row is deleted per download (siblings 404 by design) while every condemned row's (series, season) is re-searched. Missing SONARR_API_KEY skips the Sonarr pass (pre-Sonarr boxes).
- **magic-dingus-missing-search.timer** (systemd, on Pi host) — runs every 4 hours (OnBootSec=11min for cold-boot catch-up — it MUST exceed `missing_search.py`'s 10-minute boot deferral; at 3min the first run always deferred and the next came 4 h later, so boxes on <4 h/day never retried). POSTs `MissingMoviesSearch` to Radarr when any monitored movie has no file yet. Plugs the add-time-miss gap: "Add to Library" sets `addOptions.searchForMovie=true` so Radarr fires exactly ONE auto-search the instant a movie is added; if that single search comes up empty (good release not posted yet, indexer in transient cooldown, Byparr mid-Cloudflare-challenge), Radarr does not retry at a useful cadence (RSS sync only catches brand-new releases going forward). The title then sits with no download until the user manually opens the release picker. Observed live with "Wolfs (2024)" — the +50-scoring x264 YTS release the user later grabbed by hand simply wasn't available at the add-time search instant. This timer retries the missing backlog so those self-heal. Note the *selection* logic was already correct (x264 +50 preferred, HEVC/AV1/foreign/remux rejected by Custom Format scores below the `minFormatScore=-200` floor); the only gap was retry-on-empty. `missing_search.py` is idempotent — a run with zero missing titles is a no-op. As of 2026-08-02 it also runs a Sonarr pass: `MissingEpisodeSearch` (the library-wide missing-episode sweep, Sonarr's mirror of `MissingMoviesSearch`) closes the identical one-shot fragility for TV — add-time `searchForMissingEpisodes` and Start-Season-N's single `SeasonSearch` otherwise have no retry. Missing SONARR_API_KEY skips the pass.
- **Skip-when-unconfigured**: `magic-dingus-services.service` has `ConditionPathExists=/opt/magic_dingus_box/services/.env` so unprovisioned Pis cleanly skip the Docker stack instead of fail-looping. `setup_services.sh` is fully idempotent and rebuilds the entire stack from codified fixtures in `scripts/data/*.json` (Custom Formats, indexers, Byparr proxy, Apps integration, download client, quality definitions, qBit category) — fresh deploys reproduce the source Pi's exact configuration except for per-Pi secrets.
- **Pre-ship acceptance test**: `magic_dingus_box_cpp/scripts/verify_box.sh` — the single
  "is this box shippable?" command. Read-only, ~30s, runs on the Pi,
  exits 0/1. Covers what `verify_services.sh` does not: platform
  detection, clock/thermal/throttle state, display mode vs. the
  persisted setting, the **logical-canvas canary**
  (`set_content_viewport(960, 720)` — if this reads 1440x1080 the UI is
  mis-scaled at 1080p), refresh rate (a 24/30Hz timing clamps the whole
  kiosk), playlist + ROM path resolution (both resolution bases),
  libretro cores actually dlopen-ing at API v1, BIOS presence, kiosk
  service/status freshness, `now_playing` population, storage,
  container count, and the stack's repeating timers still armed (an
  `elapsed` or stopped one is a FAIL; `REPEATING_TIMERS` must list every
  in-tree `.timer` — `tests/local/verify_box_timers.bats` enforces it, so
  a new timer gets added there). `--with-services` chains the service smoke test for a
  full sweep. Every check in it corresponds to a bug that was once found
  by hand.
- **Smoke test**: `magic_dingus_box_cpp/scripts/verify_services.sh` is the hard-assertion health check for the entire stack (indexers, qBit download client wired, quality profile state, Custom Formats including the scam-rejection ones, qBit auth, MDB_QBIT_PASS in .env, Radarr AND Sonarr root folders, no active indexer cooldowns, live indexer search ≥10 results — 15 assertions on a fully provisioned box; the Sonarr checks skip on pre-Sonarr boxes). Runs once at the end of `setup_services.sh` and weekly thereafter via `magic-dingus-smoke-test.timer` (Mon 03:14 with Persistent=true). Failures land in `journalctl -u magic-dingus-smoke-test`. Re-runnable standalone: exits 0/1 for CI/manual debugging. Every curl carries `--max-time` (15 s; 120 s for the live Prowlarr search, which waits on its slowest indexer/Byparr solve) and the unit has `TimeoutStartSec=300` — a wedged *arr accepts the socket and never answers, which used to hang the run (and `setup_services.sh`'s final step) forever. `tests/local/curl_time_bounds.bats` enforces the bound.

### Feature gating

The Media Browser is **VPN-required and hidden by default**, gated
by three independent layers:

1. **Unlocked** — `playback.media_browser_unlocked` flag in
   `config/settings.json`, set by the kiosk-side secret sequence
   (BTN1+BTN3 chord → BTN2 × 3 → rotary click). Gates UI
   *visibility*: when locked, the Settings-menu entry and the web
   admin tab are hidden entirely.
2. **VPN configured** — `WIREGUARD_PRIVATE_KEY` non-empty in
   `services/.env`. Gates *functional* `/admin/media-browser/*`
   endpoints and the kiosk's MB launch path. The Content Manager
   tab is visible at Layer 1 alone (so the operator can drop a
   WireGuard config); the inner functions require Layer 2.
3. **Tunnel healthy** — Radarr `/ping` reachable on
   `localhost:7878`. Polled every 10s by the kiosk's
   `VpnHealthMonitor`; three consecutive failures (~30s) flips the
   in-memory flag and shows a "VPN down" toast. The Movies row stays and
   opens (`MoviesRowState::TunnelDown`): the films are on the drive. It
   used to be hidden, which read as "my movies are gone". Recovery is
   silent on the first successful poll.

All four torrent-ecosystem services (Prowlarr, Radarr, Byparr,
qBittorrent) share Gluetun's network namespace. When Gluetun is
down, all four are unreachable from the host — Radarr ping is the
single signal that covers the stack.

Cloned Pis start LOCKED — `first_boot.sh` Step 6 resets the unlock
flag during first-boot setup so a fresh Pi inherits no unlock
state from the source.

**Privacy gap (accepted):** the kiosk binary's own TMDB calls exit
via the host network, not via Gluetun, because the C++ binary runs
outside Docker. Metadata only — never touches torrent indexers. See
[MEDIA_BROWSER_VPN_SETUP.md](magic_dingus_box_cpp/docs/MEDIA_BROWSER_VPN_SETUP.md)
"Privacy notes" for the full threat model.

### Per-Pi setup workflow (no SSH required)

1. Operator opens Content Manager (`http://magicpi-XXXX.local:5000`)
2. Enters secret sequence on the kiosk to unlock Media Browser visibility
3. Refreshes Content Manager → "Media Browser" tab appears
4. Drops in WireGuard `.conf` from ProtonVPN dashboard (NAT-PMP enabled)
5. Backend writes `services/.env`, runs `setup_services.sh` in background, frontend polls progress
6. ~90 seconds later: services healthy, Custom Formats + indexers + integrations all configured

### Golden image — what actually breaks, and the two gates

Hard-won on 2026-08-04, when the first card ever booted from a golden
image failed to reach the kiosk. Read this before touching the clone path.

**Verify the ARTIFACT, never the filesystem.** The scrub used to check
"is the secret file gone?" on the live box and call that clean. A deleted
file is absent from the filesystem and fully present in the image — which
is how a `cloud-init.log` holding the operator's Wi-Fi PSK shipped in
v1.9.3 and passed its own audit. `scan_image_for_secrets.sh` reads the
finished `.img.gz` and is the only credential check that counts;
`clone_live_sd.sh` runs it automatically and refuses to report success on
a hit. Five distinct leak classes were found this way, each needing a
different fix:

| Class | Example found | Why the earlier scrub missed it |
|---|---|---|
| Deleted data in free space | `cloud-init.log` PSK | fill never reached ext4's root reserve (2.4 GB `df` hides) |
| Live files not on the list | poster cache, kiosk log, phone-remote state | list was incomplete |
| Infrastructure metadata | Docker `config.v2.json`, containerd `meta.db` | container env holds `.env` values; `/var/lib/docker` was never inspected |
| Filename as secret | `<SSID>.nmconnection` | deleted names persist in the directory's ALLOCATED block |
| Freed blocks in the fill margin | Prowlarr API key | a bounded fill leaves extents the allocator picks, never written |

Corollaries: stop `dockerd` AND `containerd` before zeroing (a running
daemon rewrites metadata *after* the fill, stranding stale copies in free
space), and drop the ext4 root reserve with `tune2fs -r 0` for the fill,
restoring it via a trap on `EXIT INT TERM HUP` — **HUP matters**, because
the script runs under ssh and a dropped link otherwise skips the trap.

**Boot-test every image on a card that is NOT the source card's size.**
The credential gate says nothing about whether a unit boots. `first_boot.sh`
expands the root partition only when the card has >100 MB of unused tail,
so the source card always skips it and the step was never exercised —
while `parted -s` PROMPTS on a mounted partition, answers *No* in script
mode, and exits 1. Under `set -e` that killed first boot at Step 2 of 7,
so no cloned unit ever regenerated its identity, wiped saves, re-locked
Media Browser or disabled the first-boot service. It kept the source
hostname and collided with the source box on mDNS/DHCP. Now uses
`growpart`, and expansion can no longer abort the boot — a unit that
wastes the tail of its card is an annoyance, one that skips the
credential wipes is a defective product.

`first_boot.sh` writes `/var/log/magic-first-boot.log` and logs every
failure with the step's name and the failing line number. Both exist
because the original failure produced an EMPTY journal (Step 6c-2 wipes it
by design), leaving nothing to diagnose from.

**No first-boot step can stop another, and none runs twice (2026-11).**
Guarding `parted` fixed one command; every wipe still depended on every
line above it never failing. `first_boot.sh` is now a list of steps
(`FB_STEP_TABLE` at the bottom, one `step_<name>` function each) run by
`run_step`, each in its own subshell under `set -e`: a failing step stops
at its first error, and the rest still run. Rules:
- **A completed step is recorded and never repeated** — empty marker files
  in `/var/lib/magic-dingus-box/first_boot/<board serial>/` (`<step>.done`,
  `<step>.attempt.N`, the list `steps`). Without the record, one
  permanently failing harmless step would re-run the WIPES on every boot
  and destroy the customer's own saves, pairings and Wi-Fi. A step is
  tried on at most 3 boots (counted before it starts, so a hang or power
  cut counts), then abandoned; the service disables itself when every
  step is done or abandoned. `verify_box.sh` FAILs a unit with a step
  that has no `.done`.
- **An image must never carry the record**: `prepare_for_cloning.sh` and
  `prepare_golden_image.sh` delete the directory where they enable the
  service (anything else that arms first boot must too); the board serial
  in the path makes an inherited record invisible on another board.
- **`run_step` is only ever a plain statement.** bash ignores `set -e` in
  everything called from `if` / `||` / `&&`, which would turn every step
  into "plough on after errors".
- **Steps share nothing but the paths at the top of the file** (a subshell's
  variables die with it). A new step = a function + a table row; a real
  ordering dependency is `name:needs` (only `stale_journal_dirs:machine_id`
  today). Renaming a step makes it run again on a unit still mid-retry.
- Step bodies are deliberately unindented (the old linear lines, unmoved).
  `tests/local/first_boot_steps.bats` runs the real engine and step list.

**`x-systemd.automount` will hang a boot with no drive.** An automount unit
is started at boot even with `noauto` — that is its purpose — and with no
device behind it the boot stalls until the hardware watchdog resets the
board at 60 s, which reads as a reboot loop. `nofail` does not help: it
governs the MOUNT, not the automount. Measured on hardware 2026-08-04:

| `/etc/fstab` options for LABEL=MOVIES | Result |
|---|---|
| `defaults,nofail,x-systemd.automount,device-timeout=5` | never completes |
| `noauto,nofail,x-systemd.automount,device-timeout=5` | never completes |
| line removed entirely | boots 17.1 s |
| **`noauto,nofail` + `udev/99-magic-movies-mount.rules`** | **boots 16.7 s, and a drive still auto-mounts** |

The drive is mounted by a udev rule on device appearance instead. With no
drive the rule never fires, so it cannot delay boot; with a drive it fires
at boot AND on hotplug, and `magic-dingus-storage-attach.service` still
runs via its `WantedBy=mnt-ssd.mount`. Both directions are verified —
attached: mounts, 0 failed units; unattached: rule fires 0 times, 0 failed
units. **Any optional/removable mount added later must follow this
pattern**, because most units never have a drive attached at first boot.

**Inherited source-box state is its own bug class.** Anything true only
because the source box is the source box will ship: the `LABEL=MOVIES`
fstab entry (a unit with no drive must still boot — `noauto,nofail` plus
the udev rule, never an automount), the operator's playlists and uploaded
videos (`SHIP_PLAYLISTS` curates these), and the clone-in-progress marker.
Guards that skip when a key is merely *present* rather than *correct* are
the trap: `if ! grep -q LABEL=MOVIES /etc/fstab` never repaired a stale
line, so a box provisioned before this pattern existed kept the blocking
entry forever — and that is not hypothetical, the source box was still
carrying the automount line on 2026-08-05, one step short of baking the
boot hang into another image.

**Bluetooth pairings are per-box state too** (2026-11): `/var/lib/bluetooth`
(one dir per adapter, each paired pad's `info` holds its LinkKey) is in
`prepare_for_cloning.sh`'s SECRET_PATHS with `bluetooth.service` stopped for
the clone (a connecting pad would re-create it), restored by
`restore_after_cloning.sh`, and wiped by `first_boot.sh` Step 6c-1b. The
source's dirs are keyed by its own adapter address so they would never load
on a unit — they are still the operator's data.

**Run `scripts/golden_image/sync_source_box.sh --pi magic@<host>` before
every clone.** The out-of-box fixes live in eight different files and
missing any one of them reproduces its bug on every unit sold; a checklist
is how you miss one at 1am. It pushes each file, verifies it by content
hash, normalises the fstab line, reloads udev, rebuilds the kiosk, and
asserts the rebuilt BINARY contains the change — `make` exiting 0 proves
nothing when a stale object or a skipped rebuild exits 0 too. `--pi` is
never defaulted, because `deploy_cpp.sh` defaults to a different box and
two Pis are usually reachable at once; it prints the target's hostname
before touching anything.

**Two more out-of-box classes worth naming**, both invisible on a source
box that has been running for weeks: a *provisioning step that was never
written* (Radarr had no root folder, so the customer's first download died
with "no root folder configured" — Sonarr's equivalent existed, and no
health check covered either until `check_radarr_root_folder()`), and *a
device that only exists after the customer sets it up* (a paired phone
remote registers as a joypad and could claim index 0, the only index
RetroArch accepts for player 1, so every per-core controller mapping
landed on a port with no pad — `controller_detector.cpp` now skips it
during port assignment while keeping it as a UI input).

**One WireGuard key per box — the source's key must never run on a unit**
(2026-10). Two VPN clients on one key knock each other off ProtonVPN in
bursts, on both boxes, invisibly. Units inherit the source's key through
`services/.env` (the 2026-08-04 image's first boot died before its wipe)
AND through Docker's `config.v2.json`, from which `restart: unless-stopped`
starts gluetun with or without `.env`. `scripts/golden_image/source_secrets_lib.sh`
holds the defence: `first_boot.sh` Step 1c deletes `.env` and removes every
inherited container right after the identity reset (before the Step 2 expand;
never fatal — `docker rm -f` when dockerd is up, the container's state dir
when it is down); `prepare_for_cloning.sh` Step 2a records salted
fingerprints (never values) of every secret-named `.env` value + the Flask
secret into `/etc/magic-dingus/source_secret_fingerprints` in the image, and
its leak check refuses a leftover `config.v2.json`; `verify_box.sh` FAILs a
unit whose `.env` or any container (running or stopped) holds one. The SOURCE
never flags itself: `restore_after_cloning.sh` deletes the file there, and
the file carries a salted hash of the source BOARD's SoC serial
(`/proc/device-tree/serial-number`, which no dd copies) that `verify_box.sh`
recognises. Secret-ness is by key NAME (`MDB_FP_SECRET_KEY_RE`), so a new
credential is covered automatically — but a key whose value is legitimately
identical on every box must never match that regex, or every clean unit
fails. Old units / images: CLONING.md "One VPN key per box"
(`source_secrets_lib.sh record -` piped to a unit;
`scan_image_for_secrets.sh --vpn-key`).

### Live SD cloning

`scripts/golden_image/clone_live_sd.sh` clones a running Pi's SD card to a `.img.gz` over SSH without removing the SD physically. Three Pi-side scripts (`prepare_for_cloning.sh`, `restore_after_cloning.sh`, `first_boot.sh` Step 6) handle prepare/restore + per-Pi state cleanup on the cloned image. Source Pi loses no data; total downtime ~1 minute. See `scripts/golden_image/CLONING.md` for full operator workflow.

## Phone Remote

A web-based remote control hosted by the Flask web admin, accessed at `/admin/remote`. Phones pair once via a QR code shown in the kiosk's Settings menu; thereafter the page is HMAC-cookie-authenticated and reconnects automatically. Two input surfaces:

### D-pad (button input)

- Phone JS sends `{t: "press", btn: ..., phase: ...}` over WebSocket
- Flask's `UinputWriter` (`web/remote/uinput_writer.py`) translates to evdev events on a `/dev/uinput` virtual gamepad
- Kiosk's `InputManager` opens the gamepad like any other controller (named `MagicDingus Phone Remote`); button codes are picked to match `map_button_to_action` so presses route directly to existing `InputAction` values (SELECT, SETTINGS_MENU, PREV/NEXT/PLAY_PAUSE for the colored buttons)

### Text input (typing into kiosk text fields from phone OS keyboard)

For typing into the MB Search field or the Wi-Fi password keyboard, phones use the native iOS/Android keyboard instead of D-pad-driving the on-screen keyboard. Auto-detected — when the kiosk's status broadcast reports `text_input.active=true`, the phone swaps from D-pad mode to a text-input section.

End-to-end flow:
- Phone JS `<input>` `input` event → `syncToKiosk(newVal, oldVal)` computes a diff and sends per-keystroke `{t: "type_char", c}` / `{t: "key_special", k: "backspace"}` over WS (paste / multi-delete falls back to `{t: "clear"}` + retype)
- Flask `ws_handler` filters non-ASCII, routes to `TextInputWriter` (`web/remote/text_input_writer.py`)
- `TextInputWriter` appends a JSONL event to `data/text_input_queue.jsonl` under `flock(LOCK_EX)` with per-device 50/sec rate limit
- Kiosk's main loop calls `Controller::poll_text_input_queue(state)` each frame. The loop itself only stats the queue file; when it is not empty it asks a worker thread (`app/text_queue_drainer.h`) to open it, acquire `flock`, read via the locked fd and truncate under the same lock — a blocking lock and a file write that must not run on the loop. What the worker read is dispatched on the next frame, in order, to `state.active_text_keyboard`'s `type_char` / `backspace` / `clear_buffer` / `commit` methods
- `state.active_text_keyboard` is refreshed once per frame at the top of main.cpp's render loop — it points to whichever `VirtualKeyboard` is `is_active()` (MB Search's or the kiosk's main one for Wi-Fi)
- `SearchScreen::update()` polls `keyboard_.get_text()` against its own `query_` so externally-driven buffer changes (from the queue drainer) trigger the existing 400ms search debouncer

The phone's OS-keyboard "Search/Enter" key only dismisses the OS keyboard via `inputEl.blur()` — it does NOT send a commit/close to the kiosk. Search is debounced live; pressing Enter has no separate "submit" semantic. The text field stays visible on phone (re-tap to reopen), and the kiosk's on-screen keyboard stays alive so D-pad navigation still works for selecting results or further editing.

`text_input_queue.jsonl` is excluded from `deploy_cpp.sh`'s rsync so in-flight events aren't lost across deploys.

### CRT look live tuning

The Content Manager's CRT Look tab (`manager_display.js`, `admin_display.py`) tunes the Tube engine while you watch the TV, over the same kind of kiosk<->web file as the text queue: `data/tube_request.json`, an op log of numbered operations (see `tube_ops` / `tube_live` under `app/`). The page POSTs ops, the kiosk's 100 ms poller applies them in memory and saves settings.json once changes stop; the page reads the kiosk's `tube` block of `kiosk_status.json` about once a second and never repaints a slider being held, so a TV-side edit shows up on the page. `static/tube_rows.json` (rows, ranges, hints) is GENERATED from the C++ tables — regenerate with `MDB_WRITE_TUBE_ROWS_JSON=1 ./<build>/test_app_unit "[tube_rows_json]"` — and checked from both C++ and Python tests, so the page and the kiosk cannot disagree about a row. The whole tab is hidden wherever Tube is not offered (a Pi 4B, a Pi 5 under `MDB_PLATFORM_POLICY_OVERRIDE=pi4`: the kiosk publishes `gate: false`). A missing or unreadable `tube_rows.json` (bad merge, a tree caught mid-update) never stops the Content Manager: it is logged once at startup, GET answers `available: false, reason: "rows_unavailable"` and POST refuses (409 `TUBE_UNAVAILABLE`), so the tab stays absent. The page asks again every 30 s only while the answer is `kiosk_not_running` (boot, a kiosk restart, after an update); any other not-offered answer is never polled.

### Pairing flow

`Settings → Connect a Device` on the kiosk (the single connection entry —
it replaced the two-row "Content Manager" / "Connect Phone / Computer"
split) shows a QR code, a 6-digit code, the box's typed address, and the
USB-C cable hint in plain text (so a failed scan is recoverable).
**The QR target is built at runtime from the box's real address**
(`ui/pairing_url.h`), preferring the LAN IP over `<hostname>.local` —
mDNS is the fragile link (inconsistent Android support, routers that
block multicast) while a literal IP works for any phone on the subnet,
and a code lives ~2 min so the IP cannot go stale inside that window.
This was hardcoded to `http://magicpi.local:5000/...` until 2026-07-26,
which resolved on no box except one literally named `magicpi` — and
`first_boot.sh` names every clone `magicpi-XXXX`, so pairing was broken
on **every shipped unit**, silently: the phone could not resolve the
host, so no request ever reached the server and `pairing_audit.log`
stayed empty with nothing to diagnose from. If pairing ever fails again,
check that log first — entries mean the phone reached the box (a code or
auth problem); no entries mean it never arrived (address or network). Phone scans → opens `/connect?code=NNNNNN` (the Connect a Device landing page, which hands the code to `/?pair=`) → backend writes a paired-device record + sets HMAC-signed cookie. Pairings persist in `data/paired_remotes.json` (excluded from deploy rsync). The Flask process's HMAC secret lives in `data/flask_secret.key` (also excluded — wiping it would invalidate all paired phones).

## Additional Documentation

Docs live in `magic_dingus_box_cpp/docs/`. A `.gitignore` rule matches that directory, so most files there exist only in some local checkouts; `git ls-files magic_dingus_box_cpp/docs/` lists the ~20 that were committed before the rule and ARE tracked (edits to them commit and ship). Tracked and current enough to rely on:
- `DEPLOYMENT_GUIDE.md` - Deploy workflow (its Pi 4/Bookworm framing predates the Trixie floor and Pi 5 units)
- `MEDIA_BROWSER_*` - Media Browser design, service setup, VPN setup, user guide
- `USB_CONNECTION_GUIDE.md` - USB Ethernet Gadget setup
- `superpowers/` (both under `magic_dingus_box_cpp/docs/` and the root `docs/`) - dated specs and implementation plans per feature

Local-only (not in git; may be stale): `PLAYLIST_FORMAT.md`, `DISPLAY_MODES_USAGE.md`, `GAME_CONTROLS.md`, `DATA_SYNC_GUIDE.md`, `WEB_UI_GUIDE.md`. When they disagree with code, the code wins.
