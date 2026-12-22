"""TorrentDownload is for picking by hand only (owner decision, 2026-12-22).

Runs the real Python blocks of setup_services.sh and verify_services.sh
against a pretend Prowlarr/Radarr. The setting lives in a Prowlarr app profile:
its full sync overwrites whatever is set in Radarr or Sonarr.
"""
import contextlib
import io
import json
import sqlite3
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent.parent
FIXTURE = SCRIPTS / "data" / "prowlarr_indexers.json"


def block(script, marker):
    """The one <<'PYEOF' block of `script` that contains `marker`."""
    parts = (SCRIPTS / script).read_text().split("<<'PYEOF'")[1:]
    found = [b for b in (p.split("\n", 1)[1].split("\nPYEOF\n")[0] for p in parts)
             if marker in b]
    assert len(found) == 1, (marker, len(found))
    return found[0]


class Prowlarr:
    def __init__(self):
        self.profiles = [{"id": 1, "name": "Standard", "enableRss": True,
                          "enableAutomaticSearch": True,
                          "enableInteractiveSearch": True, "minimumSeeders": 10}]
        self.indexers, self.radarr, self.writes = [], [], []

    def urlopen(self, req, timeout=None):
        path = req.full_url.split("/api/")[1].split("/", 1)[1].split("?")[0]
        body = json.loads(req.data) if req.data else None
        rows = (self.radarr if ":7878" in req.full_url
                else self.profiles if path.startswith("appprofile") else self.indexers)
        if req.get_method() == "GET":
            answer = rows
        else:
            self.writes.append((req.get_method(), path, body))
            if req.get_method() == "POST":
                body = {**body, "id": 50 + len(rows)}
                rows.append(body)
            else:
                rows[:] = [body if r["id"] == body["id"] else r for r in rows]
            answer = body
        out = io.BytesIO(json.dumps(answer).encode())
        return contextlib.nullcontext(out)

    def run(self, src, *argv):
        out = io.StringIO()
        with mock.patch("urllib.request.urlopen", self.urlopen), \
                mock.patch.object(sys, "argv", ["-", *map(str, argv)]), \
                contextlib.redirect_stdout(out):
            try:
                exec(compile(src, "block", "exec"), {"__name__": "__main__"})
            except SystemExit as e:
                assert not e.code, e.code
        return json.loads(out.getvalue())

    def by_name(self, name):
        return next(i for i in self.indexers if i["name"] == name)


