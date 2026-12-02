'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../app/ui.js'), 'utf8');
const html = fs.readFileSync(path.join(__dirname, '../app/index.html'), 'utf8');

function deferred() {
  let resolve;
  const promise = new Promise(value => { resolve = value; });
  return { promise, resolve };
}
function fixture(withBackend = true) {
  const listeners = {}, windowListeners = {}, elements = {}, timers = new Map();
  let timerId = 0, subscriber, current;
  const calls = [];
  const operations = [];
  const document = {
    hidden: false, body: { className: '' }, activeElement: null,
    addEventListener(name, callback) { (listeners[name] ||= []).push(callback); },
    removeEventListener(name, callback) { listeners[name] = (listeners[name] || []).filter(item => item !== callback); },
    getElementById(id) { return elements[id]; }
  };
  for (const id of ['source-1', 'source-3', 'choices', 'menu-status', 'source-hint',
    'sources', 'source-heading', 'help-select', 'help-open', 'video-notice', 'notice-title', 'notice-detail', 'return-to-choices', 'status-1', 'status-3']) {
    elements[id] = {
      id, className: '', textContent: '', hidden: false, disabled: false, tabIndex: 0,
      listeners: {}, attributes: {},
      setAttribute(name, value) { this.attributes[name] = value; },
      addEventListener(name, callback) { (this.listeners[name] ||= []).push(callback); },
      focus() { document.activeElement = this; for (const callback of this.listeners.focus || []) callback(); },
      click() { if (!this.disabled) for (const callback of this.listeners.click || []) callback(); }
    };
  }
  current = {
    phase: 'idle', supported: true, safeToShowMenu: true, selectedPort: null, error: null,
    sources: [{number: 1, type: 'HDMI', connected: true, signal: null},
      {number: 3, type: 'HDMI', connected: false, signal: null}]
  };
  function publish(patch) { current = {...current, ...patch}; if (subscriber) subscriber(current); }
  const backend = {
    getState() { return current; },
    subscribe(callback) { subscriber = callback; callback(current); return () => { subscriber = null; }; },
    discover() { calls.push(['discover']); return Promise.resolve(current); },
    open(port) {
      calls.push(['open', port]);
      const request = deferred(); operations.push(request);
      publish({phase: 'opening', safeToShowMenu: false, selectedPort: port});
      return request.promise;
    },
    close() {
      calls.push(['close']);
      const request = deferred(); operations.push(request);
      publish({phase: 'closing', safeToShowMenu: false});
      return request.promise;
    },
    cancel() { calls.push(['cancel']); return Promise.resolve(current); },
    dispose() { calls.push(['dispose']); return Promise.resolve(current); }
  };
  const window = {
    CleanFrameTV: withBackend ? backend : undefined,
    setTimeout(callback) { timers.set(++timerId, callback); return timerId; },
    clearTimeout(id) { timers.delete(id); },
    addEventListener(name, callback) { (windowListeners[name] ||= []).push(callback); }
  };
  vm.runInNewContext(source, {window, document}, {filename: 'ui.js'});
  function key(keyCode, repeat = false) {
    const event = {keyCode, repeat, prevented: false, preventDefault() { this.prevented = true; }};
    for (const callback of [...(listeners.keydown || [])]) callback(event);
    return event;
  }
  function visibility(hidden) {
    document.hidden = hidden;
    for (const callback of [...(listeners.visibilitychange || [])]) callback();
  }
  return {document, elements, calls, operations, backend, publish, key, visibility, windowListeners, timers};
}
async function settled() { await Promise.resolve(); await Promise.resolve(); }

