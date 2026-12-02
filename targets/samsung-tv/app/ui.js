/* CleanFrame Samsung frontend. ES5, official backend only; no audio/CEC writes. */
(function (window, document) {
  'use strict';
  var backend = window.CleanFrameTV;
  var cards = [document.getElementById('source-1'), document.getElementById('source-3')];
  var menu = document.getElementById('choices');
  var status = document.getElementById('menu-status');
  var hint = document.getElementById('source-hint');
  var notice = document.getElementById('video-notice');
  var noticeTitle = document.getElementById('notice-title');
  var noticeDetail = document.getElementById('notice-detail');
  var returnButton = document.getElementById('return-to-choices');
  var focus = 0;
  var state = { phase: 'discovering', supported: false, sources: [], selectedPort: null, error: null, safeToShowMenu: true };
  var operation = false;
  var closeRequested = false;
  var disposed = false;
  var unsubscribe = null;
  var hintTimer = null;
  var lastPhase = '';
  var lastPort = null;

  function source(port) {
    var entries = state.sources || [], index;
    for (index = 0; index < entries.length; index += 1) {
      if (entries[index].type === 'HDMI' && entries[index].number === port) { return entries[index]; }
    }
    return null;
  }
  function sourceName(port) { return port === 1 ? 'Apple TV' : 'Switch / Wii'; }
  function unsafeError() { return state.phase === 'error' && state.safeToShowMenu !== true; }
  function videoSurface() {
    return state.safeToShowMenu !== true;
  }
  function busy() { return operation || state.phase === 'opening' || state.phase === 'closing' || state.phase === 'discovering'; }
  function stopHint() {
    if (hintTimer !== null) { window.clearTimeout(hintTimer); hintTimer = null; }
    hint.hidden = true;
  }
  function focusCard(index, moveFocus) {
    focus = Math.max(0, Math.min(1, index));
    cards[0].className = 'source' + (focus === 0 ? ' is-focused' : '');
    cards[1].className = 'source' + (focus === 1 ? ' is-focused' : '');
    cards[0].tabIndex = focus === 0 ? 0 : -1;
    cards[1].tabIndex = focus === 1 ? 0 : -1;
    if (moveFocus && !cards[focus].disabled) { cards[focus].focus(); }
  }
  function showNotice(title, detail, canReturn) {
    noticeTitle.textContent = title;
    noticeDetail.textContent = detail;
    returnButton.hidden = !canReturn;
    returnButton.disabled = busy();
    notice.hidden = false;
    if (canReturn && !returnButton.disabled) { returnButton.focus(); }
  }
  function render(next) {
    if (disposed || !next) { return; }
    state = next;
    var video = videoSurface(), index, item, label, element;
    document.body.className = video ? 'is-video' : '';
    menu.setAttribute('aria-hidden', video ? 'true' : 'false');
    notice.hidden = true;
    for (index = 0; index < cards.length; index += 1) {
      item = source(index === 0 ? 1 : 3);
      element = document.getElementById(index === 0 ? 'status-1' : 'status-3');
      label = index === 0 ? 'HDMI 1' : 'HDMI 3';
      if (item && item.signal === true) { label = 'Signal verfügbar'; }
      else if (item && item.signal === false) { label = 'Kein HDMI-Signal'; }
      element.textContent = label;
      element.className = 'source-status' + (item && item.signal === true ? ' has-signal' : '');
      cards[index].disabled = busy() || !state.supported || !item || unsafeError();
    }
    status.className = 'menu-status' + (state.phase === 'error' ? ' is-error' : '');
    if (state.phase === 'discovering') { status.textContent = 'Quellen werden geprüft …'; }
    else if (!state.supported) { status.textContent = 'Die Quellenansicht ist auf diesem Gerät nicht verfügbar.'; }
    else if (state.phase === 'error') { status.textContent = 'Die Quelle konnte nicht geöffnet werden. Bitte erneut versuchen.'; }
    else { status.textContent = ''; }
    if (state.phase === 'opening') {
      stopHint();
      hint.textContent = sourceName(state.selectedPort) + ' · Wird geöffnet …';
      hint.hidden = false;
    } else if (state.phase === 'closing') {
      stopHint();
      showNotice('Quellenwahl wird geöffnet …', '', false);
    } else if (unsafeError()) {
      stopHint();
      showNotice('Rückkehr nicht bestätigt', 'Drücke Zurück, um die Quellenwahl erneut zu öffnen.', true);
    } else if (state.phase === 'playing') {
      item = source(state.selectedPort);
      if (item && item.signal === false) {
        stopHint();
        showNotice('Kein HDMI-Signal', sourceName(state.selectedPort) + ' · HDMI ' + state.selectedPort, true);
      } else if (lastPhase !== 'playing' || lastPort !== state.selectedPort) {
        stopHint();
        hint.textContent = sourceName(state.selectedPort) + ' · HDMI ' + state.selectedPort;
        hint.hidden = false;
        hintTimer = window.setTimeout(stopHint, 1800);
      }
    } else if (video) {
      stopHint();
      showNotice('Rückkehr nicht bestätigt', 'Drücke Zurück, um die Quellenwahl erneut zu öffnen.', true);
    } else {
      stopHint();
      focusCard(focus, true);
    }
    lastPhase = state.phase;
    lastPort = state.selectedPort;
    focusCard(focus, false);
  }
  function finish() { operation = false; if (!disposed) { render(backend.getState()); } }
  function invoke(method, argument) {
    if (disposed || operation || !backend || typeof backend[method] !== 'function') { return; }
    operation = true;
    try {
      var result = argument === undefined ? backend[method]() : backend[method](argument);
      if (result && typeof result.then === 'function') { result.then(finish, finish); }
      else { finish(); }
    } catch (error) { finish(); }
  }
  function openCard(index) {
    if (videoSurface() || busy() || cards[index].disabled) { return; }
    focusCard(index, true);
    invoke('open', index === 0 ? 1 : 3);
  }
  function back() {
    if (!backend || closeRequested || !videoSurface() || state.phase === 'closing') { return; }
    closeRequested = true;
    // close() also cancels an outstanding open; do not wait for its Promise.
    function closed() { closeRequested = false; finish(); }
    try { var result = backend.close(); if (result && result.then) { result.then(closed, closed); } else { closed(); } }
    catch (error) { closed(); }
  }
  function onKey(event) {
    var code = event.keyCode || event.which;
    // Home, power and all volume/mute keys belong to the platform.
    if (code === 10009 || code === 27) {
      event.preventDefault();
      if (!event.repeat) { back(); }
      return;
    }
    if (videoSurface() || busy()) { return; }
    if (code === 37 || code === 38 || code === 39 || code === 40) {
      event.preventDefault();
      focusCard(focus + ((code === 37 || code === 38) ? -1 : 1), true);
    } else if (code === 13) {
      event.preventDefault();
      if (!event.repeat) { openCard(focus); }
    }
  }
  function onVisibility() {
    if (!document.hidden || disposed || !backend) { return; }
    stopHint();
    // The backend owns rollback even if the web runtime is subsequently paused.
    back();
  }
  function onResume() {
    if (!document.hidden && !disposed && backend) { render(backend.getState()); }
  }
  function dispose() {
    if (disposed) { return; }
    disposed = true; stopHint();
    if (unsubscribe) { unsubscribe(); }
    document.removeEventListener('keydown', onKey, false);
    document.removeEventListener('visibilitychange', onVisibility, false);
    document.removeEventListener('visibilitychange', onResume, false);
    if (backend) { try { var result = backend.dispose(); if (result && result.then) { result.then(function () {}, function () {}); } } catch (error) {} }
  }
  cards[0].addEventListener('click', function () { openCard(0); }, false);
  cards[1].addEventListener('click', function () { openCard(1); }, false);
  cards[0].addEventListener('focus', function () { focusCard(0, false); }, false);
  cards[1].addEventListener('focus', function () { focusCard(1, false); }, false);
  returnButton.addEventListener('click', back, false);
  document.addEventListener('keydown', onKey, false);
  document.addEventListener('visibilitychange', onVisibility, false);
  document.addEventListener('visibilitychange', onResume, false);
  window.addEventListener('pagehide', dispose, false);
  if (!backend || typeof backend.subscribe !== 'function') {
    render({ phase: 'error', supported: false, sources: [], selectedPort: null, error: null, safeToShowMenu: true });
  } else {
    unsubscribe = backend.subscribe(render);
    invoke('discover');
  }
}(window, document));
