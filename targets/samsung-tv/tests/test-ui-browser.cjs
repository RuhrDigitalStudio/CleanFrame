'use strict';
/* Local Chromium + mock native APIs only. No TV endpoint or network requests. */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {chromium} = require('playwright');

const app = path.resolve(process.env.CLEANFRAME_APP_DIR || path.join(__dirname, '../app'));
const german = process.env.CLEANFRAME_TEST_LANGUAGE === 'de';
const noSignal = german ? 'Kein HDMI-Signal' : 'No HDMI signal';
const signalAvailable = german ? 'Signal verfügbar' : 'Signal available';
const evidence = path.resolve(process.argv[2] || path.join(__dirname, '.local/browser-qa'));
fs.mkdirSync(evidence, {recursive: true});

function nativeFixture() {
  var active = {type: 'HDMI', number: 1, signal: true};
  var calls = [];
  var resolutionCallback = null;
  window.__nativeCalls = calls;
  window.__setNativeSignal = function (value, emitEvent) {
    active.signal = value;
    if (emitEvent && resolutionCallback) resolutionCallback({width: 999, height: 999, frequency: 999}, 'MAIN');
  };
  window.__windowShown = false;
  function later(fn) { setTimeout(fn, 0); }
  window.tizen = {
    systeminfo: {
      getCapability: function () { return true; },
      getPropertyValue: function (name, success, failure) {
        calls.push(['systeminfo', name]);
        if (name === 'VIDEOSOURCE') {
          later(function () { success({connected: [
            {type: 'HDMI', number: 2, signal: null},
            {type: 'HDMI', number: 1, signal: null}],
            disconnected: [{type: 'HDMI', number: 3, signal: null}]}); });
        } else { later(function () { if (failure) failure({name: 'NotSupportedError'}); }); }
      }
    },
    tvwindow: {
      getAvailableWindows: function (success) { later(function () { success(['MAIN']); }); },
      getSource: function () { calls.push(['getSource']); return {...active}; },
      setSource: function (source, success) {
        calls.push(['setSource', source.number]);
        active = {type: 'HDMI', number: source.number, signal: source.number === 1};
        later(function () { success({...active}, 'MAIN'); });
      },
      getRect: function (success) { calls.push(['getRect']); later(function () { success(['0px', '0px', '1920px', '1080px'], 'MAIN'); }); },
      show: function (success, failure, rectangle, type, zPosition) {
        calls.push(['show', rectangle, type, zPosition]); window.__windowShown = true;
        later(function () { success(rectangle || ['0', '0', '100%', '100%'], 'MAIN'); });
      },
      hide: function (success) {
        calls.push(['hide']); window.__windowShown = false;
        later(function () { success(); });
      },
      getVideoResolution: function () { return {width: 3840, height: 2160, frequency: 60}; },
      addVideoResolutionChangeListener: function (callback) { resolutionCallback = callback; return 0; },
      removeVideoResolutionChangeListener: function () { resolutionCallback = null; }
    }
  };
}

