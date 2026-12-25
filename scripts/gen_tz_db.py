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
file in a local tzdata, when one is found:

  1. the directory in $TZDATA_DIR,
  2. the `tzdata` Python package (pip install tzdata),
  3. /usr/share/zoneinfo.

The script prints the tzdata version it used and every rule it replaced.  With
no tzdata found, the downloaded rules are written as they are, with a warning.
When the download fails and main/zones.json exists, that file is refreshed in
the same way; without it the build fails.

Source: https://github.com/nayarsystems/posix_tz_db (MIT License)
"""

import json
import os
import sys
import urllib.request

URL = "https://raw.githubusercontent.com/nayarsystems/posix_tz_db/master/zones.json"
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


def find_zoneinfo():
    """(directory, version) of the first tzdata found, or (None, None)."""
    env = os.environ.get("TZDATA_DIR")
    if env:
        return (env, _version_of(env) or "unknown") if os.path.isdir(env) else (None, None)
    try:
        import importlib.resources
        import tzdata  # type: ignore

        root = str(importlib.resources.files("tzdata") / "zoneinfo")
        if os.path.isdir(root):
            return root, getattr(tzdata, "IANA_VERSION", None) or "unknown"
    except Exception:
        pass
    root = "/usr/share/zoneinfo"
    if os.path.isdir(root) and _version_of(root):
        return root, _version_of(root)
    return None, None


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


def main(out=None, url=URL, fetcher=fetch):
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

    root, version = find_zoneinfo()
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
