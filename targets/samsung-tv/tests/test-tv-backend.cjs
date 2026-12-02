/* Local behavioral tests with a synthetic TVWindow API, never a device test. */
'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../app/tv-backend.js'), 'utf8');
let assertions = 0;
function eq(actual, expected) {
  assertions++;
  // VM arrays have different prototypes; compare observable JSON values.
  assert.deepEqual(actual && typeof actual === 'object' ? JSON.parse(JSON.stringify(actual)) : actual, expected);
}
function yes(actual) { assertions++; assert.ok(actual); }
async function drain() { for (let n = 0; n < 40; n++) await Promise.resolve(); }
async function rejected(promise, code) {
  let value;
  try { await promise; } catch (error) { value = error; }
  yes(value); eq(value.code, code); return value;
}
function observed(promise) { return promise.then(value => ({ value }), error => ({ error })); }
function fixture(options = {}) {
  let time = 0, id = 0;
  const timers = new Map(), events = {}, calls = [], resolutionListeners = new Map();
  let nextListener = 0;
  const api = { calls, handlers: {}, current: { type: 'HDMI', number: 1, signal: true } };
  const one = { type: 'HDMI', number: 1, signal: null };
  const two = { type: 'HDMI', number: 2, signal: null };
  const three = { type: 'HDMI', number: 3, signal: null };
  const invoke = (name, args, success) => {
    calls.push({ name, args });
    if (api.handlers[name]) return api.handlers[name](...args);
    return success();
  };
  const tvwindow = {
    getAvailableWindows(ok, fail) { return invoke('windows', [ok, fail], () => ok(['MAIN'])); },
    getSource(type) { return invoke('getSource', [type], () => api.current); },
    getRect(ok, fail, unit, type) {
      return invoke('rect', [ok, fail, unit, type], () => ok(['0px', '0px', '1920px', '1080px'], 'MAIN'));
    },
    setSource(value, ok, fail, type) {
      return invoke('set', [value, ok, fail, type], () => {
        api.current = { ...value, signal: value.number === 1 ? true : null }; ok(api.current, 'MAIN');
      });
    },
    show(ok, fail, rect, type, z) {
      return invoke('show', [ok, fail, rect, type, z], () => ok(['0%', '0%', '100%', '100%'], 'MAIN'));
    },
    hide(ok, fail, type) { return invoke('hide', [ok, fail, type], () => ok()); },
    getVideoResolution(type) { return invoke('resolution', [type], () => ({ width: 3840, height: 2160, frequency: 60 })); },
    addVideoResolutionChangeListener(callback, type) {
      return invoke('addListener', [callback, type], () => { const key = nextListener++; resolutionListeners.set(key, callback); return key; });
    },
    removeVideoResolutionChangeListener(key) { return invoke('removeListener', [key], () => resolutionListeners.delete(key)); }
  };
  if (options.noListener) { delete tvwindow.addVideoResolutionChangeListener; delete tvwindow.removeVideoResolutionChangeListener; }
  const win = {
    Promise,
    performance: { now() { return time; } },
    document: {
      hidden: false,
      addEventListener(name, fn) { events[name] = fn; },
      removeEventListener(name) { delete events[name]; }
    },
    setTimeout(fn, delay) { const key = ++id; timers.set(key, { fn, due: time + delay }); return key; },
    clearTimeout(key) { timers.delete(key); },
    tizen: options.unsupported ? undefined : {
      tvwindow,
      systeminfo: { getPropertyValue(key, ok, fail) {
        return invoke('sources', [key, ok, fail], () => ok({ connected: [two, one], disconnected: [three] }));
      } }
    }
  };
  vm.runInNewContext(source, { window: win, Promise });
  api.backend = win.CleanFrameTV;
  api.window = win;
  api.names = () => calls.map(item => item.name).filter(name => ['set', 'show', 'hide'].includes(name));
  api.state = () => JSON.parse(JSON.stringify(api.backend.getState()));
  api.emitResolution = (value, type = 'MAIN') => { for (const callback of [...resolutionListeners.values()]) callback(value, type); };
  api.listenerCount = () => resolutionListeners.size;
  api.savedListeners = () => [...resolutionListeners.values()];
  api.readCount = () => calls.filter(call => call.name === 'getSource').length;
  api.advance = async milliseconds => {
    const end = time + milliseconds;
    while (true) {
      let next;
      for (const [key, timer] of timers) if (timer.due <= end && (!next || timer.due < next.timer.due)) next = { key, timer };
      if (!next) break;
      time = next.timer.due; timers.delete(next.key); next.timer.fn(); await drain();
    }
    time = end; await drain();
  };
  api.visibility = value => { win.document.hidden = value; events.visibilitychange(); };
  return api;
}
async function main() {
  let tests = 0;
  async function test(name, fn) { await fn(); tests++; console.log('PASS ' + name); }
  await test('unsupported browser is explicit, never simulated', async () => {
    const f = fixture({ unsupported: true });
    await rejected(f.backend.open(1), 'UNSUPPORTED');
    eq(f.state().simulated, false); eq(f.state().supported, false); eq(f.names(), []);
  });
  await test('physical HDMI mapping, native signatures, real readback, rollback order', async () => {
    const f = fixture(); await f.backend.discover();
    eq(f.state().sources.map(s => [s.number, s.connected, s.signal]), [[1, true, true], [3, false, null]]);
    const opening = f.backend.open(3); eq(f.state().safeToShowMenu, false); await opening;
    eq(f.state().selectedPort, 3); eq(f.state().signal, null); eq(f.state().phase, 'playing');
    eq(f.state().resolution, null); // Unknown signal never borrows a cached mode.
    const show = f.calls.find(call => call.name === 'show');
    eq(show.args.slice(2), [['0%', '0%', '100%', '100%'], 'MAIN', 'BEHIND']);
    const rect = f.calls.find(call => call.name === 'rect'); eq(rect.args.slice(2), ['px', 'MAIN']);
    await f.backend.close(); eq(f.names(), ['set', 'show', 'hide', 'set']); eq(f.current.number, 1);
    eq(f.state().restoration.sourceRestored, true); eq(f.state().restoration.rectangleRestored, false);
    eq(f.state().restoration.previousVisibilityKnown, false); eq(f.state().safeToShowMenu, true);
  });
  await test('unchanged baseline source is not set again during close', async () => {
    const f = fixture(); await f.backend.open(1); await f.backend.close();
    eq(f.names(), ['show', 'hide']); eq(f.state().restoration.sourceRestored, null);
  });
  await test('only reported ports allowed and MAIN is required', async () => {
    const f = fixture(); await rejected(f.backend.open(2), 'INVALID_PORT'); eq(f.names(), []);
    f.handlers.windows = ok => ok([]); await rejected(f.backend.open(1), 'NO_MAIN_WINDOW'); eq(f.names(), []);
    delete f.handlers.windows;
    f.handlers.sources = (key, ok) => ok({ connected: [], disconnected: [] });
    await rejected(f.backend.open(3), 'SOURCE_UNAVAILABLE'); eq(f.names(), []);
  });
  await test('SecurityError cannot produce a fake playing state', async () => {
    const f = fixture(); f.handlers.set = (value, ok, fail) => fail({ name: 'SecurityError', message: 'not copied' });
    await rejected(f.backend.open(3), 'PERMISSION'); eq(f.state().phase, 'error'); eq(f.current.number, 1);
    eq(f.names(), ['set']); yes(!f.state().error.message.includes('not copied')); eq(f.state().safeToShowMenu, true);
  });
  await test('cancel before any mutation ignores late source list', async () => {
    const f = fixture(); let complete;
    f.handlers.sources = (key, ok) => { complete = ok; };
    const opening = observed(f.backend.open(3)); await drain();
    const closing = f.backend.cancel();
    complete({ connected: [{ type: 'HDMI', number: 3 }], disconnected: [] });
    const result = await opening; eq(result.error.code, 'CANCELLED'); await closing;
    eq(f.names(), []); eq(f.state().phase, 'idle');
  });
  await test('cancel during set waits for callback, no show, one restore', async () => {
    const f = fixture(); let complete;
    f.handlers.set = (value, ok) => {
      if (value.number === 3) { f.current = value; complete = () => ok(value, 'MAIN'); }
      else { f.current = value; ok(value, 'MAIN'); }
    };
    const opening = observed(f.backend.open(3)); await drain();
    const closing = f.backend.close(); eq(f.names(), ['set']); complete();
    eq((await opening).error.code, 'CANCELLED'); await closing;
    eq(f.names(), ['set', 'set']); eq(f.current.number, 1); eq(f.state().safeToShowMenu, true);
  });
  await test('busy request cannot disturb active opening state', async () => {
    const f = fixture(); let complete;
    f.handlers.windows = ok => { complete = ok; };
    const opening = observed(f.backend.open(3)); await drain();
    await rejected(f.backend.open(1), 'BUSY'); eq(f.state().phase, 'opening');
    delete f.handlers.windows; complete(['MAIN']); await opening;
    eq(f.state().phase, 'playing'); await f.backend.close();
  });
  await test('mutator timeout holds native slot and late completion only cleans up', async () => {
    const f = fixture(); let complete;
    f.handlers.set = (value, ok) => {
      f.current = value;
      if (value.number === 3) complete = () => ok(value, 'MAIN'); else ok(value, 'MAIN');
    };
    const opening = observed(f.backend.open(3)); await drain(); await f.advance(6001);
    eq((await opening).error.code, 'TIMEOUT'); eq(f.state().safeToShowMenu, false);
    await rejected(f.backend.open(1), 'NATIVE_PENDING');
    await rejected(f.backend.close(), 'NATIVE_PENDING'); eq(f.names(), ['set']);
    complete(); await drain(); eq(f.names(), ['set', 'set']); eq(f.current.number, 1); eq(f.state().phase, 'idle');
    complete(); await drain(); eq(f.names(), ['set', 'set']);
  });
  await test('late readonly geometry callback never closes active video', async () => {
    const f = fixture(); let complete;
    f.handlers.rect = ok => { complete = ok; };
    const opening = f.backend.open(3); await drain(); await f.advance(6001); await opening;
    eq(f.state().phase, 'playing'); complete(['0px', '0px', '640px', '480px'], 'MAIN'); await drain();
    eq(f.names(), ['set', 'show']); eq(f.state().phase, 'playing'); await f.backend.close();
  });
  await test('external takeover before close causes no hide or restoration write', async () => {
    const f = fixture(); await f.backend.open(3); f.current = { type: 'HDMI', number: 2, signal: true };
    await rejected(f.backend.close(), 'SOURCE_SUPERSEDED'); eq(f.names(), ['set', 'show']);
    eq(f.state().restoration.status, 'blocked'); eq(f.state().safeToShowMenu, false);
    await rejected(f.backend.open(1), 'RECOVERY_REQUIRED');
  });
  await test('external takeover before show does not show or restore foreign source', async () => {
    const f = fixture();
    f.handlers.set = (value, ok) => { f.current = { type: 'HDMI', number: 2 }; ok(value, 'MAIN'); };
    await rejected(f.backend.open(3), 'SOURCE_SUPERSEDED'); eq(f.names(), ['set']); eq(f.current.number, 2);
  });
  await test('external takeover between hide and restore causes no source write', async () => {
    const f = fixture(); await f.backend.open(3);
    f.handlers.hide = ok => { f.current = { type: 'HDMI', number: 2 }; ok(); };
    await rejected(f.backend.close(), 'SOURCE_SUPERSEDED'); eq(f.names(), ['set', 'show', 'hide']); eq(f.current.number, 2);
  });
  await test('hide failure does not proceed to restoring source', async () => {
    const f = fixture(); await f.backend.open(3);
    f.handlers.hide = (ok, fail) => fail({ name: 'UnknownError' });
    await rejected(f.backend.close(), 'NATIVE_ERROR'); eq(f.names(), ['set', 'show', 'hide']);
    eq(f.state().safeToShowMenu, false); eq(f.state().restoration.status, 'incomplete');
    delete f.handlers.hide; await f.backend.close(); eq(f.current.number, 1);
  });
  await test('background ownership loss never issues hidden or resumed mutation', async () => {
    const f = fixture(); await f.backend.open(3); f.visibility(true);
    await rejected(f.backend.close(), 'HIDDEN'); eq(f.names(), ['set', 'show']);
    f.visibility(false); await drain(); eq(f.names(), ['set', 'show']); eq(f.state().error.code, 'OWNERSHIP_LOST');
  });
  await test('source change during preparation is rejected and stale snapshot discarded', async () => {
    const f = fixture(); f.handlers.rect = ok => {
      f.current = { type: 'HDMI', number: 2 }; ok(['0px', '0px', '1920px', '1080px'], 'MAIN');
    };
    await rejected(f.backend.open(3), 'SOURCE_SUPERSEDED'); eq(f.names(), []);
    delete f.handlers.rect; await f.backend.open(3); await f.backend.close(); eq(f.current.number, 2);
  });
  await test('failed show cleans own state without inventing full rectangle restoration', async () => {
    const f = fixture(); f.handlers.show = (ok, fail) => fail({ name: 'UnknownError' });
    await rejected(f.backend.open(3), 'NATIVE_ERROR'); eq(f.names(), ['set', 'show', 'hide', 'set']);
    eq(f.current.number, 1); eq(f.state().restoration.status, 'complete'); eq(f.state().phase, 'error');
    eq(f.state().restoration.rectangleRestored, false);
  });
  await test('state subscriber copy cannot corrupt state or break callbacks', async () => {
    const f = fixture(); let count = 0;
    const unsubscribe = f.backend.subscribe(value => { count++; value.phase = 'fake'; value.sources.push({ number: 99 }); });
    await f.backend.discover(); eq(f.state().phase, 'idle'); yes(f.state().sources.every(s => s.number !== 99));
    unsubscribe(); const before = count; await f.backend.open(1); eq(count, before); await f.backend.dispose();
    await rejected(f.backend.open(1), 'DISPOSED');
  });
  await test('wake event refreshes real signal and source together, ignores event payload', async () => {
    const f = fixture();
    f.handlers.set = (value, ok) => { f.current = { ...value, signal: false }; ok(f.current, 'MAIN'); };
    await f.backend.open(3); eq(f.state().signal, false); eq(f.listenerCount(), 1);
    eq(f.calls.find(call => call.name === 'addListener').args[1], 'MAIN');
    let published = 0; const off = f.backend.subscribe(() => published++); const initial = published;
    f.current = { type: 'HDMI', number: 3, signal: true };
    f.emitResolution({ width: 999, height: 999, frequency: 999 });
    await f.advance(249); eq(f.state().signal, false);
    await f.advance(1); eq(f.state().signal, true); eq(f.state().sources.find(s => s.number === 3).signal, true);
    eq(f.state().resolution, { width: 3840, height: 2160, frequency: 60 }); eq(published, initial + 1);
    await f.advance(3000); eq(published, initial + 1); eq(f.names(), ['set', 'show']);
    off(); await f.backend.close(); eq(f.listenerCount(), 0);
  });
  await test('1Hz fallback detects unplug without events and preserves unknown', async () => {
    const f = fixture(); await f.backend.open(1);
    f.current = { type: 'HDMI', number: 1, signal: false };
    await f.advance(999); eq(f.state().signal, true);
    await f.advance(1); eq(f.state().signal, false); eq(f.state().sources[0].signal, false); eq(f.state().resolution, null);
    f.current.signal = null; await f.advance(1000); eq(f.state().signal, null); eq(f.state().sources[0].signal, null);
    delete f.current.signal; await f.advance(1000); eq(f.state().signal, null);
    f.current.signal = true; await f.advance(1000); eq(f.state().signal, true); await f.backend.close();
  });
  await test('missing or rejected resolution listener keeps read-only fallback', async () => {
    for (const mode of ['absent', 'throws']) {
      const f = fixture({ noListener: mode === 'absent' });
      if (mode === 'throws') f.handlers.addListener = () => { throw { name: 'NotSupportedError' }; };
      await f.backend.open(1); eq(f.listenerCount(), 0);
      f.current.signal = false; await f.advance(1000); eq(f.state().signal, false); eq(f.state().phase, 'playing');
      eq(f.names(), ['show']); await f.backend.close();
    }
  });
  await test('listener burst is bounded, wrong-window and unchanged events do not rerender', async () => {
    const f = fixture(); await f.backend.open(1);
    let published = 0; const off = f.backend.subscribe(() => published++);
    const start = published, reads = f.readCount();
    f.emitResolution({}, 'OTHER'); await f.advance(249); eq(f.readCount(), reads);
    for (let i = 0; i < 200; i++) f.emitResolution({});
    await f.advance(1); eq(f.readCount(), reads + 2); eq(published, start);
    for (let round = 0; round < 3; round++) {
      for (let i = 0; i < 200; i++) f.emitResolution({});
      await f.advance(249); eq(f.readCount(), reads + 2 + round * 2);
      await f.advance(1);
    }
    eq(f.readCount(), reads + 8); eq(published, start); eq(f.names(), ['show']); off(); await f.backend.close();
  });
  await test('getSource read failure becomes unknown and next poll recovers', async () => {
    const f = fixture(); await f.backend.open(1);
    f.handlers.getSource = () => { throw { name: 'UnknownError' }; };
    await f.advance(1000); eq(f.state().phase, 'playing'); eq(f.state().signal, null);
    eq(f.state().sources[0].signal, null); eq(f.state().resolution, null); eq(f.names(), ['show']);
    delete f.handlers.getSource; f.current.signal = false;
    await f.advance(1000); eq(f.state().signal, false); await f.backend.close();
  });
  await test('external takeover observed in foreground stops watches without any write', async () => {
    const f = fixture(); await f.backend.open(3); const stale = f.savedListeners()[0];
    f.current = { type: 'HDMI', number: 2, signal: true }; f.emitResolution({}); await f.advance(250);
    eq(f.state().error.code, 'SOURCE_SUPERSEDED'); eq(f.state().signal, null); eq(f.listenerCount(), 0);
    eq(f.names(), ['set', 'show']); const reads = f.readCount();
    stale({}, 'MAIN'); await f.advance(5000); eq(f.readCount(), reads); eq(f.names(), ['set', 'show']);
    await rejected(f.backend.close(), 'OWNERSHIP_LOST'); eq(f.names(), ['set', 'show']);
  });
  await test('source changing during resolution getter cannot publish wrong-source signal', async () => {
    const f = fixture(); await f.backend.open(1);
    f.handlers.resolution = () => { f.current = { type: 'HDMI', number: 2, signal: true }; return { width: 640, height: 480 }; };
    f.emitResolution({}); await f.advance(250);
    eq(f.state().error.code, 'SOURCE_SUPERSEDED'); eq(f.state().signal, null); eq(f.state().resolution, null);
    eq(f.names(), ['show']); eq(f.listenerCount(), 0);
  });
  await test('close cancels queued observations and old callback cannot affect new session', async () => {
    const f = fixture(); await f.backend.open(3); const stale = f.savedListeners()[0];
    f.emitResolution({}); await f.backend.close(); eq(f.listenerCount(), 0);
    const afterClose = f.readCount(); stale({}, 'MAIN'); await f.advance(2000); eq(f.readCount(), afterClose);
    await f.backend.open(1); const beforeStale = f.readCount();
    stale({}, 'MAIN'); await f.advance(249); eq(f.readCount(), beforeStale); eq(f.state().selectedPort, 1);
    const latest = f.savedListeners()[0]; await f.backend.dispose();
    const afterDispose = f.readCount(); latest({}, 'MAIN'); await f.advance(3000); eq(f.readCount(), afterDispose);
    eq(f.listenerCount(), 0);
  });
  await test('background cleanup prevents all observation reads, even from stale callbacks', async () => {
    const f = fixture(); await f.backend.open(1); const stale = f.savedListeners()[0];
    f.visibility(true); eq(f.listenerCount(), 0); const reads = f.readCount();
    stale({}, 'MAIN'); await f.advance(5000); eq(f.readCount(), reads); eq(f.names(), ['show']);
  });
  await test('same explicit-positive HDMI skips only redundant selection and keeps rollback', async () => {
    const f = fixture(); await f.backend.open(1);
    eq(f.names(), ['show']); await f.backend.close(); eq(f.names(), ['show', 'hide']); eq(f.current.number, 1);
    // Select another source once, then reopen that already-confirmed source.
    f.handlers.set = (value, ok) => { f.current = { ...value, signal: true }; ok(f.current, 'MAIN'); };
    await f.backend.open(3); await f.backend.open(3);
    eq(f.names(), ['show', 'hide', 'set', 'show', 'show']);
    await f.backend.close(); eq(f.names(), ['show', 'hide', 'set', 'show', 'show', 'hide', 'set']);
    eq(f.current.number, 1); eq(f.state().restoration.sourceRestored, true);
  });
  await test('unknown, lost, or other-type source never takes same-input fast path', async () => {
    for (const signal of [false, null, undefined]) {
      const f = fixture(); f.current.signal = signal; await f.backend.open(1);
      eq(f.names(), ['set', 'show']); await f.backend.close();
    }
    const f = fixture(); f.current = { type: 'TV', number: 1, signal: true }; await f.backend.open(1);
    eq(f.names(), ['set', 'show']); await f.backend.close(); eq(f.current.type, 'TV');
    eq(f.names(), ['set', 'show', 'hide', 'set']);
  });
  console.log(JSON.stringify({ ok: true, tests, assertions, deviceAccess: false, simulatedNativeAPI: true }));
}
main().catch(error => { console.error(error); process.exitCode = 1; });