class ManualOnlySites(unittest.TestCase):
    def setUp(self):
        self.p = Prowlarr()
        self.setup_block = block("setup_services.sh", "desired_indexers")

    def profile_of(self, name):
        pid = self.p.by_name(name)["appProfileId"]
        return next(x for x in self.p.profiles if x["id"] == pid)

    def test_setup_makes_only_torrentdownload_manual(self):
        self.p.run(self.setup_block, FIXTURE, "key", "3")
        prof = self.profile_of("TorrentDownload")
        self.assertFalse(prof["enableRss"])
        self.assertFalse(prof["enableAutomaticSearch"])
        self.assertTrue(prof["enableInteractiveSearch"])
        self.assertEqual(prof["minimumSeeders"], 10)  # as the standard profile
        for i in self.p.indexers:
            if i["name"] != "TorrentDownload":
                self.assertEqual(i["appProfileId"], 1, i["name"])
            self.assertNotIn("app_profile", i)

    def test_setup_again_changes_nothing(self):
        self.p.run(self.setup_block, FIXTURE, "key", "3")
        self.p.writes.clear()
        s = self.p.run(self.setup_block, FIXTURE, "key", "3")
        self.assertEqual(self.p.writes, [])
        self.assertEqual((s["created"], s["updated"]), ([], []))

    def test_setup_moves_a_box_set_up_before(self):
        self.p.run(self.setup_block, FIXTURE, "key", "3")
        self.p.by_name("TorrentDownload")["appProfileId"] = 1
        s = self.p.run(self.setup_block, FIXTURE, "key", "3")
        self.assertEqual(s["updated"], ["TorrentDownload"])
        self.assertEqual(self.profile_of("TorrentDownload")["name"], "Manual only")

    def test_the_radarr_fallback_keeps_it_manual(self):
        # Writes sites Prowlarr couldn't sync straight into Radarr's database,
        # with every switch on. TorrentDownload, behind Cloudflare, is the
        # likeliest one to need it.
        self.p.run(self.setup_block, FIXTURE, "key", "3")
        for i in self.p.indexers:
            i["capabilities"] = {"categories": [{"name": "Movies"}]}
        with tempfile.TemporaryDirectory() as d:
            db = Path(d) / "radarr.db"
            con = sqlite3.connect(db)
            con.execute("CREATE TABLE Indexers (Id INTEGER PRIMARY KEY, Name, Implementation,"
                        " Settings, ConfigContract, EnableRss, EnableAutomaticSearch,"
                        " EnableInteractiveSearch, Priority, Tags, DownloadClientId)")
            con.commit()
            self.p.run(block("setup_services.sh", "INSERT INTO Indexers"), "pk", "rk", db)
            rows = {n: f for n, *f in con.execute(
                "SELECT Name, EnableRss, EnableAutomaticSearch, EnableInteractiveSearch"
                " FROM Indexers")}
            con.close()
        self.assertEqual(rows.pop("TorrentDownload (Prowlarr)"), [0, 0, 1])
        self.assertTrue(rows)
        self.assertEqual(set(map(tuple, rows.values())), {(1, 1, 1)})

    def test_health_check_accepts_both_and_still_catches_drift(self):
        src = block("verify_services.sh", 'expected = ["LimeTorrents"')

        def verdict(auto, manual=()):
            rows = [{"name": f"{n} (Prowlarr)", "enableAutomaticSearch": n in auto}
                    for n in (*auto, *manual)]
            out = io.StringIO()
            with mock.patch.object(sys, "argv", ["-", json.dumps(rows)]), \
                    contextlib.redirect_stdout(out):
                exec(compile(src, "block", "exec"), {})
            return out.getvalue().strip()
        four = ("LimeTorrents", "The Pirate Bay", "YTS", "Knaben")
        self.assertEqual(verdict(four, ("TorrentDownload",)), "OK")
        # A box set up earlier has it on automatic; an update doesn't re-run
        # setup, and that box isn't broken.
        self.assertEqual(verdict((*four, "TorrentDownload")), "OK")
        self.assertIn("missing=YTS", verdict(four[:2] + four[3:], ("YTS",)))
        self.assertIn("extra=Other", verdict((*four, "Other")))

    def test_a_resting_manual_site_is_not_a_fault(self):
        # A site that fails gets a cooldown of up to 24 h. That matters only
        # for sites the box picks from.
        src = (SCRIPTS / "verify_services.sh").read_text()
        query = src.split("check_no_active_cooldowns() {")[1].split("cur.execute('")[1]
        query = query.split("')")[0]
        con = sqlite3.connect(":memory:")
        con.executescript("""
            CREATE TABLE Indexers (Id INTEGER, Name, EnableAutomaticSearch);
            CREATE TABLE IndexerStatus (ProviderId INTEGER, DisabledTill);
            INSERT INTO Indexers VALUES (1, 'Knaben', 1), (4, 'TorrentDownload', 0);
            INSERT INTO IndexerStatus VALUES (1, NULL), (4, '2026-12-22 08:36:09Z');""")
        self.assertEqual(con.execute(query).fetchone()[0], 0)
        con.execute("UPDATE IndexerStatus SET DisabledTill = 'x' WHERE ProviderId = 1")
        self.assertEqual(con.execute(query).fetchone()[0], 1)


if __name__ == "__main__":
    unittest.main()
