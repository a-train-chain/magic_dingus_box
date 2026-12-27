#!/usr/bin/env python3
"""Auto-blocklist Radarr/Sonarr queue items that will never finish on their own.

Three failure classes are handled, the first two for BOTH *arrs:

1. STUCK WARNINGS (the original 2026-05-26 scam-completion case): trash
   indexers post torrents whose name reads as a legitimate release
   (correct title, year, "1080p", quality tag) but whose actual content
   is a .txt redirector or a .exe malware payload. The release passes
   the quality-profile filters AND the Custom Format scam-rejection
   filters (which only see the release TITLE), the torrent completes,
   the import fails with "unsupported extension" — and the queue item
   sits in warning forever, blocking the operator from getting the real
   content.

2. STUCK DOWNLOADS: nobody is sharing the copy that was picked, or they
   share it at a crawl. Neither *arr recovers on its own: qBit stall states
   surface as a WARNING, never a FAILURE, so Failed Download Handling can't
   fire (Sonarr#7382, closed not-planned), and the stuck item makes them
   reject every live replacement with "Release in queue already meets
   cutoff". Read from qBittorrent itself, not from the *arrs' message:
     - NOTHING ARRIVED (<= 2%) and not one new byte in 45 minutes: swap it.
       Includes a magnet that never gets its file list (metaDL), which the
       *arrs report as plain "queued" with no message.
     - PART-WAY and under 1% gained in 3 hours: look for another copy first
       and swap only if there is one. Until 2026-12 these were left for the
       operator, but the prompt that told them had been switched off: one
       film sat for 38 hours, through 150 runs of this timer, and its
       replacement then took 40 minutes. One look per run (up to 110 s; the
       unit is killed at 300) and one per 3 hours per download.
   Only time the torrent really ran counts, by qBit's own time_active:
   paused for a film or a game, queued behind others, box off, and VPN down
   all stop the clock. That is also why the clocks can outlive a reboot,
   and why the minute or two of reconnecting after every resume can't add
   up: the next byte clears it.

3. NO ENGLISH (films): an English film whose file turns out to hold only
   other languages. The Custom Formats go by the release NAME, and a name
   can say nothing; once the file is in the library Radarr has read its
   real audio tracks. The copy is blocklisted, the file deleted and a new
   search started. Only for a file Radarr picked by itself in the last
   LANGUAGE_WINDOW_DAYS, and only when every track names its language.

For each condemned record this watchdog:
  1. Removes the queue item with blocklist=true (so the same release
     never gets grabbed again) + removeFromClient=true (qBit deletes
     the torrent) + skipRedownload=true (we fire our own search below,
     deterministically, instead of relying on *arr-internal redownload
     behavior that only covers some states)
  2. Triggers a fresh search — MoviesSearch per movie for Radarr,
     SeasonSearch per (series, season) for Sonarr — so a real
     alternative is grabbed. autoRedownloadFailed=true already handles
     FAILED items; warnings and stalls need this explicit kick.

Sonarr caveat: a season pack is N queue rows (one per episode) sharing
one downloadId, and deleting any one row cancels the whole download
(siblings then 404 by design) — so condemned rows are grouped by
downloadId and exactly one row per download is deleted.

Idempotent + best-effort: if nothing matches, exits cleanly without
changing anything. A missing API key skips that *arr's pass (boxes
provisioned before Sonarr existed have no SONARR_API_KEY). Designed to
run via a 15-min systemd timer.
"""
import http.client
import json
import re
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path

# Connection-level failures that must never flap the unit: OSError covers
# RST/timeouts/URLError; HTTPException covers orderly-FIN truncations
# (IncompleteRead/BadStatusLine); ValueError covers a truncated 200 body
# failing json.loads.
NET_ERRORS = (OSError, http.client.HTTPException, ValueError)

ENV_FILE = Path("/opt/magic_dingus_box/services/.env")
RADARR_BASE = "http://localhost:7878/api/v3"
SONARR_BASE = "http://localhost:8989/api/v3"

