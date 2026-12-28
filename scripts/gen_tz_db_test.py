#!/usr/bin/env python3
# SomnoTrace - host tests for scripts/gen_tz_db.py (issue #384)
# Copyright (C) 2026 Plantucha <https://github.com/Plantucha>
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
"""No network: the download is a stub and tzdata is a temporary tree of
synthetic TZif files.  The last line is the summary that run_host_tests.sh
prints."""

import contextlib
import hashlib
import io
import json
import os
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_tz_db as g  # noqa: E402

failures = 0
checks = 0


def check(cond, msg):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print(f"  FAIL {msg}")


def tzif(rule, version=b"2"):
    # Header magic and version, a body that holds a newline byte of its own,
    # then the footer "\n<rule>\n" that every TZif v2+ file ends with.
    return b"TZif" + version + b"\x00" * 15 + b"\x0a\x01\x02" + b"\n" + rule + b"\n"


def make_tree(root, files):
    for name, data in files.items():
        path = os.path.join(root, *name.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    with open(os.path.join(root, "tzdata.zi"), "w") as f:
        f.write("# version 2099z\n")


STALE = {
    "America/Vancouver": "PST8PDT,M3.2.0,M11.1.0",
    "Europe/London": "GMT0BST,M3.5.0/1,M10.5.0",
    "Europe/Kiev": "EET-2EEST,M3.5.0/3,M10.5.0/4",
    "Asia/Kolkata": "IST-5:30",
}


def no_pypi(url):
    raise OSError("no network")


def pypi(files, version="2099z", sha=None):
    """A stub PyPI that serves one tzdata wheel."""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        for name, data in files.items():
            z.writestr("tzdata/zoneinfo/" + name, data)
        if version:
            z.writestr("tzdata/zoneinfo/tzdata.zi", f"# version {version}\n")
        z.writestr("tzdata/__init__.py", "raise SystemExit('never run')\n")
    wheel = buf.getvalue()
    url = "https://files.example/tzdata.whl"
    meta = {"urls": [
        {"packagetype": "sdist", "url": "https://files.example/x.tar.gz", "digests": {"sha256": "0"}},
        {"packagetype": "bdist_wheel", "url": url,
         "digests": {"sha256": sha or hashlib.sha256(wheel).hexdigest()}}]}
    return lambda u: json.dumps(meta).encode() if u == g.PYPI else {url: wheel}[u]


def run_main(tmp, fetcher, tz_fetcher=no_pypi):
    out = os.path.join(tmp, "zones.json")
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(buf):
        rc = g.main(out=out, fetcher=fetcher, tz_fetcher=tz_fetcher)
    return rc, out, buf.getvalue()


def test_footer():
    with tempfile.TemporaryDirectory() as tmp:
        make_tree(tmp, {
            "A/v2": tzif(b"MST7"),
            "A/v3": tzif(b"<+0545>-5:45", b"3"),
            "A/v1": tzif(b"MST7", b"\x00"),
            "A/empty": tzif(b""),
            "A/quote": tzif(b'MST"7'),
            "A/notz": b"MST7\n",
        })
        check(g.tzif_footer(os.path.join(tmp, "A/v2")) == "MST7", "v2 footer read")
        check(g.tzif_footer(os.path.join(tmp, "A/v3")) == "<+0545>-5:45", "v3 footer read")
        check(g.tzif_footer(os.path.join(tmp, "A/v1")) is None, "a v1 file has no footer")
        check(g.tzif_footer(os.path.join(tmp, "A/empty")) is None, "an empty footer is refused")
        check(g.tzif_footer(os.path.join(tmp, "A/quote")) is None, "a quote in a rule is refused")
        check(g.tzif_footer(os.path.join(tmp, "A/notz")) is None, "a non-TZif file is refused")
        check(g.tzif_footer(os.path.join(tmp, "A/missing")) is None, "a missing file is None")


def test_refresh_keeps_names_and_replaces_stale_rules():
    with tempfile.TemporaryDirectory() as tmp:
        make_tree(tmp, {
            "America/Vancouver": tzif(b"MST7"),
            "Europe/London": tzif(b"GMT0BST,M3.5.0/1,M10.5.0"),
            "Asia/Kolkata": tzif(b"IST-5:30"),
        })
        zones = dict(STALE)
        replaced = g.refresh_rules(zones, tmp)
        check(replaced == ["America/Vancouver"], f"only the stale rule is replaced: {replaced}")
        check(zones["America/Vancouver"] == "MST7", "the new rule is written")
        check(zones["Europe/Kiev"] == STALE["Europe/Kiev"], "a name tzdata lacks keeps its rule")
        check(list(zones) == list(STALE), "names and their order do not change")
        zones2 = {"../etc/passwd": "UTC0", "/abs": "UTC0"}
        check(g.refresh_rules(zones2, tmp) == [], "a name that leaves the tree is not read")


def test_main_writes_a_refreshed_table():
    with tempfile.TemporaryDirectory() as tmp:
        tree = os.path.join(tmp, "zi")
        make_tree(tree, {"America/Vancouver": tzif(b"MST7")})
        os.environ["TZDATA_DIR"] = tree
        rc, out, log = run_main(tmp, lambda url: json.dumps(STALE))
        check(rc == 0, "rc 0")
        with open(out) as f:
            table = json.load(f)
        check(table["America/Vancouver"] == "MST7", "the written table holds the new rule")
        check(len(table) == len(STALE), "every downloaded name is written")
        check("tzdata 2099z" in log and "1 rule(s) replaced" in log, "the log names version and count")
        check("America/Vancouver -> MST7" in log, "the log names the replaced rule")

        # A second build in the same checkout downloads again (the old script skipped it).
        calls = []
        rc, out, log = run_main(tmp, lambda url: calls.append(url) or json.dumps(STALE))
        check(rc == 0 and calls == [g.URL], "an existing table does not skip the refresh")


def test_offline_build_refreshes_the_existing_table():
    with tempfile.TemporaryDirectory() as tmp:
        tree = os.path.join(tmp, "zi")
        make_tree(tree, {"America/Vancouver": tzif(b"MST7")})
        os.environ["TZDATA_DIR"] = tree
        with open(os.path.join(tmp, "zones.json"), "w") as f:
            json.dump(STALE, f)

        def offline(url):
            raise OSError("no network")

        rc, out, log = run_main(tmp, offline)
        with open(out) as f:
            table = json.load(f)
        check(rc == 0, "offline with a table: rc 0")
        check(table["America/Vancouver"] == "MST7", "offline: the existing table is refreshed")
        os.remove(out)
        rc, out, log = run_main(tmp, offline)
        check(rc == 1 and not os.path.exists(out), "offline with no table: the build fails")
        with open(out, "w") as f:
            f.write("[]")
        rc, out, log = run_main(tmp, offline)
        check(rc == 1, "offline with an unusable table: the build fails")


def test_no_tzdata_writes_the_download_with_a_warning():
    with tempfile.TemporaryDirectory() as tmp:
        os.environ["TZDATA_DIR"] = os.path.join(tmp, "absent")
        rc, out, log = run_main(tmp, lambda url: json.dumps(STALE))
        with open(out) as f:
            table = json.load(f)
        check(rc == 0 and table == STALE, "without tzdata the download is written as it is")
        check("WARNING: no tzdata found" in log, "and the build says so")
        rc, out, log = run_main(tmp, lambda url: "{}")
        check(rc == 0 and "refreshing the existing" in log,
              "an empty download falls back to the existing table")


def test_newest():
    a, b, c = ("/a", "2025b"), ("/b", "2026f"), ("/c", "unknown")
    check(g.newest([]) == (None, None), "nothing found")
    check(g.newest([a, b, c]) == b and g.newest([b, a]) == b, "the latest version wins")
    check(g.newest([c, a]) == a, "a known version beats an unknown one")
    check(g.newest([c]) == c, "an unknown version is still used")
    check(g.newest([("/1", "2026f"), ("/2", "2026f")])[0] == "/1", "a tie keeps the first")


def test_current_tzdata_beats_the_containers_old_copy():
    """The build image has an old tzdata that still agrees with the table (#384)."""
    os.environ.pop("TZDATA_DIR", None)
    real = g.find_zoneinfo
    try:
        with tempfile.TemporaryDirectory() as tmp:
            old = os.path.join(tmp, "old")
            make_tree(old, {"America/Vancouver": tzif(STALE["America/Vancouver"].encode())})
            g.find_zoneinfo = lambda: [(old, "2025b")]
            new = {"America/Vancouver": tzif(b"MST7")}
            stale = lambda url: json.dumps(STALE)

            def rule(tz_fetcher):
                rc, out, log = run_main(tmp, stale, tz_fetcher)
                with open(out) as f:
                    return rc, json.load(f)["America/Vancouver"], log

            rc, got, log = rule(pypi(new))
            check(rc == 0 and got == "MST7", "the PyPI rule is written")
            check("tzdata 2099z" in log and "WARNING" not in log, "the log names its version")
            rc, got, log = rule(no_pypi)
            check(rc == 0 and got == STALE["America/Vancouver"] and "tzdata 2025b" in log,
                  "offline: the local copy is used")
            check("WARNING: no current tzdata from PyPI" in log, "and the build says so")
            rc, got, log = rule(pypi(new, sha="0" * 64))
            check(got != "MST7" and "SHA-256" in log, "a wheel with a wrong hash is refused")
            rc, got, log = rule(pypi(new, version=None))
            check(got != "MST7" and "WARNING" in log, "a wheel with no version is refused")
            rc, got, log = rule(pypi(new, version="2024a"))
            check(got != "MST7" and "tzdata 2025b" in log, "an older wheel does not win")
            os.environ["TZDATA_DIR"] = old
            rc, got, log = rule(pypi(new))
            check(got != "MST7", "$TZDATA_DIR overrides PyPI")
    finally:
        g.find_zoneinfo = real


def main():
    saved = os.environ.get("TZDATA_DIR")
    try:
        test_footer()
        test_refresh_keeps_names_and_replaces_stale_rules()
        test_main_writes_a_refreshed_table()
        test_offline_build_refreshes_the_existing_table()
        test_no_tzdata_writes_the_download_with_a_warning()
        test_newest()
        test_current_tzdata_beats_the_containers_old_copy()
    finally:
        if saved is None:
            os.environ.pop("TZDATA_DIR", None)
        else:
            os.environ["TZDATA_DIR"] = saved
    if failures:
        print(f"gen_tz_db tests FAILED ({failures} of {checks})")
        return 1
    print(f"gen_tz_db tests passed ({checks} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
