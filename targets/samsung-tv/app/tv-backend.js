/* CleanFrame Samsung-TV target: real public Tizen APIs, no simulated AV.
 * MIT. ES5 syntax + native Promise (Tizen 6.5).
 * Required manifest privilege: http://tizen.org/privilege/tv.window.
 * VIDEOSOURCE needs no extra generic systeminfo privilege. No network/app.launch.
 * API/signatures: https://developer.samsung.com/smarttv/develop/api-references/tizen-web-device-api-references/tvwindow-api.html
 * Overlay: https://developer.samsung.com/smarttv/develop/guides/pip-picture-in-picture/showing-pip-overlays.html
 * MAIN is a window type, not a resolution capability. Fullscreen coordinates
 * use documented percentages, independent of the app's logical viewport.
 * SCREEN_POSITION is not a documented property used by this backend: actual
 * window geometry is captured by getRect(success,error,'px','MAIN').
 */
(function (root) {
  'use strict';
  var WINDOW = 'MAIN', FULLSCREEN = ['0%', '0%', '100%', '100%'], TIMEOUT = 6000;
  var listeners = [], rawSources = {}, snapshot = null, activeTask = null;
  var pendingNative = null, sourceTouched = false, windowTouched = false;
  var ownedPort = null, ownershipLost = false, recoveryScheduled = false, disposed = false;
  var observation = null, POLL_MS = 1000, EVENT_MIN_MS = 250;
  var state = {
    phase: 'idle', supported: false, simulated: false, sources: [], selectedPort: null,
    signal: null, resolution: null, windowRect: null, error: null,
    safeToShowMenu: true, restorationStatus: 'not-needed',
    restoration: { status: 'not-needed', sourceRestored: null, windowHidden: true,
      rectangleRestored: false, previousVisibilityKnown: false, previousRect: null }
  };

  function tv() { return root.tizen && root.tizen.tvwindow; }
  function sys() { return root.tizen && root.tizen.systeminfo; }
  function hidden() { return !!(root.document && root.document.hidden); }
  function supported() {
    var windowApi = tv(), systemApi = sys();
    return !!(windowApi && systemApi && typeof systemApi.getPropertyValue === 'function' &&
      ['getAvailableWindows', 'getSource', 'getRect', 'setSource', 'show', 'hide'].every(function (key) {
        return typeof windowApi[key] === 'function';
      }));
  }
  function snapshotState() {
    state.supported = supported();
    state.safeToShowMenu = ['idle', 'discovering', 'error'].indexOf(state.phase) >= 0 &&
      !windowTouched && !(pendingNative && pendingNative.mutating);
    state.restorationStatus = state.restoration.status;
    return JSON.parse(JSON.stringify(state));
  }
  function publish() {
    var value = snapshotState();
    listeners.slice().forEach(function (listener) {
      try { listener(JSON.parse(JSON.stringify(value))); } catch (ignored) { /* UI listener cannot break API cleanup. */ }
    });
  }
  function error(code, message, mayHaveApplied) {
    var value = new Error(message); value.code = code;
    value.mayHaveApplied = !!mayHaveApplied; return value;
  }
  function hasMutation() { return sourceTouched || windowTouched || !!(pendingNative && pendingNative.mutating); }
  function fault(value) {
    stopObservation();
    state.error = { code: value.code || 'NATIVE_ERROR', message: value.message || 'Die TV-Funktion ist fehlgeschlagen.',
      mayHaveApplied: !!value.mayHaveApplied || hasMutation() };
    state.phase = 'error'; publish();
  }
  function check(task) {
    if (task.cancelled) throw error('CANCELLED', 'Der Quellenwechsel wurde abgebrochen.', hasMutation());
    if (disposed) throw error('DISPOSED', 'Die TV-Steuerung ist beendet.', hasMutation());
    if (hidden()) throw error('HIDDEN', 'Die App ist nicht im Vordergrund.', hasMutation());
  }
  function requireReady() {
    if (disposed) throw error('DISPOSED', 'Die TV-Steuerung ist beendet.', hasMutation());
    if (!supported()) throw error('UNSUPPORTED', 'Diese Funktion ist nur in der Samsung-TV-App verfuegbar.', false);
    if (hidden()) throw error('HIDDEN', 'Die App ist nicht im Vordergrund.', hasMutation());
    if (pendingNative) throw error('NATIVE_PENDING', 'Eine native TV-Anfrage ist noch nicht abgeschlossen. Keine weitere Anfrage gesendet.', true);
  }
  function nativeError(value, label, mutating) {
    var name = value && value.name;
    if (name === 'SecurityError') return error('PERMISSION', 'Die erforderliche TV-Berechtigung fehlt (' + label + ').', mutating || hasMutation());
    if (name === 'NotSupportedError') return error('UNSUPPORTED', 'Der TV unterstuetzt diese Funktion nicht (' + label + ').', mutating || hasMutation());
    return error('NATIVE_ERROR', 'Die native TV-Anfrage ist fehlgeschlagen (' + label + ').', mutating || hasMutation());
  }
  // A native call can finish after its timeout. Recheck ownership before restoring.
  function lateRecovery() {
    if (recoveryScheduled || activeTask || hidden() || disposed || (!sourceTouched && !windowTouched)) return;
    recoveryScheduled = true;
    Promise.resolve().then(function () {
      recoveryScheduled = false;
      if (!activeTask && !pendingNative && !hidden() && !disposed) close().catch(function () {});
    });
  }
  /* A JS timeout does not cancel a TVWindow mutation. Retain the native slot
   * until its actual callback arrives; subsequent writes fail closed. A late
   * completion never starts the next step of an obsolete opening operation. */
  function invoke(label, mutating, start) {
    return new Promise(function (resolve, reject) {
      if (mutating && pendingNative) { reject(error('NATIVE_PENDING', 'Eine native TV-Anfrage ist noch offen.', true)); return; }
      var record = { label: label, mutating: mutating, timedOut: false, finished: false }, timer;
      if (mutating) pendingNative = record;
      function complete(ok, args) {
        if (record.finished) return;
        record.finished = true; root.clearTimeout(timer);
        if (pendingNative === record) pendingNative = null;
        if (record.timedOut) {
          if (ok && label === 'hide') { windowTouched = false; state.restoration.windowHidden = true; }
          publish();
          if (mutating) lateRecovery();
          return;
        }
        if (ok) resolve(args); else reject(nativeError(args[0], label, mutating));
      }
      timer = root.setTimeout(function () {
        if (record.finished) return;
        record.timedOut = true;
        reject(error('TIMEOUT', 'Der TV hat nicht rechtzeitig geantwortet (' + label + ').', mutating || hasMutation()));
      }, TIMEOUT);
      try {
        start(function () { complete(true, Array.prototype.slice.call(arguments)); },
          function (value) { complete(false, [value]); });
      } catch (value) { complete(false, [value]); }
    });
  }
  function identity(source) {
    return source && typeof source.type === 'string' && typeof source.number === 'number' &&
      isFinite(source.number) && Math.floor(source.number) === source.number && source.number >= 0
      ? { type: source.type, number: source.number } : null;
  }
  function same(a, b) { return !!(a && b && a.type === b.type && a.number === b.number); }
  function currentSource() {
    var source;
    try { source = tv().getSource(WINDOW); }
    catch (value) { throw nativeError(value, 'getSource', false); }
    if (!identity(source)) throw error('SOURCE_UNKNOWN', 'Die aktuelle TV-Quelle ist nicht lesbar.', hasMutation());
    return source;
  }
  function validRect(rect) {
    return Array.isArray(rect) && rect.length === 4 && rect.every(function (value, index) {
      if (typeof value !== 'string' || !/^\d+(?:\.\d+)?(?:px|%)?$/.test(value)) return false;
      return index < 2 ? parseFloat(value) >= 0 : parseFloat(value) > 0;
    });
  }
  function getSources(task) {
    check(task);
    return invoke('getAvailableWindows', false, function (ok, fail) { tv().getAvailableWindows(ok, fail); })
      .then(function (args) {
        check(task);
        if (!Array.isArray(args[0]) || args[0].indexOf(WINDOW) < 0)
          throw error('NO_MAIN_WINDOW', 'Der TV meldet kein nutzbares MAIN-Videofenster.', false);
        return invoke('VIDEOSOURCE', false, function (ok, fail) { sys().getPropertyValue('VIDEOSOURCE', ok, fail); });
      }).then(function (args) {
        check(task);
        var video = args[0], next = {}, raw = {};
        function record(source, connected) {
          var id = identity(source);
          if (!id || id.type !== 'HDMI' || (id.number !== 1 && id.number !== 3)) return;
          var key = String(id.number);
          if (!next[key] || connected) {
            next[key] = { number: id.number, type: 'HDMI', connected: !!connected, signal: null };
            raw[key] = source;
          }
        }
        if (!video || !Array.isArray(video.connected) || !Array.isArray(video.disconnected))
          throw error('SOURCE_LIST_INVALID', 'Der TV liefert keine vollstaendige Quellenliste.', false);
        video.disconnected.forEach(function (source) { record(source, false); });
        video.connected.forEach(function (source) { record(source, true); });
        rawSources = raw;
        state.sources = Object.keys(next).map(function (key) { return next[key]; }).sort(function (a, b) { return a.number - b.number; });
        /* Connected/disconnected lists describe connection presence, not a
         * verified signal. Only TVWindow's current-source signal can fill it. */
        try { updateSignal(currentSource()); } catch (ignored) {}
        publish(); return state.sources;
      });
  }
  function updateSignal(source) {
    var id = identity(source), signal = source && typeof source.signal === 'boolean' ? source.signal : null;
    state.sources.forEach(function (item) { if (id && same(item, id)) item.signal = signal; });
    if (id && id.type === 'HDMI' && id.number === state.selectedPort) state.signal = signal;
  }
  function readResolution() {
    if (typeof tv().getVideoResolution !== 'function') return null;
    try {
      var value = tv().getVideoResolution(WINDOW);
      if (value && typeof value.width === 'number' && isFinite(value.width) && value.width > 0 &&
          typeof value.height === 'number' && isFinite(value.height) && value.height > 0)
        return { width: value.width, height: value.height,
          frequency: typeof value.frequency === 'number' && isFinite(value.frequency) && value.frequency > 0 ? value.frequency : null };
    } catch (ignored) { /* Resolution is optional and is never signal proof. */ }
    return null;
  }
  function clock() {
    return root.performance && typeof root.performance.now === 'function' ? root.performance.now() : Date.now();
  }
  function observationValid(token) {
    return observation === token && !disposed && !hidden() && !ownershipLost && state.phase === 'playing' &&
      state.selectedPort === token.port && ownedPort === token.port;
  }
  function stopObservation() {
    var token = observation;
    observation = null; // Invalidate queued or reentrant callbacks before removal.
    if (!token) return;
    if (token.timer !== null) root.clearTimeout(token.timer);
    if (token.listener !== null) {
      try { tv().removeVideoResolutionChangeListener(token.listener); }
      catch (ignored) { /* A firmware removal failure cannot revive an old token. */ }
    }
  }
  function scheduleObservation(token, delay) {
    if (!observationValid(token)) return;
    var now = clock(), due = now + delay;
    // A listener storm cannot issue one native read for every callback. Clamp
    // the fallback-clock calculation so wall-clock changes cannot stall it.
    due = Math.max(due, now + Math.max(0, Math.min(EVENT_MIN_MS, token.lastRead + EVENT_MIN_MS - now)));
    if (token.timer !== null && token.due <= due) return;
    if (token.timer !== null) root.clearTimeout(token.timer);
    token.due = due;
    token.timer = root.setTimeout(function () {
      token.timer = null;
      if (!observationValid(token)) return;
      observe(token);
      scheduleObservation(token, POLL_MS);
    }, Math.max(0, due - now));
  }
  function observe(token) {
    if (!observationValid(token) || activeTask || pendingNative) return;
    token.lastRead = clock();
    var before = JSON.stringify([state.signal, state.sources, state.resolution]);
    var source, resolution = null;
    try {
      source = currentSource();
      if (!observationValid(token)) return;
      if (same(identity(source), { type: 'HDMI', number: token.port }) && source.signal === true) {
        resolution = readResolution();
        if (!observationValid(token)) return;
        // The resolution getter and a native event need not describe the same
        // instant. Recheck MAIN before publishing; never trust event payloads.
        source = currentSource();
      }
    } catch (ignored) {
      if (!observationValid(token)) return;
      source = { type: 'HDMI', number: token.port, signal: null };
    }
    if (!observationValid(token)) return;
    if (!same(identity(source), { type: 'HDMI', number: token.port })) {
      updateSignal({ type: 'HDMI', number: token.port, signal: null });
      updateSignal(source); state.resolution = null;
      ownershipLost = true; state.restoration.status = 'blocked';
      fault(error('SOURCE_SUPERSEDED', 'Die Quelle wurde ausserhalb dieser App geaendert. Keine fremde Ansicht wird veraendert.', true));
      return;
    }
    updateSignal(source);
    state.resolution = source.signal === true ? resolution : null;
    // Polling an unchanged source does not rerender the UI or refocus controls.
    if (JSON.stringify([state.signal, state.sources, state.resolution]) !== before) publish();
  }
  // Bind signal observations to the active selection so old callbacks cannot update it.
  function startObservation() {
    stopObservation();
    if (disposed || hidden() || ownershipLost || state.phase !== 'playing') return;
    var token = { port: state.selectedPort, timer: null, due: 0, listener: null, lastRead: clock() };
    observation = token;
    /* Public API since Tizen 2.4: callback(resolution, type), MAIN;
     * removeVideoResolutionChangeListener(listenerId). Resolution events are
     * hints, not reliable unplug notices. A 1Hz foreground read covers that.
     * https://developer.samsung.com/smarttv/develop/api-references/tizen-web-device-api-references/tvwindow-api.html */
    if (typeof tv().addVideoResolutionChangeListener === 'function' &&
        typeof tv().removeVideoResolutionChangeListener === 'function') {
      try {
        var id = tv().addVideoResolutionChangeListener(function (unusedResolution, type) {
          if (observationValid(token) && (type === undefined || type === WINDOW)) scheduleObservation(token, 0);
        }, WINDOW);
        if (typeof id === 'number' && isFinite(id) && Math.floor(id) === id && id >= 0) token.listener = id;
      } catch (ignored) { /* Optional listener can fail; bounded polling remains. */ }
    }
    scheduleObservation(token, POLL_MS);
  }
  function capture(task) {
    if (snapshot) return Promise.resolve();
    check(task);
    var source = currentSource();
    snapshot = { rawSource: source, source: identity(source), rect: null };
    state.restoration = { status: 'pending', sourceRestored: null, windowHidden: true,
      rectangleRestored: false, previousVisibilityKnown: false, previousRect: null };
    return invoke('getRect', false, function (ok, fail) { tv().getRect(ok, fail, 'px', WINDOW); })
      .then(function (args) {
        check(task);
        if ((args[1] === undefined || args[1] === WINDOW) && validRect(args[0])) {
          snapshot.rect = args[0].slice(); state.restoration.previousRect = args[0].slice();
        }
      }, function () {
        /* getRect is specified for a shown TV window. An unreadable prior
         * rectangle is allowed; do not invent previous visibility or geometry. */
        check(task);
      });
  }
  // Tizen can change the input outside the widget while the app owns a video window.
  function restore() {
    stopObservation();
    if (pendingNative) {
      state.restoration.status = 'blocked';
      return Promise.reject(error('NATIVE_PENDING', 'Eine native Aenderung ist noch offen; Wiederherstellung wartet auf den echten Callback.', true));
    }
    if (hidden()) {
      state.restoration.status = 'blocked';
      return Promise.reject(error('HIDDEN', 'Wiederherstellung ist erst im Vordergrund moeglich.', hasMutation()));
    }
    /* MAIN is shared with the TV. Never hide or overwrite a source after an
     * external takeover. A fresh read cannot make this check atomic with the
     * following native call, and cannot detect an external same-port choice. */
    try { verifyOwnership(); }
    catch (value) {
      state.restoration.status = 'blocked';
      state.restoration.sourceRestored = false;
      return Promise.reject(value);
    }
    state.phase = 'closing'; state.restoration.status = 'pending'; publish();
    var result = windowTouched ? invoke('hide', true, function (ok, fail) { tv().hide(ok, fail, WINDOW); }).then(function () {
      windowTouched = false; state.restoration.windowHidden = true;
    }) : Promise.resolve();
    return result.then(function () {
      if (!snapshot || !sourceTouched) { state.restoration.sourceRestored = null; return; }
      verifyOwnership();
      var source = currentSource();
      if (same(identity(source), snapshot.source)) { state.restoration.sourceRestored = true; sourceTouched = false; return; }
      if (ownershipLost || !same(identity(source), { type: 'HDMI', number: ownedPort })) {
        state.restoration.sourceRestored = false;
        throw error('SOURCE_SUPERSEDED', 'Die Quelle wurde ausserhalb dieser App geaendert. Keine fremde Auswahl ueberschrieben.', true);
      }
      return invoke('restoreSource', true, function (ok, fail) { tv().setSource(snapshot.rawSource, ok, fail, WINDOW); })
        .then(function () {
          if (!same(identity(currentSource()), snapshot.source)) throw error('RESTORE_UNCONFIRMED', 'Die urspruengliche Quelle wurde nicht bestaetigt.', true);
          sourceTouched = false; state.restoration.sourceRestored = true;
        });
    }).then(function () {
      /* No public getter exposes old visibility or Z position. Re-showing the
       * captured rectangle would create an unknown visible window. We only
       * promise own window hidden + original source restored/unchanged. */
      state.restoration.status = 'complete';
      state.phase = 'idle'; state.selectedPort = null; state.signal = null;
      state.windowRect = null; state.resolution = null; state.error = null;
      snapshot = null; ownedPort = null; ownershipLost = false; publish();
    }, function (value) {
      state.restoration.status = pendingNative || hidden() ? 'blocked' : 'incomplete';
      throw value;
    });
  }
  function verifyOwnership() {
    if (!sourceTouched && !windowTouched) return;
    if (ownershipLost)
      throw error('OWNERSHIP_LOST', 'Die App war im Hintergrund. Keine fremde Videoansicht wird veraendert.', true);
    var source = identity(currentSource());
    if (snapshot && !same(source, snapshot.source) && !same(source, { type: 'HDMI', number: ownedPort }))
      throw error('SOURCE_SUPERSEDED', 'Die Quelle wurde ausserhalb dieser App geaendert. Keine fremde Ansicht wird veraendert.', true);
  }
  function run(kind, body) {
    var token = { kind: kind, cancelled: false, promise: null };
    activeTask = token;
    token.promise = Promise.resolve().then(function () { return body(token); }).then(function () {
      activeTask = null;
      if (kind === 'open' && state.phase === 'playing') startObservation();
      publish(); return snapshotState();
    }, function (value) {
      function finish(finalError) {
        if (kind === 'open' && !hasMutation()) { snapshot = null; ownedPort = null; }
        activeTask = null; fault(finalError); return Promise.reject(finalError);
      }
      if (kind === 'open' && hasMutation() && !pendingNative && !hidden()) {
        return restore().then(function () { return finish(value); }, function (restoreError) { return finish(restoreError); });
      }
      return finish(value);
    });
    return token.promise;
  }
  function discover() {
    if (activeTask) return Promise.reject(error('BUSY', 'Eine TV-Anfrage wird bereits verarbeitet.', hasMutation()));
    try { requireReady(); } catch (value) { fault(value); return Promise.reject(value); }
    var previous = state.phase; state.error = null;
    if (previous !== 'playing') state.phase = 'discovering';
    var promise = run('discover', function (task) { return getSources(task).then(function () { state.phase = previous === 'playing' ? previous : 'idle'; }); });
    publish(); return promise;
  }
  function open(number) {
    if (number !== 1 && number !== 3) return Promise.reject(error('INVALID_PORT', 'Nur HDMI 1 und HDMI 3 sind vorgesehen.', false));
    if (activeTask) return Promise.reject(error('BUSY', 'Ein Quellenwechsel wird bereits verarbeitet.', hasMutation()));
    try { requireReady(); } catch (value) { fault(value); return Promise.reject(value); }
    if (state.restoration.status === 'incomplete' || state.restoration.status === 'blocked')
      return Promise.reject(error('RECOVERY_REQUIRED', 'Bitte zuerst die offene Wiederherstellung abschliessen.', true));
    stopObservation();
    state.phase = 'opening'; state.selectedPort = number; state.signal = null; state.error = null;
    var promise = run('open', function (task) {
      return getSources(task).then(function () {
        check(task);
        if (!rawSources[String(number)]) throw error('SOURCE_UNAVAILABLE', 'Der physische HDMI-Anschluss wird vom TV nicht gemeldet.', false);
        return capture(task);
      }).then(function () {
        check(task);
        var source = currentSource();
        if (!sourceTouched && !windowTouched && !same(identity(source), snapshot.source))
          throw error('SOURCE_SUPERSEDED', 'Die Quelle hat sich waehrend der Vorbereitung geaendert. Keine Aenderung gesendet.', false);
        verifyOwnership();
        ownedPort = number;
        // A fresh explicit positive signal on the requested MAIN input already
        // confirms the source. show() can display that current source directly.
        // Do not infer this from connected lists, resolution or a prior poll.
        // Keep any earlier sourceTouched flag so a multi-open session retains
        // its original rollback baseline; a first no-op needs no source write.
        if (same(identity(source), { type: 'HDMI', number: number }) && source.signal === true)
          return [source, WINDOW];
        sourceTouched = true;
        return invoke('setSource', true, function (ok, fail) { tv().setSource(rawSources[String(number)], ok, fail, WINDOW); });
      }).then(function (args) {
        check(task);
        if (!same(identity(args[0]), { type: 'HDMI', number: number }) || (args[1] !== undefined && args[1] !== WINDOW))
          throw error('SOURCE_UNCONFIRMED', 'Der native Callback bestaetigt nicht den angeforderten HDMI-Anschluss.', true);
        if (!same(identity(currentSource()), { type: 'HDMI', number: number }))
          throw error('SOURCE_SUPERSEDED', 'Die HDMI-Quelle wurde vor der Anzeige ausserhalb dieser App geaendert.', true);
        updateSignal(args[0]);
        windowTouched = true; state.restoration.windowHidden = false;
        return invoke('show', true, function (ok, fail) { tv().show(ok, fail, FULLSCREEN.slice(), WINDOW, 'BEHIND'); });
      }).then(function (args) {
        check(task);
        if (!validRect(args[0]) || (args[1] !== undefined && args[1] !== WINDOW))
          throw error('WINDOW_UNCONFIRMED', 'Der TV bestaetigt kein gueltiges Videofenster.', true);
        var source = currentSource();
        if (!same(identity(source), { type: 'HDMI', number: number }))
          throw error('SOURCE_SUPERSEDED', 'Die HDMI-Quelle hat sich waehrend des Oeffnens geaendert.', true);
        var resolution = source.signal === true ? readResolution() : null;
        source = currentSource();
        if (!same(identity(source), { type: 'HDMI', number: number }))
          throw error('SOURCE_SUPERSEDED', 'Die HDMI-Quelle hat sich waehrend der Bestaetigung geaendert.', true);
        state.windowRect = args[0].slice(); updateSignal(source);
        state.resolution = source.signal === true ? resolution : null;
        state.phase = 'playing'; state.error = null; state.restoration.status = 'pending';
      });
    });
    publish(); return promise;
  }
  function close() {
    stopObservation();
    if (activeTask) {
      if (activeTask.kind === 'close') return activeTask.promise;
      var prior = activeTask; prior.cancelled = true;
      state.phase = 'closing'; publish();
      return prior.promise.then(function () { return close(); }, function () { return close(); });
    }
    if (!sourceTouched && !windowTouched && !pendingNative) {
      snapshot = null; ownedPort = null; state.phase = 'idle'; state.selectedPort = null;
      state.error = null; state.restoration.status = 'not-needed'; publish(); return Promise.resolve(snapshotState());
    }
    try { requireReady(); } catch (value) { state.restoration.status = 'blocked'; fault(value); return Promise.reject(value); }
    return run('close', restore);
  }
  function visibilityChanged() {
    if (hidden()) {
      stopObservation();
      ownershipLost = true;
      if (activeTask) activeTask.cancelled = true;
      if (hasMutation()) { state.phase = 'closing'; state.restoration.status = 'blocked'; publish(); }
    } else if (hasMutation() && !activeTask && !disposed) {
      close().catch(function () {});
    }
  }
  function dispose() {
    stopObservation();
    return close().then(function (value) {
      disposed = true; listeners = [];
      if (root.document) root.document.removeEventListener('visibilitychange', visibilityChanged);
      return value;
    });
  }
  if (root.document) root.document.addEventListener('visibilitychange', visibilityChanged);
  root.CleanFrameTV = {
    getState: snapshotState,
    subscribe: function (listener) {
      if (typeof listener !== 'function') throw new TypeError('Expected state listener');
      listeners.push(listener); listener(snapshotState());
      return function () { listeners = listeners.filter(function (item) { return item !== listener; }); };
    },
    discover: discover, open: open, close: close, cancel: close, dispose: dispose
  };
}(window));
