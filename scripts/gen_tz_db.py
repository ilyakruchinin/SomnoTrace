#!/usr/bin/env python3
# SomnoTrace - Build-time timezone database fetcher
# Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
#
# This file is part of SomnoTrace.
#
# SomnoTrace is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation, either version 3 of the License, or (at your option) any later
# version.
#
# SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
# WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
# A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with
# this program. If not, see <https://www.gnu.org/licenses/>.
#
# ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
# attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
# (https://github.com/ilyakruchinin)." See the NOTICE file for details.
"""Build main/zones.json, the IANA-to-POSIX-TZ table embedded in the firmware.

The zone names come from nayarsystems/posix_tz_db (MIT License), so the list
the web UI offers stays the same.  That table is not kept current (issue
#384), so each rule is then replaced by the POSIX footer of the zone's TZif
file in the newest tzdata among:

  1. the current `tzdata` release on PyPI, checked against its SHA-256,
  2. the `tzdata` Python package, when it is installed,
  3. /usr/share/zoneinfo.

The build container's own copy is as old as its image: espressif/idf:v5.5.1
has 2025b, which predates the rule changes of 2026.  $TZDATA_DIR names a
directory to use instead of all three.

The script prints the tzdata version it used and every rule it replaced.  It
warns when the PyPI copy cannot be had, and with no tzdata at all it writes
the downloaded rules as they are, with a warning.
When the download fails and main/zones.json exists, that file is refreshed in
the same way; without it the build fails.

Source: https://github.com/nayarsystems/posix_tz_db (MIT License)
"""

import hashlib
import io
import json
import os
import re
import sys
import tempfile
import urllib.request
import zipfile

URL = "https://raw.githubusercontent.com/nayarsystems/posix_tz_db/master/zones.json"
PYPI = "https://pypi.org/pypi/tzdata/json"
OUTPUT = os.path.join(os.path.dirname(__file__), "..", "main", "zones.json")


