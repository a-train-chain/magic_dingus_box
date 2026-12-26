"""auto_blocklist_stuck_warnings.py: which downloads get swapped, and when.

A simulated box: the timer's real main() runs every 15 minutes against fake
Radarr/Sonarr/qBittorrent answers, so the tests read as "how long until".
"""
import contextlib
import importlib.util
import io
import json
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

SCRIPT = Path(__file__).resolve().parent.parent / "auto_blocklist_stuck_warnings.py"
_spec = importlib.util.spec_from_file_location("auto_blocklist", SCRIPT)
ab = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ab)

GB = 10**9
RUNNING = {"stalledDL", "metaDL", "forcedMetaDL", "downloading", "forcedDL"}
QUEUE_BLOCK = "Release in queue already meets cutoff: Bluray-1080p"


class Box:
    def __init__(self, state_dir):
        self.state_file = Path(state_dir) / "stall_watch.json"
        self.torrents = {}
        self.radarr_rows, self.sonarr_rows = [], []
        self.releases = []
        self.sites = [{"id": 1, "enableAutomaticSearch": True},
                      {"id": 4, "enableAutomaticSearch": False}]
        self.release_error = None
        self.online = True
        self.qbit_up = True
        self.radarr_up = True
        self.calls = []
        self.movies, self.history = [], {}
        self.history_error = None

    def arrived(self, audio, movie=89, original="English", days_ago=0, how="Search"):
        """A film Radarr downloaded and put in the library."""
        when = datetime.now(timezone.utc) - timedelta(days=days_ago)
        self.movies.append({"id": movie, "title": "Arrived Film",
                            "originalLanguage": {"id": 1, "name": original},
                            "movieFile": {"id": movie + 1000,
                                          "dateAdded": when.strftime("%Y-%m-%dT%H:%M:%SZ"),
                                          "mediaInfo": {"audioLanguages": audio}}})
        self.history[movie] = [
            {"id": 7, "eventType": "downloadFolderImported", "downloadId": "FF", "data": {}},
            {"id": 6, "eventType": "grabbed", "downloadId": "FF",
             "sourceTitle": "Arrived.Film.1080p", "data": {"releaseSource": how}},
            {"id": 5, "eventType": "grabbed", "downloadId": "EE", "data": {"releaseSource": "Search"}}]

    def film(self, h, state="stalledDL", have=0, size=2 * GB, movie=61, title="Stuck.Film"):
        self.torrents[h] = {"hash": h, "state": state, "completed": have,
                            "size": size, "time_active": 0, "added_on": 1000}
        self.radarr_rows.append({"id": len(self.radarr_rows) + 1, "movieId": movie,
                                 "title": title, "downloadId": h.upper(),
                                 "trackedDownloadStatus": "ok", "statusMessages": []})

    def api(self, base, key, method, path, body=None, timeout=20):
        app = "radarr" if base == ab.RADARR_BASE else "sonarr"
        if app == "radarr" and not self.radarr_up:
            raise ConnectionResetError("reset")
        rows = self.radarr_rows if app == "radarr" else self.sonarr_rows
        if method == "GET" and path.startswith("/queue?"):
            return {"records": [dict(r) for r in rows]}
        if path == "/indexer":
            return self.sites
        if path == "/movie":
            return self.movies if app == "radarr" else []
        if path.startswith("/history/movie?"):
            return self.history[int(path.split("movieId=")[1].split("&")[0])]
        self.calls.append((app, method, path, body))
        if path.startswith("/history/failed/") and self.history_error:
            raise self.history_error
        if path.startswith("/moviefile/"):
            return None
        if path.startswith("/release?"):
            if self.release_error:
                raise self.release_error
            return self.releases
        if method == "DELETE":
            rid = int(path.split("/")[2].split("?")[0])
            gone = next(r["downloadId"] for r in rows if r["id"] == rid)
            rows[:] = [r for r in rows if r["downloadId"] != gone]
            self.torrents.pop(gone.lower(), None)
        return [] if method == "GET" else None

    def read_qbit(self):
        if not self.qbit_up:
            return None
        return {"torrents": {h: dict(t) for h, t in self.torrents.items()},
                "connected": True}

    def run(self, minutes, gain=0, step=15):
        """Let `minutes` pass, the timer firing every `step`; each torrent that
        is running gains `gain` bytes a step. Returns minutes until a swap."""
        for done in range(step, minutes + 1, step):
            for t in self.torrents.values():
                if t["state"] in RUNNING:
                    t["time_active"] += step * 60
                    t["completed"] += gain
            before = len(self.deletes())
            out = io.StringIO()
            with mock.patch.multiple(ab, api=self.api, read_qbit=self.read_qbit,
                                     tunnel_healthy=lambda: self.online,
                                     env_var=lambda name: "k",
                                     STALL_STATE_FILE=self.state_file), \
                    contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                self.exit_code = ab.main()
            self.output = out.getvalue()
            if len(self.deletes()) > before:
                return done
        return None

    def deletes(self):
        return [c for c in self.calls if c[1] == "DELETE"]

    def looks(self):
        return [c for c in self.calls if c[2].startswith("/release?")]

    def searches(self):
        return [c[3] for c in self.calls if c[1] == "POST"]


