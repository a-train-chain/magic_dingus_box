"""The "Non-English title signals" Custom Format, on release names.

Radarr matches a name with the film's title, and anything else before the
year, cut out ("A.Movie.2023.1080p..."), so labels in front of the year are
invisible to it; the after-download check covers those.

The labels are ones live searches return (2026-12), the film names made up.
Radarr reads all of them as plain English, so only this pattern can turn the
bad ones away.
"""
import json
import re
import unittest
from pathlib import Path

DATA = Path(__file__).resolve().parent.parent / "data"

OTHER_LANGUAGE = [
    "Some.Long.Film.Title.2023.1080p.BluRay.x264.Dual",
    "Another.Film.2026.1080p.WEB-DL.x264.DUAL.5.1",
    "Some Long Film Title 2023 1080p WEBRip x264 Dual YG",
    "Some Film 2024 720p BluRay x264 DuaL-TURKO",
    "Some Film 2024 3xDUB WEB DLRip 720p x264 seleZen",
    "Some Long Film Title 2023 DUB x264 seleZen",
    "Some.Show.S02E05.1080p.WEB.H264.DUAL-GRP",
    # voice-over: one or two readers over the English track
    "Some Film 2024 D MVO AVO WEB DLRip 1080p seleZen",
    "Some.Film.2023.DVO.WEB-DLRip.1080p.x264",
    # already covered before
    "Some.Film.2023.1080p.BluRay.x264.Dual.Audio",
    "Some.Film.2023.MULTi.1080p.BluRay.x264",
    "Some.Film.2023.1080p.iTA.ENG.x264",
]
FINE = [
    "Some Long Film & Title (2023) 1080p BRRip 5.1 x264 -YTS",
    "Some.Film.2024.1080p.AMZN.WEB-DL.DDP5.1.Atmos.H.264-FLUX[TGx]",
    "An.Older.Film.1989.Remastered.1080p.BluRay.x264-RiPRG",
    "[moon] Some  Film 2024 1080p WEBRip x264 AC3 MultiSubs",
    "Some.Film.2023.1080p.WEB-DL.Dual.Subs.H264",
    # the word in the title itself, before the year or season
    "Dual.2022.1080p.BluRay.x264-GRP",
    "Dual (2022) 1080p WEBRip x264 -YTS",
    "Dual.Survival.S03E01.1080p.WEB.H264-GRP",
    "Dublin.Murders.S01E02.1080p.WEB.H264-GRP",
    "Some.Film.2023.1080p.BluRay.x264-DUBLiN",
]


def pattern(app):
    formats = json.loads((DATA / f"{app}_custom_formats.json").read_text())
    spec = next(f for f in formats if f["name"] == "Non-English title signals")["specifications"][0]
    return re.compile(next(f["value"] for f in spec["fields"] if f["name"] == "value"), re.IGNORECASE)


class LanguageRules(unittest.TestCase):
    def test_copies_in_another_language_are_turned_away(self):
        for app in ("radarr", "sonarr"):
            for title in OTHER_LANGUAGE:
                with self.subTest(app=app, title=title):
                    self.assertRegex(title, pattern(app))

    def test_english_copies_are_not(self):
        for app in ("radarr", "sonarr"):
            for title in FINE:
                with self.subTest(app=app, title=title):
                    self.assertNotRegex(title, pattern(app))


if __name__ == "__main__":
    unittest.main()