# Message signatures that mean "this download is junk, blocklist it."
# Conservative — only patterns where we're confident a re-grab is wanted.
# Add patterns here as new scam variants are observed.
BAD_SIGNATURES = [
    r"unsupported extension",
    r"no videos? in folder",
    r"sample file is too large",
    r"sample\b.*not.*acceptable",
    r"invalid video file",
    # File-level: any executable in the imported tree
    r"\.exe\b", r"\.bat\b", r"\.scr\b", r"\.cmd\b", r"\.com\b",
    r"\.vbs\b", r"\.lnk\b", r"\.msi\b", r"\.ps1\b",
]
BAD_RE = re.compile("|".join(BAD_SIGNATURES), re.IGNORECASE)

# Stuck downloads (failure class 2 above). Seconds of running time.
QUIET_LIMIT_S = 45 * 60      # not one new byte, with next to nothing so far
NEARLY_NOTHING = 0.02
CRAWL_LIMIT_S = 3 * 3600     # less than CRAWL_GAIN of the file gained
CRAWL_GAIN = 0.01
LOOK_AGAIN_S = 3600          # after a look for another copy that failed
LOOK_TIMEOUT_S = 110         # the *arrs answer after their slowest site: 79 s seen
RUNNING_STATES = {"stalledDL", "metaDL", "forcedMetaDL", "downloading", "forcedDL"}
# The *arrs reject everything while a download of the title is queued. That
# reason goes away with the stuck copy; any other one stays.
QUEUE_RE = re.compile(r"\bqueued?\b", re.IGNORECASE)
# On disk, so a box that is switched off every night still gets to 3 hours.
# Torrent hashes and counters only; first_boot.sh wipes it on clones.
STALL_STATE_FILE = Path("/var/lib/magic-dingus/stall_watch.json")
CLOCK_KEYS = ("added", "active", "counting", "have", "mark", "quiet", "crawl")
QBIT_BASE = "http://localhost:8080/api/v2"

# Failure class 3. Track languages as Radarr lists them: "spa/eng".
ENGLISH = {"eng", "en"}
UNNAMED = {"", "und", "mul", "mis", "zxx", "unk"}
LANGUAGE_WINDOW_DAYS = 3


def env_var(name):
    if not ENV_FILE.exists():
        return None
    with open(ENV_FILE) as f:
        for line in f:
            if line.startswith(name + "="):
                return line.split("=", 1)[1].strip()
    return None


