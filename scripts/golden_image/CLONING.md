# Magic Dingus Box — Live SD Card Cloning

This directory contains tooling to clone a running Pi's SD card over SSH
without ever physically removing the SD card. The result is a `.img.gz`
file on your Mac that you can flash to fresh SD cards using Raspberry Pi
Imager (or any similar tool).

The source Pi loses no permanent data: services come back exactly as they
were once the clone completes. Only ~1 minute of total kiosk downtime.

## Quick start

Two commands, in this order, from your Mac in the worktree.

**1. Sync the source box first — every time, no exceptions.** The
out-of-box fixes live across eight different files, and missing any one
of them reproduces its bug on every unit sold. This pushes each file and
verifies it landed by content hash, normalises the fstab line, and
asserts the rebuilt kiosk binary actually contains the controller fix:

```bash
./scripts/golden_image/sync_source_box.sh --pi magic@magicpi5.local
```

**2. Cut the clone.** `--pi` is required (never defaulted — two Pis are
usually reachable at once and the wrong box gets imaged); point
`--output` at a drive with enough free space (about half the SD size for
a compressed image):

```bash
./scripts/golden_image/clone_live_sd.sh \
    --pi magic@magicpi5.local \
    --output "/Volumes/Alexander's SSD/golden_image_pi5_vX.Y.Z_$(date +%Y-%m-%d).img.gz"
```

**The source box's movie drive must be attached and mounted at `/mnt/ssd`.**
It holds the secret stash for the length of the dd (see "Reboot safety"
below); `prepare_for_cloning.sh` refuses to start without it, before
touching anything. A drive-less box can pass `--allow-ram-stash`, which
stashes in RAM and prints a loud warning — with that flag a reboot
mid-clone destroys the box's secrets permanently.

After the dd and restore, the script automatically scans the finished
`.img.gz` for the source box's live credentials
(`scan_image_for_secrets.sh`) and **refuses to report success on a hit**
— a leaking artifact is renamed `*.LEAKED.img.gz`. That scan is the only
credential check that counts: it reads the artifact, not the live
filesystem, and a deleted file is absent from the filesystem while fully
present in the image. Do not ship an image that has not passed it.

**The source box must run `main`, not a local build with the private
station.** Sold boxes never carry it (owner decision, 2026-12-22), so
`prepare_for_cloning.sh` refuses while its files, or an app built with it,
are on the card. Deploy `main` with `--build`, clone, then put the local
build back.

**Then make it fit every 64 GB card.** The capture is as big as the source
card (63.86 GB), and other "64 GB" cards are over 1 GB smaller. Shrink it, and
scan the result, which is the file that gets flashed:

```bash
./scripts/golden_image/finalize_image.sh --image capture.img.gz --output golden.img.gz
./scripts/golden_image/scan_image_for_secrets.sh --image golden.img.gz \
    --pi magic@magicpi5.local --expect-bytes 60129542144
```

It also blanks every free block with the filesystem offline, which a fill on
the running box cannot promise. `first_boot.sh` grows the partition back to the
card.