class StuckDownloads(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.box = Box(d.name)

    def another_copy(self, **over):
        r = {"title": "Another.Copy.1080p", "rejected": True, "rejections": [QUEUE_BLOCK]}
        r.update(over)
        self.box.releases = [r]

    # ---- nothing arrived
    def test_nothing_arrives_is_swapped_within_the_hour(self):
        self.box.film("aa")
        took = self.box.run(180)
        self.assertGreaterEqual(took, 45)
        self.assertLessEqual(took, 60)
        path = self.box.deletes()[0][2]
        for flag in ("removeFromClient=true", "blocklist=true", "skipRedownload=true"):
            self.assertIn(flag, path)
        self.assertEqual(self.box.searches(), [{"name": "MoviesSearch", "movieIds": [61]}])
        self.assertEqual(self.box.looks(), [])  # nothing to lose: no need to look first

    def test_a_link_that_never_starts_is_swapped_too(self):
        # A magnet nobody shares never gets its file list: qBit says metaDL and
        # Radarr "queued" with no warning, so the old message match missed it.
        self.box.film("aa", state="metaDL", size=0)
        self.assertLessEqual(self.box.run(180), 60)

    def test_a_download_waiting_its_turn_is_not_stuck(self):
        self.box.film("aa", state="queuedDL")
        self.assertIsNone(self.box.run(24 * 60))

    # ---- stuck part-way
    def test_stuck_part_way_is_swapped_when_another_copy_exists(self):
        self.box.film("aa", have=int(0.27 * 2 * GB))
        self.another_copy()
        took = self.box.run(24 * 60)
        self.assertGreaterEqual(took, 180)
        self.assertLessEqual(took, 210)
        self.assertEqual(self.box.looks()[0][2], "/release?movieId=61")

    def test_stuck_part_way_is_kept_when_there_is_nothing_better(self):
        self.box.film("aa", have=int(0.9 * 2 * GB))
        self.assertIsNone(self.box.run(12 * 60))
        # Each look asks every download site: every 3 h, not every 15 min.
        self.assertLessEqual(len(self.box.looks()), 4)
        self.assertGreaterEqual(len(self.box.looks()), 3)

    def test_what_counts_as_another_copy(self):
        keep = [
            dict(title="stuck film"),                       # the same upload elsewhere
            dict(rejections=[QUEUE_BLOCK, "Not enough seeders: 2. Minimum seeders: 10"]),
            dict(rejections=["Release is blocklisted"]),
            dict(rejections=[]),                            # rejected, no reason given
        ]
        for over in keep:
            with self.subTest(over):
                self.another_copy(**over)
                self.assertFalse(ab.has_alternative(self.box.releases, "Stuck.Film"))
        for over in (dict(), dict(rejected=False, rejections=[])):
            with self.subTest(over):
                self.another_copy(**over)
                self.assertTrue(ab.has_alternative(self.box.releases, "Stuck.Film"))
        self.assertFalse(ab.has_alternative([1, None], "Stuck.Film"))
        self.assertFalse(ab.has_alternative(None, "Stuck.Film"))

    def test_a_crawl_is_stuck(self):
        # 2026-11-03: one film sat for 38 hours, 150 runs of this timer, each
        # of which saw a few new bytes or more than 2% and passed it over.
        for have in (0, int(0.4 * 2 * GB)):
            with self.subTest(have=have):
                self.setUp()
                self.box.film("aa", state="downloading", have=have)
                self.another_copy()
                self.assertLessEqual(self.box.run(24 * 60, gain=200_000), 225)

    def test_a_big_slow_download_is_left_alone(self):
        # 60 GB at 200 KB/s takes days, and gets there.
        self.box.film("aa", state="downloading", size=60 * GB)
        self.another_copy()
        self.assertIsNone(self.box.run(24 * 60, gain=200_000 * 900))
        self.assertEqual(self.box.looks(), [])

    def test_progress_starts_the_clock_again(self):
        self.box.film("aa", have=int(0.5 * 2 * GB))
        self.another_copy()
        self.assertIsNone(self.box.run(165))
        self.box.torrents["aa"]["completed"] += int(0.05 * 2 * GB)
        self.assertIsNone(self.box.run(165))

    def test_one_look_per_run(self):
        # A look takes up to two minutes and the unit is killed after five.
        for h in ("aa", "bb", "cc"):
            self.box.film(h, have=GB, movie=ord(h[0]))
        self.box.run(180)
        self.box.calls.clear()
        self.box.run(15)
        self.assertEqual(len(self.box.looks()), 1)
        self.box.run(30)
        self.assertEqual(len(self.box.looks()), 3)
        self.assertEqual(len({c[2] for c in self.box.looks()}), 3)

    def test_a_failed_look_is_not_repeated_every_run(self):
        self.box.film("aa", have=GB)
        self.box.release_error = TimeoutError("timed out")
        self.assertIsNone(self.box.run(6 * 60))
        self.assertLessEqual(len(self.box.looks()), 4)
        self.assertGreaterEqual(len(self.box.looks()), 2)
        self.assertEqual(self.box.exit_code, 0)

    # ---- time that doesn't count
    def test_paused_for_a_film_does_not_count(self):
        self.box.film("aa")
        self.assertIsNone(self.box.run(30))
        self.box.torrents["aa"]["state"] = "stoppedDL"
        self.assertIsNone(self.box.run(14 * 60))
        self.box.torrents["aa"]["state"] = "stalledDL"
        self.assertLessEqual(self.box.run(60), 45)

    def test_vpn_down_does_not_count(self):
        self.box.film("aa")
        self.another_copy()
        self.box.online = False
        self.assertIsNone(self.box.run(12 * 60))
        self.box.online = True
        self.assertGreaterEqual(self.box.run(120), 45)

    def test_a_box_switched_off_every_night_still_gets_there(self):
        # The clocks survive a restart: they used to live in /tmp.
        self.box.film("aa", have=GB)
        self.another_copy()
        self.assertIsNone(self.box.run(120))
        self.assertNotIn("/tmp/", str(ab.STALL_STATE_FILE))
        self.assertLessEqual(self.box.run(120), 90)

    def test_a_clock_that_went_backwards(self):
        # A killed qBittorrent forgets up to an hour of running time.
        self.box.film("aa")
        self.box.torrents["aa"]["time_active"] = 7200
        self.assertIsNone(self.box.run(30))
        self.box.torrents["aa"]["time_active"] = 0
        self.assertLessEqual(self.box.run(90), 45)

    # ---- the rest still works
    def test_qbit_not_answering_leaves_stalls_but_not_scams(self):
        self.box.film("aa")
        self.box.film("bb", movie=62)
        self.box.radarr_rows[1].update(
            trackedDownloadStatus="warning",
            statusMessages=[{"title": "x", "messages": ["Found file with .exe extension"]}])
        self.box.qbit_up = False
        self.assertEqual(self.box.run(15), 15)
        self.assertEqual(self.box.searches(), [{"name": "MoviesSearch", "movieIds": [62]}])
        self.assertIsNone(self.box.run(120))

    def test_radarr_away_during_a_film(self):
        self.box.film("aa")
        self.box.radarr_up = False
        self.assertIsNone(self.box.run(60))
        self.assertEqual(self.box.exit_code, 0)

    def test_same_film_added_again_gets_its_full_time(self):
        # Hours stuck part-way with nothing better, then removed and picked
        # again: same hash, and it was deleted on the next run.
        self.box.film("aa", have=GB)
        self.assertIsNone(self.box.run(12 * 60))
        self.box.torrents["aa"].update(completed=0, time_active=0, added_on=2000)
        self.assertGreaterEqual(self.box.run(120), 45)

    def test_lost_files_get_their_full_time(self):
        self.box.film("aa", have=GB)
        self.assertIsNone(self.box.run(12 * 60))
        self.box.torrents["aa"]["completed"] = 0  # a re-check found nothing
        self.assertGreaterEqual(self.box.run(120), 45)

    def test_a_few_bytes_lost_at_a_restart_change_nothing(self):
        self.box.film("aa", have=GB)
        self.another_copy()
        self.assertIsNone(self.box.run(150))
        self.box.torrents["aa"]["completed"] -= 4 * 2**20
        self.assertLessEqual(self.box.run(60), 45)

    def test_a_copy_only_on_a_pick_by_hand_site_is_no_replacement(self):
        # The search that follows a swap would never pick it.
        self.box.film("aa", have=GB)
        self.another_copy(indexerId=4)
        self.assertIsNone(self.box.run(6 * 60))
        self.another_copy(indexerId=1)
        self.assertLessEqual(self.box.run(6 * 60), 195)

    def test_season_pack_is_not_dropped_for_one_episode(self):
        self.pack()
        self.another_copy(fullSeason=False)
        self.assertIsNone(self.box.run(12 * 60))
        self.another_copy()  # Sonarr didn't say: don't assume
        self.assertIsNone(self.box.run(12 * 60))

    def test_season_pack_is_one_download(self):
        self.pack()
        self.another_copy(fullSeason=True)
        self.assertLessEqual(self.box.run(24 * 60), 210)
        self.assertEqual(self.box.looks()[0][2], "/release?seriesId=7&seasonNumber=3")
        self.assertEqual(len(self.box.deletes()), 1)
        self.assertEqual(self.box.searches(),
                         [{"name": "SeasonSearch", "seriesId": 7, "seasonNumber": 3}])

    def pack(self):
        self.box.film("aa", have=16 * GB, size=20 * GB)
        self.box.radarr_rows.clear()
        self.box.sonarr_rows = [
            {"id": i, "seriesId": 7, "seasonNumber": 3, "episodeId": 100 + i,
             "title": "Show.S03.1080p", "downloadId": "AA",
             "trackedDownloadStatus": "ok", "statusMessages": []} for i in range(1, 11)]

    def test_single_episode_looks_for_that_episode(self):
        self.box.film("aa", have=GB)
        self.box.radarr_rows.clear()
        self.box.sonarr_rows = [{"id": 1, "seriesId": 7, "seasonNumber": 3, "episodeId": 104,
                                 "title": "Show.S03E04", "downloadId": "AA",
                                 "trackedDownloadStatus": "ok", "statusMessages": []}]
        self.box.run(195)
        self.assertEqual(self.box.looks()[0][2], "/release?episodeId=104")

    def test_state_file_names_nothing_and_goes_away(self):
        self.box.film("aa", title="A.Very.Private.Title")
        self.box.run(15)
        self.assertNotIn("Private", self.box.state_file.read_text())
        self.assertEqual(list(json.loads(self.box.state_file.read_text())), ["aa"])
        self.box.torrents.clear()
        self.box.radarr_rows.clear()
        self.box.run(15)
        self.assertFalse(self.box.state_file.exists())

    def test_a_damaged_state_file_starts_over(self):
        for junk in ("{", "[]", '{"aa": 5}', '{"aa": {"active": "x"}}'):
            with self.subTest(junk):
                self.setUp()
                self.box.state_file.write_text(junk)
                self.box.film("aa")
                self.assertGreaterEqual(self.box.run(120), 45)

    def test_the_log_says_what_is_being_watched(self):
        self.box.film("aabbccddee", have=GB)
        self.box.run(60)
        self.assertRegex(self.box.output, r"watching aabbcc.*50%.*45 min")


class WrongLanguage(unittest.TestCase):
    """A film that arrived with no English in it, whatever its name said."""

    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.box = Box(d.name)

    def did(self):
        self.box.run(15)
        self.assertEqual(self.box.exit_code, 0)
        return [(m, p) for _, m, p, _ in self.box.calls]

    def test_a_film_with_no_english_is_replaced(self):
        for audio in ("spa", "spa/fre"):
            with self.subTest(audio):
                self.setUp()
                self.box.arrived(audio)
                # Turned away first: the search must not find it again.
                self.assertEqual(self.did(), [("POST", "/history/failed/6"),
                                              ("DELETE", "/moviefile/1089"),
                                              ("POST", "/command")])
                self.assertEqual(self.box.searches()[-1],
                                 {"name": "MoviesSearch", "movieIds": [89]})

    def test_a_film_that_has_english_or_might_is_kept(self):
        # "spa/eng": the player picks the English track.
        for audio in ("eng", "spa/eng", "und", "", None, "und/spa"):
            with self.subTest(audio):
                self.setUp()
                self.box.arrived(audio)
                self.assertEqual(self.did(), [])

    def test_a_foreign_film_is_kept(self):
        self.box.arrived("kor", original="Korean")
        self.assertEqual(self.did(), [])

    def test_only_what_just_arrived(self):
        self.box.arrived("spa", days_ago=5)
        self.assertEqual(self.did(), [])

    def test_a_copy_picked_by_hand_is_kept(self):
        self.box.arrived("spa", how="InteractiveSearch")
        self.assertEqual(self.did(), [])

    def test_a_file_radarr_did_not_download_is_kept(self):
        self.box.arrived("spa")
        self.box.history[89] = []
        self.assertEqual(self.did(), [])

    def test_nothing_is_deleted_if_the_copy_cannot_be_turned_away(self):
        self.box.arrived("spa")
        self.box.history_error = ConnectionResetError("reset")
        self.assertEqual(self.did(), [("POST", "/history/failed/6")])


if __name__ == "__main__":
    unittest.main()
