"""Exercise the mount-triggered importer with a Radarr API still starting."""
import contextlib
import io
import pathlib
import sys
import unittest
import urllib.error
from unittest.mock import patch


script = (pathlib.Path(__file__).resolve().parents[1] / "import_library_movies.sh").read_text()
program = script.split("<<'PYEOF'\n", 1)[1].split("\nPYEOF", 1)[0]


class ImportStartupTest(unittest.TestCase):
    def run_import(self, responses):
        with patch.object(sys, "argv", ["import", "fixture-key"]), \
             patch("urllib.request.urlopen", side_effect=responses) as http, \
             patch("time.sleep") as sleep, contextlib.redirect_stdout(io.StringIO()):
            exec(compile(program, "import_library_movies.sh", "exec"), {})
        return [call.args[0].selector for call in http.call_args_list], sleep.call_count

    def test_reset_then_ready(self):
        paths, waits = self.run_import([
            ConnectionResetError(), io.BytesIO(b'[{"unmappedFolders":[]}]'),
            io.BytesIO(b'[{"id":1}]'), io.BytesIO(b'[]'),
        ])
        self.assertEqual(paths, ["/api/v3/rootfolder"] * 2 + ["/api/v3/qualityprofile", "/api/v3/movie"])
        self.assertEqual(waits, 1)

    def test_invalid_key_fails_immediately(self):
        with self.assertRaises(urllib.error.HTTPError):
            self.run_import([urllib.error.HTTPError("", 401, "unauthorized", {}, None)])