test('only two real named HDMI choices; no audio/settings simulation controls', async () => {
  const app = fixture(); await settled();
  assert.deepEqual(app.calls, [['discover']]);
  assert.match(html, /Apple TV/); assert.match(html, /Switch \/ Wii/);
  assert.doesNotMatch(html, /HDMI 2|volume-slider|signal_on|Simulat/);
  assert.doesNotMatch(html, /<svg/);
  assert.equal(app.elements['source-1'].disabled, false);
  assert.equal(app.elements['source-3'].disabled, false);
});
test('unsupported browser stays an honest unavailable menu', () => {
  const app = fixture(false);
  assert.match(app.elements['menu-status'].textContent, /unavailable/);
  assert.equal(app.elements['source-1'].disabled, true);
  assert.equal(app.document.body.className, '');
});
test('right and enter select only HDMI3 and keep the video surface transparent', async () => {
  const app = fixture(); await settled();
  app.key(39); app.key(13); app.key(13);
  assert.deepEqual(app.calls, [['discover'], ['open', 3]]);
  assert.equal(app.document.body.className, 'is-video');
  assert.equal(app.elements.choices.attributes['aria-hidden'], 'true');
});
test('Back during pending open invokes official close without waiting for open', async () => {
  const app = fixture(); await settled();
  app.key(13); app.key(10009); app.key(10009);
  assert.deepEqual(app.calls, [['discover'], ['open', 1], ['close']]);
  assert.equal(app.document.body.className, 'is-video');
  app.publish({phase: 'idle', safeToShowMenu: true, selectedPort: null});
  app.operations[1].resolve(); await settled();
  assert.equal(app.document.body.className, '');
  app.operations[0].resolve(); await settled();
  assert.equal(app.document.body.className, '');
});
test('safeToShowMenu is authoritative even when error mayHaveApplied is false', async () => {
  const app = fixture(); await settled();
  app.publish({phase: 'error', safeToShowMenu: false, error: {mayHaveApplied: false}});
  assert.equal(app.document.body.className, 'is-video');
  assert.match(app.elements['notice-title'].textContent, /could not be confirmed/);
  app.elements['source-1'].click();
  assert.equal(app.calls.length, 1);
  app.key(27);
  assert.deepEqual(app.calls[1], ['close']);
});
test('actual false signal is displayed; unknown signal is never invented', async () => {
  const app = fixture(); await settled();
  assert.equal(app.elements['status-1'].textContent, 'HDMI 1');
  app.publish({phase: 'playing', safeToShowMenu: false, selectedPort: 3,
    sources: [{number: 3, type: 'HDMI', connected: false, signal: false}]});
  assert.equal(app.elements['notice-title'].textContent, 'No HDMI signal');
  assert.equal(app.document.activeElement.id, 'return-to-choices');
  app.publish({sources: [{number: 3, type: 'HDMI', connected: true, signal: null}]});
  assert.equal(app.elements['video-notice'].hidden, true);
});
test('Home, power, volume and mute keys stay with the native platform', async () => {
  const app = fixture(); await settled();
  for (const code of [10182, 102, 116, 447, 448, 449, 113, 114, 115]) {
    assert.equal(app.key(code).prevented, false);
  }
  assert.deepEqual(app.calls, [['discover']]);
});
test('source focus survives verified close and pointer selection uses HDMI1', async () => {
  const app = fixture(); await settled();
  app.key(39); app.key(13);
  app.publish({phase: 'playing', safeToShowMenu: false}); app.operations[0].resolve(); await settled();
  app.key(10009);
  app.publish({phase: 'idle', safeToShowMenu: true, selectedPort: null});
  app.operations[1].resolve(); await settled();
  assert.equal(app.document.activeElement.id, 'source-3');
  app.elements['source-1'].click();
  assert.deepEqual(app.calls.at(-1), ['open', 1]);
});
test('hidden app requests rollback; resume does not invent a successful close', async () => {
  const app = fixture(); await settled();
  app.publish({phase: 'playing', safeToShowMenu: false, selectedPort: 1});
  app.visibility(true); app.visibility(true); app.visibility(false);
  assert.deepEqual(app.calls, [['discover'], ['close']]);
  assert.equal(app.document.body.className, 'is-video');
});
test('page teardown disposes once and removes document handlers', async () => {
  const app = fixture(); await settled();
  for (const callback of app.windowListeners.pagehide) callback();
  for (const callback of app.windowListeners.pagehide) callback();
  app.key(13);
  assert.deepEqual(app.calls, [['discover'], ['dispose']]);
});
test('focus clamps at two sources and Enter repeats cannot open', async () => {
  const app = fixture(); await settled();
  app.key(37); app.key(39); app.key(39); app.key(13, true);
  assert.deepEqual(app.calls, [['discover']]);
  assert.equal(app.document.activeElement.id, 'source-3');
});
