(function(global) {
  'use strict';
  var compatibilityState = 'OK';
  var compatibilityChannelCount = 0;
  var outputMode = null;
  var finalized = true;
  function publishState() {
    global.tvAudioCompatibilityState = compatibilityState;
    global.tvAudioCompatibilityChannelCount = compatibilityChannelCount;
    global.tvAudioOutputModeForSession = outputMode;
  }
  function getExpectedChannelCount(audioConfig) {
    if (audioConfig === '51Surround') return 6;
    if (audioConfig === '71Surround') return 8;
    return 0;
  }
  function beginSession(audioBackend, audioConfig) {
    compatibilityState = 'OK';
    compatibilityChannelCount = getExpectedChannelCount(audioConfig);
    outputMode = null;
    finalized = false;
    publishState();
    if (audioBackend === 'Disabled' || compatibilityChannelCount < 6) {
      finalized = true;
      return compatibilityState;
    }
    // AVOC and HDMI-switch exports are native-only on this firmware. No
    // speculative bridge, device-node access, or library probing is attempted.
    try {
      var tvAudioControl = global.tizen && global.tizen.tvaudiocontrol;
      if (!tvAudioControl || typeof tvAudioControl.getOutputMode !== 'function') {
        finalized = true;
        return compatibilityState;
      }
      var mode = tvAudioControl.getOutputMode();
      if (typeof mode === 'string' && mode.trim()) {
        outputMode = mode.trim().toUpperCase();
        if (outputMode === 'PCM') compatibilityState = 'WRONG';
      }
    } catch (error) {
      outputMode = null;
      compatibilityState = 'OK';
    }
    finalized = true;
    publishState();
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
  global.MoonlightTvAudioDiagnostics = {
    beginSession: beginSession,
    finalize: finalize,
    getState: getState
  };
  publishState();
})(window);
