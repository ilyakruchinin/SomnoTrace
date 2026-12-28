/*
 * SomnoTrace - Host unit tests for the session gate in portal.html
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

const ctx = vm.createContext({});
vm.runInContext(['joinNoonRestarts', 'parseSessionGate', 'gateTrim'].map(extractFunction).join('\n'), ctx);

const NOON = Date.UTC(2026, 2, 1, 22), MIN = 60000;   /* 22:00Z is noon in UTC+14 */
const ev = (dataId, atMs, fields) => JSON.stringify({ params: { dataId: dataId,
  events: [Object.assign({ reportTime: new Date(atMs).toISOString() }, fields)] } });
const mask = (atMs, on) => [ev('_ZLE', atMs, { value: on ? 1 : 0 }),
                            ev('Usage', atMs, { event: on ? 'MaskOn' : 'MaskOff' })];
const TZ = 14 * 3600;
const gate = (edges, drift, tz) => ctx.parseSessionGate(
  [].concat(...edges.map((e) => mask(NOON + e[0], e[1]))).join('\n'), drift, tz === undefined ? TZ : tz);
const DRIFT = 742000;

/* Noon restart, no closing event (as recorded): one open window. */
let g = gate([[-40 * MIN, 1], [3, 0], [5046, 1]], DRIFT);
assert.strictEqual(g.windows.length, 1);
assert.strictEqual(g.start, NOON - 40 * MIN + DRIFT);
assert.strictEqual(g.end, null);

/* Nothing is trimmed or blanked at noon. */
const n = 133 * 30, t = new Float64Array(n), v = new Float32Array(n).fill(1);
for (let i = 0; i < n; i++) t[i] = g.start + i * 2000;
const out = ctx.gateTrim({ t: t, v: v }, g);
assert.strictEqual(out.t.length, n);
assert(!out.v.some(Number.isNaN));

/* The same gap elsewhere, and a long gap at noon, are still breaks. */
assert.strictEqual(gate([[-40 * MIN, 1], [437003, 0], [442046, 1], [90 * MIN, 0]], DRIFT).windows.length, 2);
assert.strictEqual(gate([[-40 * MIN, 1], [3, 0], [30004, 1], [90 * MIN, 0]], DRIFT).windows.length, 2);

/* So is a quarter hour that is not the machine's noon, edges out of order, and
 * any gap in a session without a saved offset. */
const H60 = [[-40 * MIN, 1], [3, 0], [5046, 1], [90 * MIN, 0]];
assert.strictEqual(gate(H60, DRIFT).windows.length, 1);
assert.strictEqual(gate(H60, DRIFT, -10 * 3600).windows.length, 1);
assert.strictEqual(gate(H60, DRIFT, TZ - 900).windows.length, 2);
assert.strictEqual(gate(H60, DRIFT, null).windows.length, 2);
assert.strictEqual(gate([[-40 * MIN, 1], [1500, 0], [-1500, 1], [90 * MIN, 0]], 0).windows.length, 2);

/* Restart without its MaskOn, no closing event: the noon MaskOff is not the end.
 * A later MaskOff is. */
const lost = [].concat(mask(NOON - 40 * MIN, 1), mask(NOON + 3, 0), [ev('_ZLE', NOON + 5046, { value: 1 })]);
g = ctx.parseSessionGate(lost.join('\n'), 0, TZ);
assert.strictEqual(g.windows.length, 1);
assert.strictEqual(g.end, null);
g = ctx.parseSessionGate(lost.concat(ev('Usage', NOON + 90 * MIN, { event: 'MaskOff' })).join('\n'), 0, TZ);
assert.strictEqual(g.end, NOON + 90 * MIN);

console.log('session_gate_test: OK');
