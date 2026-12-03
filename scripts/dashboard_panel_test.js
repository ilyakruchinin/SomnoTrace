/*
 * SomnoTrace - Dashboard missing-data panel regression tests
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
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
function getFunction(name) {
  const start = portal.indexOf('function ' + name + '(');
  assert(start >= 0, 'missing function ' + name);
  const end = portal.indexOf('\n}', start);
  assert(end >= 0, 'unterminated function ' + name);
  return portal.slice(start, end + 2);
}

const context = vm.createContext({
  dashSessionData: [],
  dashFullRange: () => ({min: 0, max: 6000}),
  SNT_HDR_SIZE: 28,
  SNT_MISSING_V1: -1,
  SNT_MISSING_V2: -32768,
  DASH_MAX_DISPLAY: 3000,
  dashGridMin: new Float64Array(3000),
  dashGridMax: new Float64Array(3000),
  dashGridOvMin: new Float64Array(3000),
  dashGridOvMax: new Float64Array(3000),
  dashOwner: new Int32Array(3000),
});
for (const name of ['readSntHeader', 'parseSntPld', 'dashLowerBound',
                    'buildSignalData', 'dashPanelState', 'setDashPanelState']) {
  vm.runInContext(getFunction(name), context);
}

function pldBuffer(version, snore, flowlim) {
  const n = snore.length;
  const buf = new ArrayBuffer(28 + n * 24);
  const dv = new DataView(buf);
  dv.setUint32(0, 0x534E5442, true);
  dv.setUint8(4, version);
  dv.setUint8(6, 12);
  dv.setUint8(7, 2);
  dv.setUint16(8, 5, true);
  dv.setUint32(20, n, true);
  for (let i = 0; i < n; i++) {
    dv.setInt16(28 + i * 24 + 18, snore[i], true);
    dv.setInt16(28 + i * 24 + 20, flowlim[i], true);
  }
  return buf;
}

const snore = {key: 'snore', src: 'pld', ch: 'snore'};
const flowlim = {key: 'flowlim', src: 'pld', ch: 'flowlim'};
for (const [version, missing] of [[1, -1], [2, -32768]]) {
  const pld = context.parseSntPld(pldBuffer(version, [missing, missing, missing],
                                           [missing, missing, missing]));
  assert(pld);
  context.dashSessionData = [{pld, pldState: 'ready'}];
  assert.strictEqual(context.buildSignalData(snore, null, 20), null);
  assert.strictEqual(context.buildSignalData(flowlim, null, 20), null);
  assert.strictEqual(context.dashPanelState(snore, null), 'empty');

  const withZero = context.parseSntPld(pldBuffer(version, [missing, 0, missing],
                                                [missing, missing, missing]));
  context.dashSessionData = [{pld: withZero, pldState: 'ready'}];
  const src = context.buildSignalData(snore, null, 20);
  assert(src && src.v.includes(0), 'measured zero must be plotted');
  assert.strictEqual(context.dashPanelState(snore, src), 'ready');
  assert.strictEqual(context.buildSignalData(snore, {min: 4000, max: 6000}, 20), null);
}

context.dashSessionData = [{pldState: 'ready', brpState: 'ready'},
                           {pldState: 'loading', brpState: 'loading'}];
assert.strictEqual(context.dashPanelState(snore, null), 'loading');
assert.strictEqual(context.dashPanelState(snore, {t: [1]}), 'ready');
context.dashSessionData[1] = {pldState: 'loading', noTherapy: true};
assert.strictEqual(context.dashPanelState(snore, null), 'empty');
context.dashSessionData[1] = {pldState: 'unavailable'};
assert.strictEqual(context.dashPanelState(snore, null), 'unavailable');
assert.strictEqual(context.dashPanelState({key: 'press', src: 'pld'}, null), 'unavailable');
assert.strictEqual(context.dashPanelState({key: 'leak', src: 'pld'}, null), 'unavailable');
assert.strictEqual(context.dashPanelState({key: 'flow', src: 'brp'}, null), 'empty');
context.dashSessionData = [{brpState: 'loading', pldState: 'loading'}];
assert.strictEqual(context.dashPanelState({key: 'flow', src: 'brp'}, null), 'loading');
assert.strictEqual(context.dashPanelState({key: 'press', src: 'pld'}, null), 'loading');
context.dashSessionData = [{brpState: 'unavailable', pldState: 'unavailable'}];
assert.strictEqual(context.dashPanelState({key: 'flow', src: 'brp'}, null), 'unavailable');

const classes = new Set();
const attrs = {};
const element = {
  classList: {toggle: (name, on) => on ? classes.add(name) : classes.delete(name)},
  setAttribute: (key, value) => { attrs[key] = value; },
  removeAttribute: key => { delete attrs[key]; },
};
context.setDashPanelState(element, snore, null);
assert(classes.has('dash-panel-empty'));
assert(!classes.has('dash-panel-loading'));
assert.strictEqual(attrs['data-empty-label'], 'Data unavailable');
context.setDashPanelState(element, snore, {t: [1]});
assert(!classes.has('dash-panel-empty'));
assert(!('data-empty-label' in attrs));

vm.runInContext(getFunction('refreshStageAvailability'), context);

async function testStageRefresh() {
  let fetched = 0, rendered = 0;
  context.dashNoonDay = '20240115';
  context.dashLoadId = 1;
  context.dashSessions = [{id: 'a', has_stages: false}, {id: 'b', has_stages: false}];
  context.dashSessionData = [{}, {}];
  context.fetch = () => Promise.resolve({
    ok: true, json: () => Promise.resolve([
      {id: 'a', has_stages: true, stage_status: 'ready'},
      {id: 'b', has_stages: false, stage_status: 'absent'},
    ]),
  });
  context.fetchSntFile = () => { fetched++; return Promise.resolve('sst'); };
  context.parseSst = () => ({n: 1});
  context.renderDashboardCharts = () => { rendered++; };
  await context.refreshStageAvailability('20240115', 1);
  assert.strictEqual(fetched, 1, 'only newly available stages are fetched');
  assert.strictEqual(rendered, 1);
  assert(context.dashSessionData[0].stg);
  assert(!context.dashSessionData[1].stg);

  let finish;
  context.dashSessionData[0] = {};
  context.fetchSntFile = () => new Promise(resolve => { finish = resolve; });
  const pending = context.refreshStageAvailability('20240115', 1);
  await new Promise(resolve => setImmediate(resolve));
  assert(finish, 'stage download started');
  context.dashLoadId = 2;
  finish('sst');
  await pending;
  assert(!context.dashSessionData[0].stg, 'stale stage download is discarded');
}

testStageRefresh().then(() => {
  for (const name of ['fmtDriftMs', 'fmtTzOffset', 'renderStreamQuality']) {
    vm.runInContext(getFunction(name), context);
  }
  const sqEl = {
    style: {display: 'none'},
    classes: new Set(),
    classList: {
      add: c => sqEl.classes.add(c),
      remove: c => sqEl.classes.delete(c),
    },
    innerHTML: '',
  };
  context.document = {getElementById: id => (id === 'dash-stream-quality' ? sqEl : null)};

  // 1. Live session with large TZ mismatch (Squid case: +2h41m19s UTC, -18m41.2s local)
  context.dashSessions = [{
    fmt: 2, stream_notifications: 100, gap_events: 0, gap_missing: 0,
    start_epoch_ms: 1795616917000, end_epoch_ms: 1795624566000,
    clock_drift_valid: true, clock_drift_ms: 9678816,
    device_tz_offset_s: -7200, esp_tz_offset_s: -18000,
  }];
  context.renderStreamQuality();
  assert(sqEl.innerHTML.includes('+2h 41m 19s'), 'shows raw UTC drift');
  assert(sqEl.innerHTML.includes('CPAP TZ UTC-02:00 vs SomnoTrace UTC-05:00; local -18m 41.2s'),
         'annotates TZ mismatch and smaller local drift');

  // 2. Live session with small UTC drift and missed DST (1h TZ mismatch)
  context.dashSessions = [{
    fmt: 2, stream_notifications: 100, gap_events: 0, gap_missing: 0,
    start_epoch_ms: 1795616917000, end_epoch_ms: 1795624566000,
    clock_drift_valid: true, clock_drift_ms: 5000,
    device_tz_offset_s: 36000, esp_tz_offset_s: 39600,
  }];
  context.renderStreamQuality();
  assert(sqEl.innerHTML.includes('+5.0s'), 'keeps pure UTC drift');
  assert(sqEl.innerHTML.includes('CPAP TZ UTC+10:00 vs SomnoTrace UTC+11:00)'),
         'shows TZ mismatch without bogus local drift when local is larger');
  assert(!sqEl.innerHTML.includes('local '), 'omits local drift when |localDrift| >= |rtcDrift|');

  // 3. Live session with matching timezones
  context.dashSessions = [{
    fmt: 2, stream_notifications: 100, gap_events: 0, gap_missing: 0,
    start_epoch_ms: 1795616917000, end_epoch_ms: 1795624566000,
    clock_drift_valid: true, clock_drift_ms: 5000,
    device_tz_offset_s: -18000, esp_tz_offset_s: -18000,
  }];
  context.renderStreamQuality();
  assert(sqEl.innerHTML.includes('+5.0s'), 'shows matching TZ drift cleanly');
  assert(!sqEl.innerHTML.includes('CPAP TZ'), 'no TZ note when offsets match');

  // 4. SD-imported session preserves device_tz_delta_ms behaviour
  context.dashSessions = [{
    imported: true, fmt: 2, stream_notifications: 0, gap_events: 0, gap_missing: 0,
    clock_drift_valid: true, clock_drift_ms: 3605000, device_tz_delta_ms: 3600000,
    device_tz_offset_s: 36000, esp_tz_offset_s: 39600,
  }];
  context.renderStreamQuality();
  assert(sqEl.innerHTML.includes('+5.0s') && sqEl.innerHTML.includes('(device TZ +1h)'),
         'preserves existing SD import device_tz_delta_ms display');

  // Right-click-drag pan & context-menu suppression regression tests
  function makeEmitter() {
    const map = {};
    return {
      listeners: map,
      addEventListener(type, fn, opts) {
        const cap = opts === true || (opts && opts.capture);
        (map[type] = map[type] || []).push({fn, cap: !!cap});
      },
      dispatch(type, extra, capOnly) {
        let prevented = false, stopped = false;
        const ev = Object.assign({
          type,
          preventDefault() { prevented = true; },
          stopPropagation() { stopped = true; },
        }, extra || {});
        for (const h of (map[type] || [])) {
          if (capOnly === undefined || h.cap === capOnly) h.fn(ev);
        }
        return {prevented, stopped};
      },
    };
  }

  let tipShown = 0, tipHidden = 0, viewUpdates = 0;
  const winEm = makeEmitter();
  const panCtx = vm.createContext({
    dashScrollMode: false,
    dashIsPanning: false,
    dashWindowPanBound: false,
    dashXRange: {min: 2000, max: 4000},
    dashPan: {active: false, button: -1, startX: 0, startRange: null, over: null, suppressContext: false},
    dashCharts: [{}],
    dashFullRange: () => ({min: 0, max: 6000}),
    dashShowTip: () => { tipShown++; },
    dashHideTip: () => { tipHidden++; },
    updateDashView: () => { viewUpdates++; },
    dashboardZoomReset: () => {},
    dashApplyXRange: () => {},
    window: {addEventListener: winEm.addEventListener},
    setTimeout,
    Date,
  });
  for (const name of ['attachDashTooltip', 'attachDashInteractions']) {
    vm.runInContext(getFunction(name), panCtx);
  }

  const overEl = Object.assign(makeEmitter(), {
    style: {},
    getBoundingClientRect: () => ({left: 0, width: 200, height: 100}),
  });
  const panelEl = Object.assign(makeEmitter(), {
    querySelector: sel => (sel === '.u-over' ? overEl : null),
  });
  const mockChart = {posToVal: () => 0, setSelect: () => {}, setCursor: () => {}};
  panCtx.attachDashInteractions(mockChart, panelEl, {key: 'flow'});
  panCtx.attachDashTooltip(mockChart, panelEl, {key: 'flow'});

  // 1. Right-drag pans even when dashScrollMode is false
  const rDown = panelEl.dispatch('mousedown', {button: 2, clientX: 100}, true);
  assert(rDown.prevented && rDown.stopped, 'right mousedown claimed before uPlot');
  assert.strictEqual(panCtx.dashPan.active, true);
  assert.strictEqual(overEl.style.cursor, 'grabbing');
  assert.strictEqual(tipHidden, 1);

  overEl.dispatch('mousemove', {clientX: 50});
  assert.strictEqual(tipShown, 0, 'hover tooltip suppressed while right-dragging');
  assert.strictEqual(overEl.style.cursor, 'grabbing', 'grabbing cursor kept during drag');

  winEm.dispatch('mousemove', {clientX: 50});
  assert.deepStrictEqual({min: panCtx.dashXRange.min, max: panCtx.dashXRange.max},
                         {min: 2500, max: 4500}, 'right-drag shifts x-range proportionally');
  assert.strictEqual(viewUpdates, 1);

  winEm.dispatch('mouseup', {button: 0});
  assert.strictEqual(panCtx.dashPan.active, true, 'unrelated left mouseup must not end right-drag');

  winEm.dispatch('mouseup', {button: 2});
  assert.strictEqual(panCtx.dashPan.active, false);
  assert.strictEqual(overEl.style.cursor, '');

  const trailingCtx = winEm.dispatch('contextmenu', {}, true);
  assert(trailingCtx.prevented, 'trailing window contextmenu after right-drag suppressed');
  const unrelatedCtx = winEm.dispatch('contextmenu', {}, true);
  assert(!unrelatedCtx.prevented, 'subsequent unrelated window contextmenu allowed');

  // 2. Context menu directly on chart panel is always suppressed
  const panelCtxEv = panelEl.dispatch('contextmenu', {}, false);
  assert(panelCtxEv.prevented, 'chart contextmenu suppressed');

  // 3. Left-drag still triggers uPlot box-zoom when pan mode is off, and pans when on
  const lDownOff = panelEl.dispatch('mousedown', {button: 0, clientX: 100}, true);
  assert(!lDownOff.prevented && !lDownOff.stopped, 'left mousedown passes through when pan mode off');
  assert.strictEqual(panCtx.dashPan.active, false);

  panCtx.dashScrollMode = true;
  const lDownOn = panelEl.dispatch('mousedown', {button: 0, clientX: 100}, true);
  assert(lDownOn.prevented && lDownOn.stopped, 'left mousedown claimed when pan mode on');
  winEm.dispatch('mousemove', {clientX: 150});
  assert.deepStrictEqual({min: panCtx.dashXRange.min, max: panCtx.dashXRange.max},
                         {min: 2000, max: 4000}, 'left-drag pans when pan mode on');
  winEm.dispatch('mouseup', {button: 0});
  assert.strictEqual(panCtx.dashPan.active, false);

  // 4. Window blur aborts an active right-drag cleanly
  panCtx.dashScrollMode = false;
  panelEl.dispatch('mousedown', {button: 2, clientX: 80}, true);
  assert.strictEqual(panCtx.dashPan.active, true);
  winEm.dispatch('blur', {});
  assert.strictEqual(panCtx.dashPan.active, false);
  assert.strictEqual(overEl.style.cursor, '');

  // 5. Concatenated multi-member gzip SNTv4 decompression & decoding
  const zlib = require('zlib');
  const sntCtx = vm.createContext({
    TextDecoder,
    BigInt,
    Uint8Array, Uint16Array, Uint32Array, Int32Array, Float64Array, DataView, ArrayBuffer,
    SNT_HDR_SIZE: 28,
    SNT_MISSING_V1: -1,
    SNT_MISSING_V2: -32768,
  });
  for (const fn of ['snt4MaybeGunzip', 'parseSntV4', 'snt4AdjustMs', 'snt4GetChannelMeta',
                    'snt4TotalSamples', 'parseOximetrySnt', 'parseSst',
                    'parseSntBrpV4', 'parseSntPldV4', 'parseSntSa2V4',
                    'parseSntBrp', 'parseSntPld', 'parseSntSa2']) {
    vm.runInContext(getFunction(fn), sntCtx);
  }

  function tlv(type, flags, sid, payload) {
    const out = Buffer.allocUnsafe(8 + payload.length);
    out.writeUInt8(type, 0);
    out.writeUInt8(flags, 1);
    out.writeUInt16LE(sid, 2);
    out.writeUInt32LE(payload.length, 4);
    payload.copy(out, 8);
    return out;
  }
  function sntBlock(startUs, durUs, planes) {
    const n = planes[0].length;
    const body = Buffer.allocUnsafe(24 + planes.length * n * 2);
    body.writeBigInt64LE(BigInt(startUs), 0);
    body.writeBigUint64LE(BigInt(durUs), 8);
    body.writeUInt32LE(n, 16);
    body.writeUInt16LE(0, 20);
    body.writeUInt8(0, 22); /* RAW */
    body.writeUInt8(0, 23);
    let p = 24;
    for (const pl of planes) {
      for (let i = 0; i < n; i++) {
        body.writeInt16LE(pl[i], p);
        p += 2;
      }
    }
    return body;
  }
  const preamble = Buffer.from([0x53, 0x4e, 0x54, 0x34, 1, 0, 0, 0]);
  const schFlow = JSON.stringify({
    stream_type: 'cpap.flow_mm', source: 'edf_import', kind: 'periodic',
    period_us: [1000000, 1], default_encoding: 0,
    channels: [
      { name: 'flow_min', unit: 'L/min', dtype: 'i16', scale: 0.6, missing: -32768 },
      { name: 'flow_max', unit: 'L/min', dtype: 'i16', scale: 0.6, missing: -32768 },
    ],
  });
  const schOx = JSON.stringify({
    stream_type: 'ox.vitals', source: 'wellue_oxyii', kind: 'periodic',
    period_us: [1000000, 1], default_encoding: 0,
    channels: [
      { name: 'spo2', unit: '%', dtype: 'i16', scale: 0.01, missing: -32768 },
      { name: 'pulse', unit: 'bpm', dtype: 'i16', scale: 0.01, missing: -32768 },
      { name: 'motion', unit: 'raw', dtype: 'i16', scale: 1, missing: -32768 },
      { name: 'status', unit: 'mask', dtype: 'i16', scale: 1, missing: -32768 },
    ],
  });
  const m0 = Buffer.concat([preamble, tlv(1, 0, 1, Buffer.from(schFlow))]);
  const m1 = tlv(2, 0, 1, sntBlock(1796000000000000, 3000000, [[-10, 0, 10], [10, 20, 30]]));
  const m2 = tlv(2, 0, 1, sntBlock(1796000003000000, 2000000, [[5, 15], [25, 35]]));
  const m3 = tlv(3, 0, 2, Buffer.from('{"t_us":1796000001000000,"dur_us":10000000,"type":"OA"}\n'));
  const rawMulti = Buffer.concat([m0, m1, m2, m3]);
  const gzMulti = Buffer.concat([
    zlib.gzipSync(m0, { level: 0 }),
    zlib.gzipSync(m1, { level: 1 }),
    zlib.gzipSync(m2, { level: 6 }),
    zlib.gzipSync(m3, { level: 9 }),
  ]);
  const gunz = Buffer.from(sntCtx.snt4MaybeGunzip(
    gzMulti.buffer.slice(gzMulti.byteOffset, gzMulti.byteOffset + gzMulti.byteLength)));
  assert(gunz.equals(rawMulti), 'multi-member gzip output must match raw SNT4 bytes');
  const v4 = sntCtx.parseSntV4(
    gzMulti.buffer.slice(gzMulti.byteOffset, gzMulti.byteOffset + gzMulti.byteLength));
  assert(v4 && v4.events.length === 1, 'decoded event from trailing member');
  const brp = sntCtx.parseSntBrpV4(v4, 'cpap.flow_mm');
  assert.strictEqual(brp.t.length, 5, 'decoded all samples across concatenated members');

  /* Torn trailing bytes after complete members keep verified prefix intact */
  const torn = Buffer.concat([gzMulti, Buffer.from([0x1f, 0x8b, 0x08, 0x00, 1, 2, 3])]);
  const gunzTorn = Buffer.from(sntCtx.snt4MaybeGunzip(
    torn.buffer.slice(torn.byteOffset, torn.byteOffset + torn.byteLength)));
  assert(gunzTorn.equals(rawMulti), 'torn tail must preserve all verified prefix members');

  /* Oximetry multi-member decode */
  const oxM0 = Buffer.concat([preamble, tlv(1, 0, 1, Buffer.from(schOx))]);
  const oxM1 = tlv(2, 0, 1, sntBlock(1796000000000000, 2000000, [[9700, 9800], [6500, 6600], [0, 1], [0, 0]]));
  const oxGz = Buffer.concat([zlib.gzipSync(oxM0), zlib.gzipSync(oxM1)]);
  const oxParsed = sntCtx.parseOximetrySnt(
    oxGz.buffer.slice(oxGz.byteOffset, oxGz.byteOffset + oxGz.byteLength));
  assert(oxParsed && oxParsed.t.length === 2 && oxParsed.validCount === 2,
         'multi-member oximetry SNTv4 decoded cleanly');

  console.log('dashboard missing-data panels, stage refresh, stream quality, and right-drag pan: passed');
}).catch(err => {
  console.error(err);
  process.exitCode = 1;
});
