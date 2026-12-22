#!/bin/bash
# Import existing movies from the attached MOVIES drive into Radarr.
#
# Product flow: MDB units store movies on an external drive labeled
# MOVIES, mounted at /mnt/ssd (fstab: LABEL=MOVIES ... x-systemd.automount).
# When a drive with a pre-built library (/mnt/ssd/library/<Title (Year)>/)
# is attached to a box whose Radarr doesn't know those movies yet — fresh
# provision, replacement SD, swapped drive — this script registers each
# unmapped folder with Radarr so the kiosk's Library screen shows them.
#
# Idempotent: movies Radarr already tracks are skipped (matched by path).
# Unmatchable folders are reported and skipped, never fatal.
#
# Runs on the Pi. Requires the services stack up (Radarr on :7878).
set -euo pipefail

ENV_FILE="/opt/magic_dingus_box/services/.env"
# shellcheck disable=SC1090
source "${ENV_FILE}"

: "${RADARR_API_KEY:?RADARR_API_KEY missing from ${ENV_FILE}}"

python3 - "${RADARR_API_KEY}" <<'PYEOF'
import json, sys, time, urllib.error, urllib.parse, urllib.request
from http.client import IncompleteRead

api_key = sys.argv[1]
BASE = "http://localhost:7878/api/v3"

def http(method, path, body=None):
    headers = {"X-Api-Key": api_key, "Content-Type": "application/json"}
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=headers)
    with urllib.request.urlopen(req, timeout=60) as r:
        raw = r.read()
        return json.loads(raw) if raw else None

# Wait for the authenticated API itself. The ping endpoint can answer while
# the API is still restarting during a drive mount. Only retry this read.
deadline = time.monotonic() + 150
while True:
    try:
        roots = http("GET", "/rootfolder")
        break
    except urllib.error.HTTPError as error:
        if error.code not in (502, 503, 504):
            raise
    except (urllib.error.URLError, ConnectionError, TimeoutError, IncompleteRead):
        pass
    if time.monotonic() >= deadline:
        sys.exit("Radarr movie API did not become ready during drive import")
    time.sleep(5)
if not roots:
    print("no Radarr root folder configured — run setup_services.sh first")
    sys.exit(1)

profile_id = http("GET", "/qualityprofile")[0]["id"]

imported, skipped, unmatched = [], [], []
for root in roots:
    for folder in root.get("unmappedFolders", []):
        name, path = folder["name"], folder["path"]
        # NEVER adopt the TV subtree (or dot-dirs). Sonarr's root
        # (/data/library/tv) nests inside Radarr's movie root, and
        # Radarr's fuzzy lookup matched the folder literally named
        # "tv" to the movie "I Saw the TV Glow (2024)" — a phantom
        # library entry whose removal (with files, the kiosk's normal
        # Confirm-Remove) recursively deleted the ENTIRE TV library.
        # Observed live 2026-08-02: four strikes, ~31 GB of freshly
        # imported episodes destroyed. Audit-trail attributed
        # (ausearch key mdb-tv-sweeper). Skip it unconditionally.
        if name.lower() == "tv" or name.startswith("."):
            skipped.append(name)
            continue
        # "Title (Year)" -> lookup term. Radarr's lookup handles the
        # year suffix natively and ranks exact-year matches first.
        results = http("GET", "/movie/lookup?term=" + urllib.parse.quote(name))
        if not results:
            unmatched.append(name)
            continue
        movie = results[0]
        movie.update({
            "rootFolderPath": root["path"],
            "path": path,
            "monitored": True,
            "qualityProfileId": profile_id,
            "addOptions": {"searchForMovie": False, "monitor": "movieOnly"},
        })
        try:
            added = http("POST", "/movie", movie)
            imported.append(name)
            # Rescan so Radarr registers the existing file immediately.
            http("POST", "/command", {"name": "RescanMovie", "movieId": added["id"]})
            time.sleep(0.3)
        except urllib.error.HTTPError as e:
            # 400 with "already been added" == another path for skip.
            skipped.append(name)

existing = len(http("GET", "/movie"))
print(json.dumps({"imported": imported, "unmatched": unmatched,
                  "skipped": skipped, "total_in_radarr": existing}, indent=1))
PYEOF
