#!/usr/bin/env bash
# SomnoTrace - naming audit: no service name or preset service domain ships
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
#
# Until open beta the Project S uploader must not name its service or carry a
# default destination.  Usage: scripts/check_naming.sh [firmware.bin ...]
# Tracked files are searched; any binaries given are checked with `strings`.
set -euo pipefail
cd "$(dirname "$0")/.."

# Built from parts so this script does not match itself.
pat="somno""[-_. ]*club"

fail=0
hits=$(git ls-files -z | xargs -0 grep -nIiE "$pat" -- 2>/dev/null || true)
if [ -n "$hits" ]; then
    echo "naming audit: service name found in tracked files:" >&2
    echo "$hits" >&2
    fail=1
fi
for bin in "$@"; do
    if strings -a "$bin" | grep -iE "$pat" >/dev/null; then
        echo "naming audit: service name found in $bin" >&2
        fail=1
    fi
done
[ "$fail" -eq 0 ] && echo "naming audit: clean"
exit "$fail"
