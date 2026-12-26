(function(global) {
  'use strict';
  var compatibilityState = 'OK';
  var compatibilityChannelCount = 0;
  var outputMode = null;
  var sessionBackend = null;
  var finalized = true;
  var nativeQueryPromise = null;
  var nativeDiagnostics = null;
  var sessionToken = 0;

  function refreshPresentation() {
    try {
      if (typeof global.refreshTvAudioCompatibilityPresentation === 'function') {
        global.refreshTvAudioCompatibilityPresentation();
      }
    } catch (error) {}
  }
  function publishState() {
    global.tvAudioCompatibilityState = compatibilityState;
    global.tvAudioCompatibilityChannelCount = compatibilityChannelCount;
    global.tvAudioOutputModeForSession = outputMode;
    global.tvAudioNativeDiagnosticsForSession = nativeDiagnostics;
    refreshPresentation();
  }
  function getExpectedChannelCount(audioConfig) {
    if (audioConfig === '51Surround') return 6;
    if (audioConfig === '71Surround') return 8;
    return 0;
  }
  function markWrong() {
    if (finalized || compatibilityState === 'WRONG') return;
    compatibilityState = 'WRONG';
    publishState();
  }
  function applyNativeDiagnostics(payload, token) {
    if (token !== sessionToken || finalized || compatibilityState === 'WRONG' ||
        compatibilityChannelCount < 6 || !payload || typeof payload !== 'object') return;
    nativeDiagnostics = payload;
    var avocAudioFormat = Number(payload.avocAudioFormat);
    if (avocAudioFormat === 3) {
      markWrong();
      return;
    }
    if (avocAudioFormat === 7 && payload.passThroughAvailable === false) {
      markWrong();
      return;
    }
    if (compatibilityChannelCount >= 8 && payload.opticalOutputSelected === true) {
      markWrong();
      return;
    }
    publishState();
  }
  function runNativeDiagnostics() {
    if (finalized || compatibilityState === 'WRONG' ||
        compatibilityChannelCount < 6 || sessionBackend === 'Disabled') {
      return Promise.resolve(null);
    }
    if (nativeQueryPromise) return nativeQueryPromise;
    var token = sessionToken;
    var transport = global.ESPlusPlayerTransport;
    if (!transport || typeof transport.getTvAudioDiagnostics !== 'function') {
      return Promise.resolve(null);
    }
    var request;
    try { request = transport.getTvAudioDiagnostics(compatibilityChannelCount); }
    catch (error) { return Promise.resolve(null); }
    nativeQueryPromise = Promise.resolve(request).then(function(response) {
      if (token !== sessionToken || finalized || !response || response.status !== 'ok') return null;
      var payload = response.payload && typeof response.payload === 'object'
        ? response.payload : {};
      applyNativeDiagnostics(payload, token);
      return payload;
    }).catch(function() {
      return null;
    }).then(function(result) {
      if (token === sessionToken) nativeQueryPromise = null;
      return result;
    });
    return nativeQueryPromise;
  }
  function beginSession(audioBackend, audioConfig) {
    sessionToken++;
    compatibilityState = 'OK';
    compatibilityChannelCount = getExpectedChannelCount(audioConfig);
    outputMode = null;
    sessionBackend = typeof audioBackend === 'string' ? audioBackend : null;
    finalized = false;
    nativeQueryPromise = null;
    nativeDiagnostics = null;
    publishState();
    if (sessionBackend === 'Disabled' || compatibilityChannelCount < 6) {
      return compatibilityState;
    }
    try {
      var tvAudioControl = global.tizen && global.tizen.tvaudiocontrol;
      if (tvAudioControl && typeof tvAudioControl.getOutputMode === 'function') {
        var mode = tvAudioControl.getOutputMode();
        if (typeof mode === 'string' && mode.trim()) {
          outputMode = mode.trim().toUpperCase();
          if (outputMode === 'PCM') {
            markWrong();
            return compatibilityState;
          }
        }
      }
    } catch (error) {
      outputMode = null;
    }
    publishState();
    runNativeDiagnostics();
    return compatibilityState;
  }
  function finalize() {
    finalized = true;
    publishState();
    return compatibilityState;
  }
  function getState() {
    return compatibilityState === 'WRONG' ? 'WRONG' : 'OK';
  }
  global.tvAudioCompatibilityState = 'OK';
  global.tvAudioCompatibilityChannelCount = 0;
  global.tvAudioOutputModeForSession = null;
  global.tvAudioNativeDiagnosticsForSession = null;
  global.MoonlightTvAudioDiagnostics = {
    beginSession: beginSession,
    runNativeDiagnostics: runNativeDiagnostics,
    finalize: finalize,
    getState: getState
  };
  publishState();
})(window);