async function main() {
  const browser = await chromium.launch({headless: true, channel: 'chromium-headless-shell'});
  let checks = 0;
  const errors = [];
  try {
    for (const viewport of [{width: 1920, height: 1080}, {width: 1280, height: 720}]) {
      const page = await browser.newPage({viewport});
      page.on('pageerror', error => errors.push(error.message));
      await page.route(/^https?:\/\//, route => route.abort());
      await page.addInitScript(nativeFixture);
      await page.goto(pathToFileURL(path.join(app, 'index.html')).href);
      await page.waitForFunction(() => window.CleanFrameTV &&
        window.CleanFrameTV.getState().phase === 'idle' && !document.getElementById('source-1').disabled);
      assert.equal(await page.locator('.source').count(), 2); checks++;
      assert.deepEqual(await page.locator('.source').evaluateAll(nodes => nodes.map(node => node.getAttribute('data-port'))), ['1', '3']); checks++;
      await page.waitForFunction(() => Array.from(document.querySelectorAll('.source-art img')).every(image => image.complete && image.naturalWidth > 0));
      assert.equal(await page.locator('.source-art img').count(), 2); checks++;
      assert.equal(await page.locator('svg').count(), 0); checks++;
      const geometry = await page.locator('.source').evaluateAll(nodes => nodes.map(node => {
        const rect = node.getBoundingClientRect();
        return {x: rect.x, y: rect.y, right: rect.right, bottom: rect.bottom};
      }));
      for (const box of geometry) {
        assert.ok(box.x >= 0 && box.y >= 0 && box.right <= viewport.width && box.bottom <= viewport.height); checks++;
      }
      assert.equal(await page.evaluate(() => document.documentElement.scrollWidth > window.innerWidth ||
        document.documentElement.scrollHeight > window.innerHeight), false); checks++;
      await page.screenshot({path: path.join(evidence, 'choices-' + viewport.width + '.png')});
      await page.keyboard.press('ArrowRight');
      assert.equal(await page.evaluate(() => document.activeElement.id), 'source-3'); checks++;
      await page.keyboard.press('Enter');
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'playing');
      assert.equal(await page.evaluate(() => window.CleanFrameTV.getState().selectedPort), 3); checks++;
      assert.equal(await page.locator('#choices').isVisible(), false); checks++;
      assert.equal(await page.evaluate(() => getComputedStyle(document.body).backgroundColor), 'rgba(0, 0, 0, 0)'); checks++;
      assert.equal(await page.locator('#notice-title').textContent(), noSignal); checks++;
      await page.screenshot({path: path.join(evidence, 'no-signal-' + viewport.width + '.png')});
      const writesBefore = await page.evaluate(() => window.__nativeCalls.filter(call => ['setSource', 'show', 'hide'].includes(call[0])).length);
      // The physical source wakes after open: the real backend listener reads
      // MAIN afresh and the no-signal overlay must disappear without a write.
      await page.evaluate(() => window.__setNativeSignal(true, true));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === true && document.getElementById('video-notice').hidden);
      assert.equal(await page.locator('#status-3').textContent(), signalAvailable); checks++;
      assert.equal(await page.evaluate(() => window.CleanFrameTV.getState().selectedPort), 3); checks++;
      assert.equal(await page.evaluate(() => window.__nativeCalls.filter(call => ['setSource', 'show', 'hide'].includes(call[0])).length), writesBefore); checks++;
      // No resolution event on unplug: the bounded foreground poll still
      // restores the notice. Null is unknown and must remove the false notice.
      await page.evaluate(() => window.__setNativeSignal(false, false));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === false && !document.getElementById('video-notice').hidden);
      assert.equal(await page.locator('#notice-title').textContent(), noSignal); checks++;
      await page.evaluate(() => window.__setNativeSignal(null, true));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === null && document.getElementById('video-notice').hidden);
      assert.equal(await page.locator('#status-3').textContent(), 'HDMI 3'); checks++;
      await page.evaluate(() => window.__setNativeSignal(false, true));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === false && !document.getElementById('video-notice').hidden);
      await page.keyboard.press('Escape');
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'idle' &&
        document.getElementById('choices').getAttribute('aria-hidden') === 'false');
      assert.equal(await page.evaluate(() => document.activeElement.id), 'source-3'); checks++;
      assert.equal(await page.evaluate(() => window.__windowShown), false); checks++;
      assert.ok(await page.evaluate(() => window.__nativeCalls.some(call => call[0] === 'setSource' && call[1] === 1))); checks++;
      assert.equal(await page.evaluate(() => window.__nativeCalls.some(call => /volume|mute|cec/i.test(call[0]))), false); checks++;
      await page.keyboard.press('ArrowLeft');
      await page.keyboard.press('Enter');
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'playing' &&
        window.CleanFrameTV.getState().selectedPort === 1);
      assert.equal(await page.locator('#video-notice').isVisible(), false); checks++;
      await page.evaluate(() => window.__setNativeSignal(false, true));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === false && !document.getElementById('video-notice').hidden);
      assert.equal(await page.locator('#notice-title').textContent(), noSignal); checks++;
      await page.evaluate(() => window.__setNativeSignal(true, false));
      await page.waitForFunction(() => window.CleanFrameTV.getState().signal === true && document.getElementById('video-notice').hidden);
      assert.equal(await page.locator('#status-1').textContent(), signalAvailable); checks++;
      await page.screenshot({path: path.join(evidence, 'playing-transparent-' + viewport.width + '.png'), omitBackground: true});
      // The Samsung Back key is keyCode10009, distinct from desktop Escape.
      await page.evaluate(() => document.dispatchEvent(new KeyboardEvent('keydown', {keyCode: 10009, bubbles: true, cancelable: true})));
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'idle');
      assert.equal(await page.locator('#choices').isVisible(), true); checks++;
      await page.keyboard.press('ArrowRight');
      await page.keyboard.press('Enter');
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'playing' &&
        !document.getElementById('return-to-choices').disabled);
      assert.equal(await page.evaluate(() => document.activeElement.id), 'return-to-choices'); checks++;
      await page.keyboard.press('Enter');
      await page.waitForFunction(() => window.CleanFrameTV.getState().phase === 'idle');
      assert.equal(await page.locator('#choices').isVisible(), true); checks++;
      await page.close();
    }
    const unsupported = await browser.newPage({viewport: {width: 1280, height: 720}});
    unsupported.on('pageerror', error => errors.push(error.message));
    await unsupported.route(/^https?:\/\//, route => route.abort());
    await unsupported.goto(pathToFileURL(path.join(app, 'index.html')).href);
    await unsupported.waitForFunction(() => document.getElementById('source-1').disabled);
    assert.match(await unsupported.locator('#menu-status').textContent(), german ? /nicht verfügbar/ : /unavailable/); checks++;
    assert.equal(await unsupported.locator('html').getAttribute('lang'), german ? 'de' : 'en'); checks++;
    assert.equal(await unsupported.locator('#source-heading').textContent(), german ? 'Quellen' : 'Sources'); checks++;
    assert.equal(await unsupported.locator('#help-select').textContent(), german ? 'Auswählen' : 'Select'); checks++;
    assert.equal(await unsupported.locator('#choices').isVisible(), true); checks++;
    await unsupported.close();
    assert.deepEqual(errors, []); checks++;
    const report = {passed: true, checks, errors, real_backend: true, native_api_mocked: true,
      tv_contact: false, viewports: [1920, 1280], screenshots: fs.readdirSync(evidence).filter(name => name.endsWith('.png'))};
    fs.writeFileSync(path.join(evidence, 'result.json'), JSON.stringify(report, null, 2) + '\n');
    console.log(JSON.stringify(report));
  } finally { await browser.close(); }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