def api(base, key, method, path, body=None, timeout=20):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(
        base + path, data=data, method=method,
        headers={"X-Api-Key": key, "Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        raw = r.read()
        return json.loads(raw) if raw else None


def read_qbit():
    """{"torrents": {hash: info}, "connected": bool}, or None if it didn't
    answer."""
    password = env_var("MDB_QBIT_PASS") or env_var("QBITTORRENT_ADMIN_PASSWORD")
    if not password:
        return None
    try:
        login = urllib.parse.urlencode({"username": "admin", "password": password})
        with urllib.request.urlopen(QBIT_BASE + "/auth/login", login.encode(),
                                    timeout=10) as r:
            cookie = (r.headers.get("Set-Cookie") or "").split(";")[0]
        if not cookie:
            print("[auto-blocklist] qBittorrent refused the password", file=sys.stderr)
            return None

        def get(path):
            req = urllib.request.Request(QBIT_BASE + path, headers={"Cookie": cookie})
            with urllib.request.urlopen(req, timeout=20) as r:
                return json.load(r)

        torrents = {str(t["hash"]).lower(): t for t in get("/torrents/info")}
        status = get("/transfer/info").get("connection_status")
        return {"torrents": torrents, "connected": status != "disconnected"}
    except (*NET_ERRORS, KeyError, TypeError, AttributeError) as e:
        print(f"[auto-blocklist] qBittorrent unreachable: {e}", file=sys.stderr)
        return None


def tunnel_healthy() -> bool:
    """Gluetun's own healthcheck: DNS + TCP + TLS through the VPN."""
    try:
        out = subprocess.run(
            ["docker", "inspect", "-f", "{{.State.Health.Status}}", "mdb_gluetun"],
            capture_output=True, text=True, timeout=15)
    except (OSError, subprocess.SubprocessError):
        return False
    return out.stdout.strip() == "healthy"


def message_matches_bad_signature(messages_block) -> bool:
    """Walk the *arr statusMessages structure looking for our signatures.

    statusMessages is a list of dicts each with 'title' + 'messages':
      [{ "title": "outer summary", "messages": ["inner line 1", ...] }, ...]
    """
    if not messages_block:
        return False
    for entry in messages_block:
        if BAD_RE.search(entry.get("title", "") or ""):
            return True
        for m in entry.get("messages", []) or []:
            if BAD_RE.search(m or ""):
                return True
    return False


def load_clocks():
    """{hash: clock} from the last run. Anything odd in it starts over."""
    try:
        with open(STALL_STATE_FILE) as f:
            saved = json.load(f)
        return {h: c for h, c in saved.items()
                if isinstance(c, dict)
                and all(isinstance(c.get(k), int) for k in CLOCK_KEYS)}
    except (OSError, ValueError, AttributeError):
        return {}


def save_clocks(clocks):
    try:
        if not clocks:
            STALL_STATE_FILE.unlink(missing_ok=True)
            return
        STALL_STATE_FILE.parent.mkdir(parents=True, exist_ok=True)
        tmp = STALL_STATE_FILE.with_suffix(".tmp")
        with open(tmp, "w") as f:
            json.dump(clocks, f)
        tmp.replace(STALL_STATE_FILE)
    except OSError as e:
        print(f"[auto-blocklist] could not save the stall clocks: {e}",
              file=sys.stderr)


def advance(prev, t, online):
    """One torrent's clocks after this run, in seconds it really ran.

    quiet: since its last new byte. crawl: since it last gained CRAWL_GAIN of
    its size, measured from `mark`. An interval counts only if the torrent was
    running, with the VPN up, at both ends of it. A torrent that was added
    again or lost its files starts over: it gets its full time.
    """
    added = int(t.get("added_on") or 0)
    active = int(t.get("time_active") or 0)
    have = int(t.get("completed") or 0)
    size = int(t.get("size") or 0)
    counting = bool(online and t.get("state") in RUNNING_STATES)
    # Under CRAWL_GAIN is only the unfinished pieces a restart forgets.
    if (prev is None or prev["added"] != added
            or (size > 0 and prev["have"] - have >= size * CRAWL_GAIN)):
        return {"added": added, "active": active, "counting": counting,
                "have": have, "mark": have, "quiet": 0, "crawl": 0}
    # max(): a killed qBittorrent forgets up to an hour of time_active.
    ran = max(0, active - prev["active"]) if counting and prev["counting"] else 0
    mark = min(prev["mark"], have)
    crawl = prev["crawl"] + ran
    if size > 0 and have - mark >= size * CRAWL_GAIN:
        mark, crawl = have, 0
    return {"added": added, "active": active, "counting": counting,
            "have": have, "mark": mark,
            "quiet": 0 if have > prev["have"] else prev["quiet"] + ran,
            "crawl": crawl}


def share_done(t) -> float:
    size = int(t.get("size") or 0)
    return int(t.get("completed") or 0) / size if size > 0 else 0.0


def watch_stalls(clocks, qbit, online):
    """Advance every unfinished torrent's clocks. Returns (dead, crawling):
    hashes to swap now, and hashes to swap if there is another copy, longest
    stuck first."""
    unfinished = {h: t for h, t in qbit["torrents"].items() if share_done(t) < 1}
    for h in set(clocks) - set(unfinished):
        del clocks[h]
    dead, crawling = set(), []
    for h, t in unfinished.items():
        c = clocks[h] = advance(clocks.get(h), t, online)
        done = share_done(t)
        if c["quiet"] or c["crawl"]:
            print(f"[auto-blocklist] watching {h[:6]}: {t.get('state')}, {done:.0%}, "
                  f"nothing new for {c['quiet'] // 60} min, under "
                  f"{CRAWL_GAIN:.0%} gained in {c['crawl'] // 60} min")
        if not c["counting"]:
            continue
        if done <= NEARLY_NOTHING and c["quiet"] >= QUIET_LIMIT_S:
            dead.add(h)
        elif c["crawl"] >= CRAWL_LIMIT_S:
            crawling.append(h)
    crawling.sort(key=lambda h: -clocks[h]["crawl"])
    return dead, crawling


def download_hash(rec) -> str:
    return str(rec.get("downloadId") or "").lower()


def has_alternative(releases, title, pack=False, by_hand=()) -> bool:
    """Whether the *arr would take one of these once the stuck copy is gone.
    The same upload listed by another site is the same stuck copy, and one
    episode (Sonarr lists them for a season too) is no substitute for a pack.
    by_hand: ids of sites the *arr lists but never picks from by itself."""
    def plain(text):
        return re.sub(r"[^a-z0-9]+", "", str(text or "").lower())
    for r in releases if isinstance(releases, list) else []:
        if not isinstance(r, dict) or plain(r.get("title")) == plain(title):
            continue
        if pack and not r.get("fullSeason"):
            continue
        if r.get("indexerId") in by_hand:
            continue
        reasons = r.get("rejections") or []
        if not r.get("rejected") or (
                reasons and all(QUEUE_RE.search(str(x)) for x in reasons)):
            return True
    return False


def release_query(rows) -> str:
    """The *arr's own search for what this download was meant to be."""
    first = rows[0]
    if "movieId" in first:
        return f"/release?movieId={first['movieId']}"
    if len(rows) == 1:
        return f"/release?episodeId={first['episodeId']}"
    return f"/release?seriesId={first['seriesId']}&seasonNumber={first['seasonNumber']}"


def look_for_swap(clocks, crawling, queues):
    """The one part-way download to swap this run, as a hash, or None.
    queues: [(base, key, records)]. Asks for at most one download per run."""
    for h in crawling:
        for base, key, records in queues:
            rows = [r for r in records if download_hash(r) == h]
            if not rows:
                continue
            clock = clocks[h]
            try:
                by_hand = {i["id"] for i in api(base, key, "GET", "/indexer") or []
                           if not i.get("enableAutomaticSearch")}
                found = has_alternative(
                    api(base, key, "GET", release_query(rows), timeout=LOOK_TIMEOUT_S),
                    rows[0].get("title"), pack=len(rows) > 1, by_hand=by_hand)
            except (*NET_ERRORS, KeyError) as e:
                print(f"[auto-blocklist] {h[:6]} is stuck part-way; couldn't look "
                      f"for another copy: {e}", file=sys.stderr)
                clock["crawl"] = CRAWL_LIMIT_S - LOOK_AGAIN_S
                return None
            if found:
                return h
            print(f"[auto-blocklist] {h[:6]} is stuck part-way, and there is no "
                  "other copy yet: keeping it")
            clock["crawl"], clock["mark"] = 0, clock["have"]
            return None
    return None


def condemn(rec, stuck):
    """Return a reason string if this record should go, else None.
    stuck: {hash: reason}."""
    if (rec.get("trackedDownloadStatus") == "warning"
            and message_matches_bad_signature(rec.get("statusMessages"))):
        return "bad-signature"
    return stuck.get(download_hash(rec))


def fetch_queue(name, base, path):
    """(base, key, records), or None when there is nothing to work with."""
    key = env_var(f"{name.upper()}_API_KEY")
    if not key:
        # Boxes provisioned before Sonarr existed have no SONARR_API_KEY.
        print(f"[auto-blocklist] {name.upper()}_API_KEY missing from .env; "
              f"skipping {name}")
        return None
    try:
        q = api(base, key, "GET", path)
    except NET_ERRORS as e:
        # OSError, not just urllib.error.URLError. urlopen only wraps failures
        # it hits while ESTABLISHING the connection; a reset part-way through
        # the RESPONSE surfaces raw from http.client as ConnectionResetError,
        # which is an OSError but not a URLError, so it escaped this handler
        # and the unit exited 1.
        #
        # That is a real state on this box: the *arrs share Gluetun's network
        # namespace, get recreated whenever the tunnel cycles or the
        # storage-attach unit re-links the stack, and are stopped for every
        # movie on a 2 GB box. systemd then reports the unit as failed until
        # the next run up to 15 minutes later — long enough for verify_box to
        # call an otherwise healthy box NOT SHIPPABLE.
        print(f"[auto-blocklist] {name.capitalize()} unreachable: {e}",
              file=sys.stderr)
        return None
    return base, key, (q.get("records") or []) if q else []


def radarr_pass(key, records, stuck):
    suspects = []
    for r in records:
        reason = condemn(r, stuck)
        if reason:
            suspects.append((r, reason))

    if not suspects:
        print(f"[auto-blocklist] radarr: {len(records)} queue items, "
              "0 condemned — nothing to do")
        return

    print(f"[auto-blocklist] radarr: {len(suspects)} item(s) to blocklist:")
    affected_movie_ids = set()
    for r, reason in suspects:
        rid = r["id"]
        title = (r.get("title") or "?")[:70]
        movie_id = r.get("movieId")
        print(f"  - id={rid}  movie_id={movie_id}  [{reason}]  title={title!r}")
        try:
            api(RADARR_BASE, key, "DELETE",
                f"/queue/{rid}?removeFromClient=true&blocklist=true"
                "&skipRedownload=true")
            print("    ✓ blocklisted + removed from qBit")
            if movie_id:
                affected_movie_ids.add(movie_id)
        except urllib.error.HTTPError as e:
            try:
                body = e.read().decode(errors="replace")[:120]
            except OSError:
                body = "<unreadable>"
            print(f"    ✗ delete failed: HTTP {e.code} {body}", file=sys.stderr)
        except NET_ERRORS as e:
            # Same netns-cycle class the GET guard documents — the service
            # went away mid-run. Bail out of the delete loop (every further
            # call would burn its full timeout too); already-deleted items
            # get their search below (each attempt individually guarded),
            # and the 4h missing sweep is the backstop for anything missed.
            print(f"    ✗ Radarr went away mid-run: {e}", file=sys.stderr)
            break

    # Re-trigger search for each affected movie. autoRedownloadFailed
    # handles FAILED items automatically; for blocklisted warning/stall
    # items we need an explicit kick.
    for mid in affected_movie_ids:
        print(f"[auto-blocklist] re-searching movie {mid}...")
        try:
            api(RADARR_BASE, key, "POST", "/command",
                {"name": "MoviesSearch", "movieIds": [mid]})
            print("  ✓ search triggered")
        except Exception as e:
            print(f"  ✗ search failed: {e}", file=sys.stderr)


def without_english(movie, now) -> bool:
    """An English film that just arrived with only other languages in it."""
    f = movie.get("movieFile") or {}
    tracks = str((f.get("mediaInfo") or {}).get("audioLanguages") or "").lower().split("/")
    if (movie.get("originalLanguage") or {}).get("name") != "English":
        return False
    if any(t in ENGLISH or t in UNNAMED for t in tracks):
        return False
    added = datetime.strptime(f["dateAdded"][:19], "%Y-%m-%dT%H:%M:%S")
    return now - added.replace(tzinfo=timezone.utc) < timedelta(days=LANGUAGE_WINDOW_DAYS)


def language_pass(key):
    try:
        wrong = [m for m in api(RADARR_BASE, key, "GET", "/movie") or []
                 if without_english(m, datetime.now(timezone.utc))]
        for m in wrong:
            history = api(RADARR_BASE, key, "GET",
                          f"/history/movie?movieId={m['id']}") or []
            came_from = next((h.get("downloadId") for h in history
                              if h.get("eventType") == "downloadFolderImported"), None)
            grab = next((h for h in history if h.get("eventType") == "grabbed"
                         and came_from and h.get("downloadId") == came_from), None)
            # Not Radarr's own download, or a copy somebody chose: theirs to keep.
            if not grab or (grab.get("data") or {}).get("releaseSource") == "InteractiveSearch":
                continue
            print(f"[auto-blocklist] radarr: {m['title']!r} arrived without English "
                  f"({m['movieFile']['mediaInfo']['audioLanguages']}); replacing it")
            # In this order: the search must not find the same copy again, and
            # nothing is deleted unless it has been turned away.
            api(RADARR_BASE, key, "POST", f"/history/failed/{grab['id']}")
            api(RADARR_BASE, key, "DELETE", f"/moviefile/{m['movieFile']['id']}")
            api(RADARR_BASE, key, "POST", "/command",
                {"name": "MoviesSearch", "movieIds": [m["id"]]})
    except (*NET_ERRORS, KeyError, TypeError) as e:
        print(f"[auto-blocklist] language check stopped: {e!r}", file=sys.stderr)


def sonarr_search_already_active(key, series_id, season) -> bool:
    """Cheap idempotence guard against a double-grab: skip firing a
    SeasonSearch when Sonarr already has an equivalent search in flight
    (the 4h MissingEpisodeSearch sweep, or a kiosk-triggered
    SeasonSearch). Best-effort — any error means 'not active'."""
    try:
        cmds = api(SONARR_BASE, key, "GET", "/command") or []
        for c in cmds:
            if c.get("status") not in ("queued", "started"):
                continue
            name = c.get("name")
            body = c.get("body") or {}
            if name == "MissingEpisodeSearch":
                return True
            if (name == "SeasonSearch"
                    and body.get("seriesId") == series_id
                    and body.get("seasonNumber") == season):
                return True
    except Exception:
        pass
    return False


def sonarr_pass(key, records, stuck):
    suspects = []
    for r in records:
        reason = condemn(r, stuck)
        if reason:
            suspects.append((r, reason))

    if not suspects:
        print(f"[auto-blocklist] sonarr: {len(records)} queue items, "
              "0 condemned — nothing to do")
        return

    # A season pack is one row PER EPISODE sharing a downloadId; deleting
    # any one row cancels the whole download (siblings then 404 by
    # design). Group and delete exactly once per download — but collect
    # the (series, season) of EVERY condemned row, so a pack spanning
    # multiple seasons re-searches all of them.
    by_download = {}
    for r, reason in suspects:
        key_id = str(r.get("downloadId") or f"row-{r['id']}")
        by_download.setdefault(key_id, []).append((r, reason))

    print(f"[auto-blocklist] sonarr: {len(suspects)} row(s) across "
          f"{len(by_download)} download(s) to blocklist:")
    affected_seasons = set()
    for dl_id, rows in by_download.items():
        r, reason = rows[0]
        rid = r["id"]
        title = (r.get("title") or "?")[:70]
        print(f"  - id={rid}  download={dl_id[:12]}  [{reason}]  "
              f"title={title!r}")
        try:
            api(SONARR_BASE, key, "DELETE",
                f"/queue/{rid}?removeFromClient=true&blocklist=true"
                "&skipRedownload=true")
            print("    ✓ blocklisted + removed from qBit")
            for rr, _ in rows:
                if rr.get("seriesId") and rr.get("seasonNumber") is not None:
                    affected_seasons.add((rr["seriesId"], rr["seasonNumber"]))
        except urllib.error.HTTPError as e:
            try:
                body = e.read().decode(errors="replace")[:120]
            except OSError:
                body = "<unreadable>"
            print(f"    ✗ delete failed: HTTP {e.code} {body}", file=sys.stderr)
        except NET_ERRORS as e:
            print(f"    ✗ Sonarr went away mid-run: {e}", file=sys.stderr)
            break

    for series_id, season in sorted(affected_seasons):
        if sonarr_search_already_active(key, series_id, season):
            print(f"[auto-blocklist] series {series_id} season {season}: "
                  "an equivalent search is already in flight — skipping")
            continue
        print(f"[auto-blocklist] re-searching series {series_id} "
              f"season {season}...")
        try:
            api(SONARR_BASE, key, "POST", "/command",
                {"name": "SeasonSearch", "seriesId": series_id,
                 "seasonNumber": season})
            print("  ✓ search triggered")
        except Exception as e:
            print(f"  ✗ search failed: {e}", file=sys.stderr)


def main() -> int:
    radarr = fetch_queue("radarr", RADARR_BASE,
                         "/queue?includeUnknownMovieItems=true&pageSize=200")
    sonarr = fetch_queue("sonarr", SONARR_BASE,
                         "/queue?includeUnknownSeriesItems=true&pageSize=200")
    queues = [q for q in (radarr, sonarr) if q]

    stuck = {}
    qbit = read_qbit()
    if qbit is not None:  # else the clocks wait, as saved
        clocks = load_clocks()
        dead, crawling = watch_stalls(
            clocks, qbit, qbit["connected"] and tunnel_healthy())
        stuck = {h: "nothing arrived" for h in dead}
        swap = look_for_swap(clocks, crawling, queues)
        if swap:
            stuck[swap] = "stuck part-way, and there is another copy"
        save_clocks(clocks)

    if radarr:
        radarr_pass(radarr[1], radarr[2], stuck)
        language_pass(radarr[1])
    if sonarr:
        sonarr_pass(sonarr[1], sonarr[2], stuck)
    return 0


if __name__ == "__main__":
    sys.exit(main())
