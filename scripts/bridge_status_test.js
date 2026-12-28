/*
 * SomnoTrace - host tests for the SomnoBridge status card (issue #393)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 * A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const portal = fs.readFileSync(path.join(__dirname, '../main/portal.html'), 'utf8');

function extractFunction(name) {
  const start = portal.indexOf('function ' + name + '(');
  assert(start >= 0, 'missing function ' + name);
  const end = portal.indexOf('\n}', start);
  assert(end >= 0, 'unterminated function ' + name);
  return portal.slice(start, end + 2);
}

const els = {};
const context = vm.createContext({
  document: { getElementById(id) { return els[id] || (els[id] = { style: {}, textContent: '' }); } },
});
vm.runInContext('function sbSet(id, val) { document.getElementById(id).textContent = val; }', context);
vm.runInContext(extractFunction('sbSyncAge'), context);
vm.runInContext(extractFunction('renderBridge'), context);

const age = (s) => context.sbSyncAge({ last_sync_age_s: s });
assert.strictEqual(age(undefined), '');
assert.strictEqual(age(-1), '');
assert.strictEqual(age(0), 'just now');
assert.strictEqual(age(59), 'just now');
assert.strictEqual(age(60), '1 min ago');
assert.strictEqual(age(3599), '59 min ago');
assert.strictEqual(age(3600), '1 h 0 min ago');
assert.strictEqual(age(48 * 3600 - 1), '47 h 59 min ago');
assert.strictEqual(age(48 * 3600), '2 days ago');

// The report: 3 d 19 h of uptime, synced five minutes ago.
const b = { available: true, paired: true, connected: true, transfer_allowed: true,
            last_sync_s: 331020, last_sync_age_s: 300 };
context.renderBridge(b);
assert.strictEqual(els['sb-lastsync'].textContent, '5 min ago');
assert(els['sb-status-line'].textContent.includes('last sync 5 min ago'));

// No sync since boot: no age is claimed.
context.renderBridge({ available: true, paired: true, last_sync_s: 0 });
assert.strictEqual(els['sb-lastsync'].textContent, '—');
assert(!els['sb-status-line'].textContent.includes('last sync'));

console.log('bridge_status_test: passed');