To dry-run (walk through the prepare/restore steps without actually dd'ing):

```bash
./scripts/golden_image/clone_live_sd.sh --pi magic@magicpi5.local --dry-run
```

**3. Boot-test every image on a card that is NOT the source card's
size, with NO movie drive attached.** The credential scan says nothing
about whether a unit boots. A same-size card skips the expansion path
and a drive masks the automount path — both bugs that shipped were
invisible for exactly those reasons. Acceptance: boots as
`magicpi-XXXX` (not the source hostname), Media Browser locked, no
saves/states, no watch history, no paired phones, factory browse
filters, docker dormant until VPN provisioned, root partition fills the
card. Then check first boot itself — a unit can look right and still have
skipped a step:

```bash
sudo tail -3 /var/log/magic-first-boot.log    # ends "=== Magic Dingus Box first-boot setup complete ==="
sudo grep '=== FAILED\|\[gave up\]\|\[wait\]' /var/log/magic-first-boot.log    # nothing from this unit's run
sudo /opt/magic_dingus_box/magic_dingus_box_cpp/scripts/verify_box.sh | grep -i 'first'
#   [PASS] first boot completed (/var/log/magic-first-boot.log)
#   [PASS] every first-boot step is recorded complete (20 steps)
#   [PASS] magic-first-boot.service not enabled (disabled)
```

## What happens during a clone

The script runs entirely inside one persistent SSH session (ssh
ControlMaster + ControlPersist). Seven steps:

1. **Verify SSH connectivity** + sudo NOPASSWD on the Pi.
2. **Check SD card size + output-drive free space** (need ~50% of card
   size for compressed output, or full size if `--no-compress`; the
   output directory must already exist — an unmounted external drive
   fails here instead of silently filling the boot disk).
3. **Verify required local tools** (`ssh`, `gzip`, `bc`, `python3` for
   the leak scanner, optionally `pv` for a nice progress bar).
4. **Run `prepare_for_cloning.sh` on the Pi**, which:
   - Checks the movie drive is a mounted filesystem on a different disk
     from the SD root (else refuses, changing nothing)
   - Writes the `cloning_backup/in_progress` marker FIRST (restore is
     armed before the first destructive step), then creates the secret
     stash and records its location in `cloning_backup/secret_stash_path`
   - Stops kiosk + Content Manager + Docker/containerd daemons + the
     periodic timers and the gluetun cascade watcher
   - Snapshots `device_info.json` + `/etc/hostname` + `/etc/hosts` to
     `/var/lib/magic-dingus-box/cloning_backup/` (these need to differ
     on each clone, so we remove them from disk for the dd, then put
     them back during restore)
   - Records salted **fingerprints** (never values) of the box's per-box
     secrets — the WireGuard private key above all — into
     `/etc/magic-dingus/source_secret_fingerprints`, which ships in the
     image (see "One VPN key per box" below)
   - Stashes every secret-bearing file to the movie drive
     (`/mnt/ssd/.mdb-secret-stash`, root-owned 0700: copy all, flush,
     verify byte-for-byte, and only then zero + unlink the originals) and
     the operator's non-shipping playlists/videos alongside it
     (`/mnt/ssd/.mdb-content-stash`) — with the original per-video store
     `data/media_info.json`, which would otherwise name every video the
     box ever had (the image gets a copy pruned to the videos that ship;
     restore puts the original back; the build tree's configure-time copy,
     `build/data/media_info.json`, is deleted instead — nothing reads it
     and the next CMake configure rewrites it — as is any staging copy an
     interrupted write left, `media_info.json.tmp` /
     `.media_info.json.*.tmp`, in either tree) — zeroes free space on both SD
     partitions, and ABORTS if its post-scrub leak check finds any
     credential class still present
   - Deletes first boot's step record
     (`/var/lib/magic-dingus-box/first_boot/` — an image that carried it
     would skip the recorded steps on every unit) and re-enables
     `magic-first-boot.service` (so the cloned image fires `first_boot.sh`
     on its first boot)
   - `sync; sync; drop_caches; sync`
5. **dd the SD card over SSH**, gzip-compressed in flight, written to
   the local `.img.gz` file. Progress shown via `pv` if installed.
6. **Run `restore_after_cloning.sh` on the Pi**, which:
   - Restores every stashed secret to its exact path with its owner and
     mode, verifies each byte-for-byte, then shreds the stash — or exits
     non-zero, keeping the stash and marker, if it cannot
   - Restores `device_info.json` + `/etc/hostname` + `/etc/hosts` from
     backup, and the curated content to its exact path
   - Disables `magic-first-boot.service` (don't re-fire on source)
   - Deletes `/etc/magic-dingus/source_secret_fingerprints` from the
     source (only when the file names this board — a clone keeps its copy)
   - Restarts the Docker stack, Content Manager, kiosk, timers, and
     watchers
   - Removes the marker + backup files
7. **Scan the finished artifact** (`scan_image_for_secrets.sh`): the
   box's live credentials are harvested as needles (never printed) and
   the decompressed image is searched for them. LEAK → the artifact is
   renamed `*.LEAKED.img.gz` and the script exits 1. This is the ship
   gate; `--skip-leak-scan` exists for throwaway images only.

A trap handler (EXIT, INT, TERM, and HUP — a closed terminal counts)
ensures step 6 fires even if the user `Ctrl-C`s during dd or the network
drops mid-stream — the source Pi never gets stuck in the "in-progress"
state. If the dd died partway, the truncated output is renamed
`*.partial` so it can't be mistaken for a good image.

## What happens when the cloned image boots on a new Pi

The new Pi inherits the source's filesystem layout but is missing the
identity files we removed in step 4. systemd starts up normally;
`magic-first-boot.service` (which was enabled by `prepare_for_cloning.sh`
on the source and persisted into the dd) fires before the kiosk service.
That runs `first_boot.sh`, which does:

| Step | What | Cloned Pi behavior |
|------|------|-------------------|
| 1 | Regenerate SSH host keys | Old keys removed, `ssh-keygen -A`; SSH starts after first boot, including recovery of an enabled-but-failed service — every unit gets its own |
| 1b | Regenerate machine-id | New DHCP DUID so clones don't fight the source box for a lease; then **restarts journald** so it writes under the new id (see below) |
| 1c | **Revoke the source's VPN identity** | `services/.env` deleted and every inherited Docker container removed (`docker rm -f`, or straight from `/var/lib/docker/containers` when dockerd is down) — BEFORE the risky expand, and never fatal |
| 2 | Expand root FS to fill SD | `growpart` + `resize2fs` (non-fatal on failure — the wipes below always run) |
| 3 | Generate device identity | New UUID + new hostname `magicpi-XXXX` (hostname files first, gate record last) |
| 4 | Create required directories | (idempotent) |
| 5 | Fix ownership | (idempotent) |
| 6 | **Wipe every per-unit state class** | `services/.env`, all *arr/qBittorrent config + DBs, watch history, paired phones, paired Bluetooth controllers (`/var/lib/bluetooth`), RetroArch saves/states + history (both `data/` and `build/data/`), Wi-Fi profiles, TMDB key, browse filters, MB re-lock, logs/journal (incl. the image's old machine-id journal directory) |
| 6e | Pi 4B pruning | N64/Dreamcast ROMs + playlists deleted on a Pi 4B (runtime gate hides them anyway; this reclaims disk) |
| 7 | Self-disable | Won't run again. If a step FAILED it stays enabled and the next boot retries only what is unfinished — see below |

### No step can stop another, and none runs twice (2026-11)

`first_boot.sh` used to be one linear run under `set -e`: the first
failing command ended it and nothing below ran. That is how the 2026-08-04
image shipped units with the source box's hostname, saves, pairings and
Wi-Fi password — `parted -s` exited 1 in Step 2 — and it failed at the
same line on every boot. Guarding that command fixed that command; every
wipe still depended on every line above it never failing.

The table's rows are now **20 separate steps** (the list is `FB_STEP_TABLE`
at the bottom of the script; Steps 6–6i alone are fourteen of them). Each
runs in its own subshell:

- **A failing step stops at its first error; the steps after it still
  run.** The credential and personal-data wipes no longer depend on the
  expand, the identity step, or each other.
- **A completed step is recorded and never run again.** The record is a
  set of empty files in `/var/lib/magic-dingus-box/first_boot/<board
  serial>/`: `steps` (the list), `<step>.done`, `<step>.attempt.N`. This is
  what makes isolation safe — without it, one harmless step that fails on
  every boot (the expand on an odd card) would keep the service enabled and
  re-run the *wipes* each boot, deleting the customer's own saves, pairings
  and Wi-Fi.
- **A step is tried on at most 3 boots**, counted before it starts, so a
  step that hangs the boot or is cut off by a power loss counts too (a
  step that hangs every time is skipped from the fourth power-on). After
  that it is abandoned. The bound covers the wipes too, deliberately: a
  wipe that first succeeded months later would delete months of the
  customer's data. The cost, accepted: a wipe that fails on boot 1 and
  works on boot 2 also deletes whatever the customer made in between —
  getting the source box's credentials off the unit is worth more.
- **The service disables itself** when every step is done (the log ends
  `=== Magic Dingus Box first-boot setup complete ===`) or when every
  unfinished step has been abandoned (`=== GIVING UP on: …`). Either way it
  never runs again by itself.
- If the record itself cannot be written (root filesystem read-only or
  full), every step still runs — once — and the service is disabled
  whatever the outcome, because an unrecorded wipe would otherwise repeat.

What a failure looks like in `/var/log/magic-first-boot.log` (the line
number is the failing command's line in `first_boot.sh`):

```
=== FAILED step ssh_host_keys at line 431 (exit 1): ssh-keygen -A
=== FAILED step ssh_host_keys (exit 1, attempt 1 of 3) — the remaining steps still run
...
=== FAILED: first-boot setup INCOMPLETE — steps not completed: ssh_host_keys
=== Retrying on the next boot: ssh_host_keys
```

On later boots a finished step logs `[skip] <step>: completed on an
earlier boot`, an abandoned one `[gave up] <step>: …`, and
`stale_journal_dirs` logs `[wait]` until the machine-id step has completed
(before that there is no old journal directory to remove).

`verify_box.sh` **FAILs** such a unit two ways: the log's last run contains
`=== FAILED`, and *"first-boot step(s) never completed: …"* from the record
— which still holds after the service has given up and disabled itself.

**Fixing a unit by hand.** Fix the cause, then:

```bash
# retry only the unfinished steps (finished ones are skipped):
sudo rm -f /var/lib/magic-dingus-box/first_boot/*/*.attempt.*
sudo bash /opt/magic_dingus_box/scripts/golden_image/first_boot.sh

# run ALL of first boot again — this WIPES the unit's saves, pairings, Wi-Fi:
sudo rm -rf /var/lib/magic-dingus-box/first_boot
sudo bash /opt/magic_dingus_box/scripts/golden_image/first_boot.sh
```

Running the script on a finished unit without deleting the record does
nothing and says so (`Every step was already recorded complete — NOTHING
was run`).

**The record must never be in an image.** A clone that inherited "every
step done" would skip every wipe and report success. `prepare_for_cloning.sh`
(Step 3) and `prepare_golden_image.sh` (Step 12) delete the directory where
they enable the service; anything else that arms first boot must do the
same. As a second line, the directory is named after the board's hardware
serial, so a record that did ride along is not read on any other board.

**Journal on first boot (2026-10-26).** journald names its directory after
the machine-id it read at startup (`/var/log/journal/<id>/`) and never
re-reads it, while `journalctl` only reads the current id's directory. Before
this fix a unit's whole first boot was logged under the IMAGE's id, so every
`journalctl -b` said "No journal files were found" until the first reboot
(`verify_box.sh` WARNed "no platform log line", "mode: … -> unknown" and
"logical canvas canary: not logged"; Box health showed an empty journal), and
the old-id directory — the source box's last entries — stayed on the card
forever, out of reach of Step 6c-2's vacuum. Step 1b now runs `systemctl
restart systemd-journald` (`journalctl --flush`/`--rotate` do not move it —
measured on systemd 257) and Step 6c-2 deletes every journal directory named
for another id, unless a process still holds it open (then it WARNs and keeps
it). The removal is its own step (`stale_journal_dirs`) and waits for the
machine-id step: if that failed there is no old directory yet, and running
anyway would record the cleanup as done and leave the image's journal on the
unit once a later boot does change the id. The journal of a first boot
starts at Step 6c-2; Steps 1–6 are in `/var/log/magic-first-boot.log`. Units cloned before this fix still carry
the old directory; after their first reboot (so journald is off it) this
removes it:

```bash
sudo bash -c 'id=$(cat /etc/machine-id); for d in /var/log/journal/*/; do d=${d%/}; n=${d##*/}; [[ ${n%%.*} =~ ^[0-9a-f]{32}$ && ${n%%.*} != "$id" ]] && rm -rfv "$d"; done; true'
```

After ~90 seconds, the kiosk is up in default mode (RetroArch + your
default playlists work). Media Browser is locked because there's no
`.env`. The operator activates it via the Content Manager UI on their
laptop (drops in a WireGuard config; `setup_services.sh` rebuilds the
entire stack from the codified fixtures in `magic_dingus_box_cpp/scripts/data/`).

**Bluetooth pairings do NOT carry over.** A controller paired through
Settings → Pair Wireless Controller lives in `/var/lib/bluetooth` with its
link key; it is stashed out of the image and wiped on first boot (above).
Each customer pairs their own. Modern pads (PlayStation, Xbox, Switch Pro,
8BitDo) need no captured profile either — they get an automatic layout.

**Controller profiles carry over too — deliberately.** `config/controller_profiles.json`
(captured via Settings → Controller Setup) is not in the per-Pi wipe
list above; `first_boot.sh` never touches it. That's intentional, not
a gap: profiles are keyed by USB VID/PID, i.e. by controller *model*
rather than by box, so a profile captured once on the source Pi is
already correct for every clone shipped with that same pad model —
there's nothing per-Pi to reset. A cloned unit that ships with a
different, uncaptured pad just falls back to its built-in mapping (if
it's one of the two shipped pad models) or the legacy N64-adapter
default, and its owner can capture it through the same wizard.

> **Footnote on SSH host keys:** `prepare_for_cloning.sh` deliberately
> leaves the source's host keys in the image (sshd is holding the live
> clone session), and `first_boot.sh` Step 1 regenerates them on every
> unit. The image scanner accordingly reports host keys as
> `expected-present`, not as a leak.

## One VPN key per box (2026-10)

Two VPN clients on **one WireGuard private key knock each other off the
tunnel**: ProtonVPN keeps one peer per key, so every handshake from one
box drops the other — in bursts, on both boxes, with nothing in either
box's logs saying why. Every unit starts life holding the source box's
key, three ways over:

- `services/.env` (`WIREGUARD_PRIVATE_KEY`). `first_boot.sh` wipes it —
  but on the **2026-08-04 image** first boot died at Step 2, long before
  that wipe, so every unit flashed from it kept the key and its
  `magic-dingus-services` brought the stack up on it.
- Docker's own state. `/var/lib/docker/containers/*/config.v2.json`
  embeds each container's environment, gluetun is `restart:
  unless-stopped`, and dockerd starts such a container by itself — `.env`
  or no `.env`. (The 2026-08-04 image carried 5 copies of the key.)
- By hand, when a working `.env` is copied onto a unit.

Three layers now close it (`source_secrets_lib.sh` holds the logic):

1. **Prevent.** `first_boot.sh` Step 1c deletes `.env` and removes every
   inherited container as the first thing after the identity reset —
   before the expand step that once killed first boot — and a failure
   there is logged loudly but never aborts the rest. `prepare` also
   refuses to ship an image with any `config.v2.json` left (post-scrub
   leak check), on top of stashing them.
2. **Detect.** `prepare` records `sha256(salt:value)` (128 bits, random
   salt per image) of every secret-named `.env` value and the Flask HMAC
   secret into `/etc/magic-dingus/source_secret_fingerprints`. On any unit,
   `verify_box.sh` **FAILs** when `services/.env` or any container (running
   or stopped) holds one: *"this unit is using the SOURCE box's WireGuard
   VPN key"*. No value is ever printed.
3. **The source never flags itself.** `restore_after_cloning.sh` deletes the
   file from the source, and the file records a salted hash of the source
   **board's** hardware serial (`/proc/device-tree/serial-number` — burned
   into the SoC, so no dd can copy it). `verify_box.sh` skips the comparison
   on that board, so even a leftover copy is harmless.

### Is a unit using the source's VPN key? (units cloned before 2026-10)

Those units have no fingerprint file. Give them one — it carries only
salted hashes, so piping it between boxes moves no secret:

```bash
# On the Mac. SOURCE = the box the image was made from; UNIT = the clone.
ssh magic@SOURCE 'sudo bash /opt/magic_dingus_box/scripts/golden_image/source_secrets_lib.sh record -' \
  | ssh magic@UNIT 'sudo mkdir -p /etc/magic-dingus && sudo tee /etc/magic-dingus/source_secret_fingerprints >/dev/null'
ssh magic@UNIT 'sudo /opt/magic_dingus_box/magic_dingus_box_cpp/scripts/verify_box.sh'
```

(Both boxes need a tree with `source_secrets_lib.sh` — sync or OTA first.
The fingerprints describe the source's **current** secrets: do this before
rotating its key, or it cannot recognise the old one.)
A FAIL on *"WireGuard VPN key"* means that unit is fighting the source for
the tunnel. Fix the unit: remove its stack containers (`sudo docker rm -f
$(sudo docker ps -aq --filter name=mdb_)`), **Reset Media Browser** in its
Content Manager, then set it up with a WireGuard config generated **for that
unit** in the ProtonVPN dashboard (NAT-PMP on). If units are out of reach,
fix it from the source side instead: generate a new WireGuard config for the
SOURCE box, upload it there, and **delete the old config in the ProtonVPN
dashboard** — that revokes the leaked key on every unit at once.

### Does an old image carry the VPN key?

`scan_image_for_secrets.sh` already harvests `WIREGUARD_PRIVATE_KEY` (every
`services/.env` value outside a short non-secret list) and searches the whole
decompressed image for it, Docker's `config.v2.json` and containerd's
`meta.db` included. `--vpn-key` narrows the report to just that question:

```bash
./scripts/golden_image/scan_image_for_secrets.sh --image ~/golden-2026-08-04.img.gz \
    --pi magic@SOURCE --vpn-key
```

- `LEAK: env:WIREGUARD_PRIVATE_KEY ... appears N time(s)` → every unit
  flashed from that image started with the source's key. Audit those units
  (above) or rotate the source's key.
- The harvest reads the source's **current** key. Run this **before**
  rotating; after a rotation, scan for the old key with a needles file
  instead (`--needles FILE`, one line `env:WIREGUARD_PRIVATE_KEY<TAB>key`,
  `chmod 600`, delete it afterwards). A box with no key makes the scan exit 2
  ("not a pass"), never CLEAN.
- The search is over raw bytes, so a key split across two non-adjacent ext4
  blocks could be missed; a hit is definitive, a clean is strong evidence.
  The live-unit check above is the authoritative one.

## Recovery if a clone goes sideways

If the Mac script crashes after running `prepare_for_cloning.sh` but
before `restore_after_cloning.sh` (network drop, kernel panic, force
quit), the source Pi will be in a degraded state: services stopped,
identity files missing. To recover, SSH to the Pi and run the restore
manually:

```bash
ssh magic@<your-box>.local "sudo /opt/magic_dingus_box/scripts/golden_image/restore_after_cloning.sh"
```

The restore script is idempotent — running it without an in-progress
marker (and with no stash pending) is a no-op, and re-running it after a
partial restore finishes the job without ever copying a stash back twice.
So it's always safe to run if you're not sure whether the Pi needs
restoration.

### Reboot safety: the source Pi lost power or rebooted mid-clone

Nothing is lost. Every secret `prepare_for_cloning.sh` removed from the SD
— `services/.env` (VPN key, qBittorrent password), the Radarr/Sonarr/
Prowlarr databases, `config.xml` files and their `Backups/` zips,
`flask_secret.key` (phone pairings), the TMDB key, the Wi-Fi profile, the
paired Bluetooth controllers (`/var/lib/bluetooth`; `bluetooth.service` is
stopped for the clone and restarted by restore), the
boot-partition cloud-init files — is in `/mnt/ssd/.mdb-secret-stash` on the
movie drive, which survives the reboot and is never part of the dd'd SD
card. (Before this, the stash lived in `/dev/shm`: a reboot erased it, and
restore then reported "nothing to restore" and exited 0 while the box had
permanently lost all of it.)

To recover:

1. Boot the Pi **with the movie drive attached**. On an SD root,
   `first_boot.sh` recognises the source card by its CID and refuses to
   run. The box comes up stripped: no `.env` (so the Docker stack stays
   down) and **no Wi-Fi profile** — reach it over Ethernet or the USB
   gadget (`magic@10.55.0.1`) if Wi-Fi does not come back.
2. Run the same command as above:
   ```bash
   sudo /opt/magic_dingus_box/scripts/golden_image/restore_after_cloning.sh
   ```
   It mounts `/mnt/ssd` if the udev rule has not already, restores and
   verifies every file, shreds the stash, and brings the services back.

Restore **exits non-zero and says why** rather than restoring nothing
quietly. Nothing is deleted on any of these paths, so re-running is safe:

| Message | Meaning | Do |
|---|---|---|
| `... /mnt/ssd is NOT mounted` | The stash is on a drive that is not attached | Attach the drive, re-run |
| `SECRET STASH IS MISSING` | A stash was started and is gone (the `--allow-ram-stash` RAM stash after a reboot, or a reformatted drive) | Those files are unrecoverable. `--accept-secret-loss` brings the box back without them; Media Browser then needs re-provisioning |
| `... failed to restore` | A file would not go back (full disk, I/O error) | Fix the cause, re-run — the stash is kept |

A box whose root is NOT on an SD card (USB/NVMe) has no card CID, so
`first_boot.sh` cannot tell it from a clone: **do not reboot such a box
mid-clone.** If it happens anyway, first-boot runs its per-unit wipes
(saves, pairings, identity — those are not undone) and deletes
`cloning_backup/`, marker included; the secret stash on the drive
survives, and restore still finds and restores it.

## When to use this vs. `prepare_golden_image.sh`

| Scenario | Use |
|---|---|
| Capture current Pi state with full library/data preserved on source | **`clone_live_sd.sh`** (live clone, source untouched) |
| Wipe source Pi's user data + create a "fresh defaults" image | `prepare_golden_image.sh` (destructive) → `create_image.sh` |

> **The legacy paths have NO credential scan.** `prepare_golden_image.sh`,
> `create_image.sh` and `flash_image.sh` predate
> `scan_image_for_secrets.sh`, so an image produced through them has
> never been checked against the artifact — the only check that counts.
> If you must use them, run the scanner by hand on the result before
> anything ships:
> `./scripts/golden_image/scan_image_for_secrets.sh --image <img.gz> --pi <host>`.
> For shipping units, `clone_live_sd.sh` is the only supported path.

The live-clone tooling captures whatever state the Pi is in RIGHT NOW
(plus the per-Pi identity manipulation that lets the cloned image
self-configure). `prepare_golden_image.sh` actively wipes user state
on the source Pi (game saves, settings, downloaded movies in Radarr's
DB, etc.) — useful if you want to start fresh, but not if you have a
working library you want to keep using on the source while building
the golden image.

## Update channel — clones always ship on stable

A source box on the **beta** OTA channel (`config/update_channel` = `beta`,
the owner's early-release opt-in) cannot be cloned: `prepare_for_cloning.sh`
refuses at preflight, before touching anything. Switch it back first:

    /opt/magic_dingus_box/magic_dingus_box_cpp/scripts/update.sh channel stable

`first_boot.sh` Step 6i also deletes the flag on every clone, and
`verify_box.sh` WARNs on any box still on beta. How betas are cut,
promoted and pulled: `magic_dingus_box_cpp/docs/RELEASING.md`.

## Boot config (2026-07-16)

`/boot/firmware/config.txt` on the source Pi carries the RetroArch
performance-headroom settings, and cloned Pis inherit them via the SD
image:

- `force_turbo=1` **removed** — lets the SoC downclock at idle for
  thermal headroom (~6 °C cooler idle measured); the `performance`
  CPU governor still pins ARM at 2 GHz whenever the kiosk runs, so
  gameplay clocks are unchanged.
- `gpu_mem=76` (was 128) — the KMS/V3D stack allocates from CMA, not
  firmware memory, so the larger carve-out was pure waste; 76 MB is
  the firmware-recommended floor for this stack.

Rollback: `/boot/firmware/config.txt.bak-headroom` on the source Pi
holds the pre-change file (`sudo cp` it back and reboot).

## Raspberry Pi 5 (2026-07-20)

The app binary is board-agnostic (runtime detection via
`platform::PlatformProfile`; one arm64 OTA artifact serves both
boards), but **SD images are per-board concerns**. A Pi 4 golden
image will boot a Pi 5 only if it is a full Raspberry Pi OS
Bookworm 64-bit image with `kernel_2712.img` present (stock images
ship it; firmware auto-selects it on Pi 5). Checklist for building
the first Pi 5 golden image:

- **Base OS**: Raspberry Pi OS **Trixie 64-bit** — this matches the
  production Pi 4B, which runs Trixie (Debian 13, kernel 6.12,
  GStreamer 1.26, libgpiod 2.2) as of 2026-07-22 despite older repo
  comments saying Bookworm. Bookworm also boots a Pi 5; Bullseye
  cannot boot one at all.
- **config.txt**: use `[pi4]` / `[pi5]` conditional sections for any
  model-specific settings. Drop `gpu_mem=76` from the `[pi5]` path —
  the setting is ignored on Pi 5 (fully CMA-based).
- **Overlays to carry over** (same lines work on Pi 5; they bind via
  RP1/pinctrl-rp1 automatically): `dtoverlay=dwc2,dr_mode=peripheral`
  for the USB gadget — VERIFIED WORKING on Pi 5 (2026-07-22 bench):
  enumerates on the USB-C power connector; note stock-image
  cloud-init/netplan silently fails to configure usb0 (and wlan0) —
  create the NetworkManager profiles with nmcli instead. Note the
  production Pi 4 has `gpio-shutdown` **commented out** — GPIO 3 is
  handled by `kiosk-standby-watcher.service` instead (unit + script
  are in the repo); carry the watcher, not the overlay.
- **Disable the desktop on fresh installs**: `sudo systemctl
  set-default multi-user.target && sudo systemctl disable lightdm`,
  then reboot. On a stock desktop image the kiosk and lightdm RACE
  for DRM master at every boot — the kiosk can win for many boots in
  a row (it did, all afternoon on the first bench Pi 5) and then
  lose one, failing with "Failed to set DRM master (Permission
  denied)". Production images must never ship with a display
  manager enabled.
- **kiosk-standby-watcher (updated 2026-08-03)**: the watcher is now
  clone-safe and ships ENABLED — its reconcile acts only on runtime
  switch transitions and never stops services on an ambiguous
  HIGH-at-boot (an unwired switch floats HIGH), so a bench Pi without
  the harness just runs normally. Install everything harness-related
  with `magic_dingus_box_cpp/scripts/setup_harness_services.sh`
  (watcher + LED animations, and it REMOVES any GPIO 24 device-tree
  overlay).
  Two hard rules it encodes:
  1. `power-switch-check.service` must never be auto-enabled — it halts
     on that same ambiguous HIGH, which would power off every
     not-yet-assembled unit at first boot.
  2. **Nothing in the device tree may claim GPIO 24.** The KIOSK owns
     that pin and uses it for the restart button (press = restart the
     kiosk service, ~10s back to the menu — NOT an OS reboot). A
     gpio-key overlay was tried there on 2026-08-03 to get a logind
     reboot instead; it worked and was rejected on the hardware for
     being a 90-second cold boot when the owner just wants the UI
     back. It must be actively removed, not merely left out: libgpiod
     requests every kiosk input line in ONE bulk call, so a
     kernel-owned GPIO 24 fails the whole request and takes all four
     buttons, the encoder switch and every LED down with it — observed
     live the same day.
- **Pre-clone hygiene.** Before stopping services, `prepare_for_cloning.sh`
  lists known operator backups and validation artifacts under `/home/magic`
  and `/root` and refuses to clone until they are moved off the SD card.
  These include OTA rollback state, `mdb-bench/services.env.backup`,
  Bluetooth source and validation snapshots, hardware validation reports
  and save backups, and known bench scripts and OTA test logs. Confirm
  `mountpoint /mnt/ssd` succeeds before using the movie drive for storage.
  Clone preparation also strips the watch-history DB and the operator's
  Wi-Fi profile from the image and vacuums journal and audit logs.
  `first_boot.sh` wipes RetroArch saves/states on new units (pristine
  policy, decided 2026-08-03 — data/media playlist content still
  ships) and resets the personal mb_* browse filters to defaults.
- **MOVIES drive mount + library self-import**: fstab gets
  `LABEL=MOVIES /mnt/ssd ext4 noauto,nofail 0 0` and the drive is
  actually mounted by `udev/99-magic-movies-mount.rules` on device
  appearance (boot or hotplug). **Never use `x-systemd.automount`
  here** — an automount unit starts at boot even with `noauto`, and on
  a unit with no drive attached (every unit, at first customer
  power-on) the boot hangs until the hardware watchdog resets the
  board, which reads as a reboot loop; `nofail` does not help because
  it governs the mount, not the automount (measured on hardware
  2026-08-04, table in the udev rule file and CLAUDE.md).
  `magic-dingus-library-import.service` (WantedBy=mnt-ssd.mount) runs
  `import_library_movies.sh` whenever the drive mounts — so a
  pre-loaded movie drive populates the kiosk Library automatically on
  fresh provisions, replacement SDs, or swapped drives. All installed
  by setup_services.sh, re-asserted by sync_source_box.sh and
  prepare_for_cloning.sh Step 2d so a stale blocking entry can never
  reach a customer.
- **Quiet, branding-free kiosk boot**: `systemctl disable getty@tty1`;
  in config.txt set `disable_splash=1` (removes the firmware rainbow);
  in cmdline.txt remove the plymouth `splash` keyword and append
  `logo.nologo vt.global_cursor_default=0 loglevel=3 plymouth.enable=0`
  (alongside stock `quiet`). Result: power-on → plain black → the MDB
  intro video, with NO Raspberry Pi OS splash, console text, cursor,
  or login prompt. (fsck output still shows on a genuinely dirty boot
  — that's intentional, it's a real-problem signal.)
- **Cooling is mandatory for Pi 5 production units**: a bare bench
  board hit 85-88 °C and hard-throttled (`throttled=0xe0006`) under
  a single x264 encode. Decode-only playback is fine even throttled
  (1080p30 H.264 measured 6.1x realtime), but RetroArch-class
  sustained load needs the Active Cooler + enclosure airflow.
  With the Active Cooler fitted, idle dropped to ~55 °C.
- **Emulation overclock (validated 2026-07-26, in the shipping
  enclosure with Active Cooler)**: `arm_freq=2600` + `v3d_freq=1000`
  under a `[pi5]` filter. N64/Dreamcast are CPU-bound so clock ≈
  emulation speed; this is +8% CPU for free.
  - `2800` + `over_voltage_delta=50000` **FAILS** — 85 °C and
    throttling within 4 min, clock sagging 2800→2601. The *overvolt*
    is the problem, not the clock (power ~ V²×f); dropping it bought
    back 6-7 °C.
  - `2600` at **stock voltage** passes: stress-ng all-4-core worst
    case peaked 80.1 °C and NEVER throttled; real PS1 emulation
    peaked 63.1 °C / steady 59.3 °C — 22 °C below the 85 °C limit.
  - Re-validate on the first production units: silicon varies board
    to board, and a marginal overclock fails as random instability.
- **`rotary-encoder` overlay**: NOT scripted anywhere — it is baked
  into the Pi 4 golden image's config.txt by hand. Captured from the
  production Pi 4B (2026-07-22); use this exact line:

  ```
  dtoverlay=rotary-encoder,pin_a=17,pin_b=27,relative_axis=1,steps-per-period=2
  ```

  Without it the encoder produces no `EV_REL` events and seeking dies.
- **Audio**: nothing to configure — sink resolution is dynamic as of
  the Pi 5 groundwork change. The Settings menu hides "Headphone" on
  Pi 5 (no analog jack). If a build needs analog out, add a USB DAC
  or I2S HAT; it will be picked up as the analog sink automatically.
- **Power/cooling**: 5.1V/5A PSU recommended (on 3A supplies the
  firmware caps USB at 600 mA); fit the official Active Cooler for
  sustained RetroArch/decode loads — the Pi 5 runs hotter than the
  4B and a sealed MDB enclosure needs a vent path.
- **To validate on first Pi 5 boot**: rotary encoder + buttons + LEDs
  (GPIO now found by chip label), HDMI audio after boot and after a
  RetroArch session, 1080p H.264 playback headroom (software decode
  on Pi 5 — watch CPU + RAM on the 2GB board), RetroArch launch/
  return (Vulkan V3D 7.1 — the `video_threaded=false` /
  `max_swapchain_images=2` workarounds are Pi 4-tuned and pinned
  identical on Pi 5 until re-benchmarked; see
  `test_launch_contract.cpp`), power-switch halt/wake behavior.
- **HEVC experiment (both boards, optional)**: production runs
  GStreamer 1.26, the release where the SAND-format fix for
  `v4l2slh265dec` landed (see the long comment in `gst_player.cpp`).
  The element is still force-disabled from the Bookworm era. Worth
  re-testing hardware HEVC decode on Trixie — Pi 4's rpivid block
  and Pi 5's HEVC block both go through that element. Only lift the
  disable if playback proves stable.

## One image, two boards (2026-07-30)

The golden image cloned from the Pi 5 production box now serves **both**
the Pi 5 and Pi 4B products. Flash the same image either way; the box
configures itself. Four layers make that true:

1. **Boot config** — `/boot/firmware/config.txt` uses conditional
   sections: `[pi5]` carries `v3d_freq=1000` + `kernel=kernel8.img`
   (4 KB pages for flycast); `[pi4]` carries `gpu_mem=76`. The shared
   `[all]` overlays (USB gadget, rotary encoder) are the original Pi 4
   lines and work identically on both. Backup of the pre-dual-board
   file: `config.txt.bak-dualboard` on the source Pi.
2. **Kiosk runtime gate** — `PlatformProfile::unsupported_game_systems`
   (Pi 4: n64 + dreamcast). `PlaylistLoader::filter_for_platform`
   removes those items/playlists from the menu at load time. This is
   the source of truth: even if N64 content lands on a Pi 4 box later
   (web-admin upload), the menu never shows what the board can't run.
3. **First-boot pruning** — `first_boot.sh` Step 6e detects a Pi 4B and
   deletes the N64/Dreamcast ROMs, per-game thumbnails, and playlists
   from the flashed card, reclaiming multiple GB of SD space for
   operator videos. (The runtime gate would hide them anyway; this
   step is purely about disk.)
4. **Service tuning gate** — `setup_services.sh` applies Radarr
   preferredSize 40/70 MB/min (the Pi 5 retune) normally, but drops
   back to the lean 25/40 values when it detects a Pi 4B at provision
   time. Same maxSize on both.

New units of either board type: flash this image, done. Units already
in the field on Bookworm (the pre-Trixie Pi 4 fleet, frozen at
v1.6.4): use `migrate_box.sh` — `backup` a box over SSH, reflash its
SD with this image, boot once, `restore`. It preserves the owner's
videos/ROMs/saves/playlists, settings, controller profiles, WiFi,
hostname, Media Browser credentials + library, and paired phones, and
finishes with `verify_box.sh`. Game playlists restore through a
same-system dedupe so the image's `games_*` set doesn't end up next to
the old-name playlists as duplicate menu rows.

## Performance notes

| Network | ~32 GB SD clone time |
|---|---|
| Wired Ethernet (1 Gbps) | ~5-10 min |
| USB-Gadget Ethernet | ~30-50 min |
| WiFi 5 (802.11ac) | ~30-90 min |
| WiFi 4 (802.11n) | ~2-4 hours |

Compression is `gzip -1` (fast, not max). On typical Pi content the
output is ~50% of the source size. Use `--no-compress` to skip if
you'd rather have a raw `.img` file (some flashing tools require it).

## Output file flow

```
~/golden_image_2026-04-26.img.gz
        │
        ├──► Raspberry Pi Imager → "Use custom" → flash to SD
        │
        └──► Or via dd: gunzip < golden_image.img.gz | sudo dd of=/dev/diskN bs=4M
```

**Never apply Imager's OS customisation (the gear icon) to a golden
image.** It writes the operator's own Wi-Fi SSID and PSK, and often an
SSH key and username, into the boot partition of every card flashed —
undoing the entire credential scrub `prepare_for_cloning.sh` performs
and shipping your home network's password inside each unit sold. Imager
remembers saved settings between runs and offers to reapply them, so
this is a "click Yes once by reflex" failure, not a deliberate one:
answer **NO** to "Would you like to apply OS customisation settings?".
Customers join Wi-Fi from the kiosk's own Settings screen; a golden card
must ship with no network configured.


## Final artifact checks after a live capture

A live `dd` is not an atomic filesystem snapshot. Even after service shutdown
and `sync`, the captured ext4 journal can require recovery and its allocation
bitmap can lag writes. Do not distribute a candidate solely because capture
and source restoration completed.

Before accepting a live-captured image:

1. Keep the original candidate private. Extract its root partition into an
   unmounted regular file on the operator's drive, using the image's partition
   table offsets (never assume an offset from another image).
2. Run `e2fsck -fy` on that extracted filesystem to replay the journal and
   reconcile allocation counts. Exit 1 means corrections were made; other
   nonzero statuses require investigation. Run `e2fsck -fn` afterwards and
   require exit 0.
3. Run `zerofree` on the unmounted extracted filesystem. It uses ext4's
   allocation bitmap to clear deleted-file remnants that a live free-space
   fill can miss. Run `e2fsck -fn` again and require exit 0.
4. Reassemble a NEW image, preserving the partition table, boot partition,
   partition offsets, and total byte length. Never modify the donor block
   device or overwrite the original capture during repair.
5. Run `scan_image_for_secrets.sh` on the complete reassembled artifact with
   the restored source Pi and `--expect-bytes` set to the source device's exact
   size. Require a clean result, then calculate the final SHA-256 checksum.
6. Boot a newly flashed card on both boards before declaring the image
   production accepted. Donor validation does not replace this test.

The operator-side tools are e2fsprogs (`e2fsck`) and zerofree; these are image
maintenance tools, not kiosk runtime dependencies. On macOS, Homebrew supplies
e2fsprogs; zerofree can be built from its upstream/Debian source against that
installation's libext2fs. Do not substitute blind byte replacement for filesystem
repair or bitmap-aware free-space clearing.

The 2026-10-21 capture exposed another source of remnants: an inactive legacy
`/var/swap`. Free-space fills cannot touch allocated swap. Preparation now
rejects active disk swap (zram is allowed), validates standard/fstab swap paths,
and clears inactive root-filesystem swap before recreating its header with the
same UUID and size. Two smaller gaps, found on 2026-12-22 by scanning the
prepared card itself: ext4 holds 16 MB of free blocks back from every writer
(`/sys/fs/ext4/<dev>/reserved_clusters`, set to 0 for the last part of the
fill), and journald's preallocated files keep old block contents (the journal
stays in RAM during a clone). On Trixie `/var/swap` is not inactive even though
`/proc/swaps` lists only `/dev/zram0`: it is zram's writeback file and holds
live memory. Preparation stops that swap before clearing the file, so the source
has no swap until `restore_after_cloning.sh` starts it again. A failed credential
scan always quarantines the candidate;
never waive a VPN/API-key finding because the corresponding live file was
removed successfully.