def tzif_footer(path):
    """The POSIX TZ string at the end of a TZif v2+ file, or None."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return None
    if not data.startswith(b"TZif") or data[4:5] not in (b"2", b"3", b"4"):
        return None
    if not data.endswith(b"\n"):
        return None
    body = data[:-1]
    cut = body.rfind(b"\n")
    if cut < 0:
        return None
    rule = body[cut + 1:]
    try:
        rule = rule.decode("ascii")
    except UnicodeDecodeError:
        return None
    if not rule or not rule.isprintable() or '"' in rule or "\\" in rule:
        return None
    return rule


def _version_of(root):
    zi = os.path.join(root, "tzdata.zi")
    try:
        with open(zi, encoding="ascii", errors="replace") as f:
            first = f.readline().strip()
    except OSError:
        return None
    return first.split()[-1] if first.startswith("# version") else None


def fetch_bytes(url):
    with urllib.request.urlopen(url, timeout=60) as r:
        return r.read()


def unpack_pypi_tzdata(dest, fetcher=fetch_bytes):
    """Unpack the zoneinfo of PyPI's current tzdata wheel under `dest`.

    Returns (directory, version).  Raises when it cannot be had or verified.
    """
    meta = json.loads(fetcher(PYPI))
    wheel = next(u for u in meta["urls"] if u["packagetype"] == "bdist_wheel")
    if not wheel["url"].startswith("https://"):
        raise ValueError("the wheel URL is not https")
    data = fetcher(wheel["url"])
    if hashlib.sha256(data).hexdigest() != wheel["digests"]["sha256"]:
        raise ValueError("the wheel does not match its SHA-256")
    with zipfile.ZipFile(io.BytesIO(data)) as z:
        z.extractall(dest, [n for n in z.namelist() if n.startswith("tzdata/zoneinfo/")])
    root = os.path.join(dest, "tzdata", "zoneinfo")
    version = _version_of(root)
    if not version:
        raise ValueError("the wheel holds no tzdata.zi version")
    return root, version


def newest(found):
    """The (directory, version) with the latest IANA version, or (None, None).

    An unreadable version sorts last; on a tie the first one wins.
    """
    best = (None, None)
    for root, version in found:
        if root is None:
            continue
        key = version if re.fullmatch(r"\d{4}[a-z]+", version or "") else ""
        if best[0] is None or key > best[2]:
            best = (root, version, key)
    return best[:2]


def find_zoneinfo():
    """(directory, version) of each tzdata on this machine."""
    found = []
    try:
        import importlib.resources
        import tzdata  # type: ignore

        root = str(importlib.resources.files("tzdata") / "zoneinfo")
        if os.path.isdir(root):
            found.append((root, getattr(tzdata, "IANA_VERSION", None) or "unknown"))
    except Exception:
        pass
    root = "/usr/share/zoneinfo"
    if os.path.isdir(root) and _version_of(root):
        found.append((root, _version_of(root)))
    return found


def choose_zoneinfo(tmp, fetcher=fetch_bytes):
    """(directory, version) of the tzdata to build from, or (None, None)."""
    env = os.environ.get("TZDATA_DIR")
    if env:
        return (env, _version_of(env) or "unknown") if os.path.isdir(env) else (None, None)
    found = []
    try:
        found.append(unpack_pypi_tzdata(tmp, fetcher))
    except Exception as e:
        print(f"gen_tz_db: WARNING: no current tzdata from PyPI ({e}); "
              "using this machine's copy, which may be out of date", file=sys.stderr)
    return newest(found + find_zoneinfo())


def refresh_rules(zones, root):
    """Replace each rule that the tzdata at `root` states differently.

    Returns the replaced names.  A name with no usable TZif file keeps its rule.
    """
    replaced = []
    for name in zones:
        if name.startswith("/") or ".." in name.split("/"):
            continue
        rule = tzif_footer(os.path.join(root, *name.split("/")))
        if rule is not None and rule != zones[name]:
            zones[name] = rule
            replaced.append(name)
    return replaced


def load_table(text):
    zones = json.loads(text)
    if not isinstance(zones, dict) or not zones:
        raise ValueError("not a non-empty JSON object")
    if not all(isinstance(k, str) and isinstance(v, str) for k, v in zones.items()):
        raise ValueError("a name or rule is not a string")
    return zones


def fetch(url):
    with urllib.request.urlopen(url, timeout=60) as r:
        return r.read().decode("utf-8")


def main(out=None, url=URL, fetcher=fetch, tz_fetcher=fetch_bytes):
    out = os.path.normpath(out or OUTPUT)
    try:
        zones = load_table(fetcher(url))
        print(f"gen_tz_db: downloaded {len(zones)} zones from {url}")
    except Exception as e:
        if not os.path.exists(out):
            print(f"gen_tz_db: FAILED to download: {e}", file=sys.stderr)
            print("gen_tz_db: Run manually: python3 scripts/gen_tz_db.py", file=sys.stderr)
            return 1
        print(f"gen_tz_db: download failed ({e}); refreshing the existing {out}")
        try:
            with open(out, encoding="utf-8") as f:
                zones = load_table(f.read())
        except Exception as e2:
            print(f"gen_tz_db: FAILED: the existing {out} is unusable: {e2}", file=sys.stderr)
            return 1

    with tempfile.TemporaryDirectory() as unpacked:
        root, version = choose_zoneinfo(unpacked, tz_fetcher)
        if root:
            replaced = refresh_rules(zones, root)
            print(f"gen_tz_db: tzdata {version} at {root}: {len(replaced)} rule(s) replaced")
            for name in replaced:
                print(f"gen_tz_db:   {name} -> {zones[name]}")
        else:
            print("gen_tz_db: WARNING: no tzdata found (pip install tzdata); "
                  "the rules are written as downloaded and may be out of date", file=sys.stderr)

    tmp = out + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(zones, f, indent=2)
        f.write("\n")
    os.replace(tmp, out)
    print(f"gen_tz_db: saved to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
