'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/tv_audio_diagnostics.js'), 'utf8');
function run(audioBackend, audioConfig, outputMode, options) {
  options = options || {};
  let calls = 0;
  const windowObject = {};
  if (!options.missingApi) {
    windowObject.tizen = {tvaudiocontrol: {getOutputMode: function() {
      calls++;
      if (options.throwApi) throw new Error('simulated TV API failure');
      return outputMode;
    }}};
  }
  const context = {window: windowObject};
  vm.createContext(context);
  vm.runInContext(source, context, {filename: 'tv_audio_diagnostics.js'});
  const state = windowObject.MoonlightTvAudioDiagnostics.beginSession(audioBackend, audioConfig);
  return {
    state: state,
    channels: windowObject.tvAudioCompatibilityChannelCount,
    outputMode: windowObject.tvAudioOutputModeForSession,
    calls: calls,
    finalize: windowObject.MoonlightTvAudioDiagnostics.finalize,
    getState: windowObject.MoonlightTvAudioDiagnostics.getState
  };
}
let result = run('EMSS', '51Surround', 'PCM');
assert.strictEqual(result.state, 'WRONG');
assert.strictEqual(result.channels, 6);
assert.strictEqual(result.outputMode, 'PCM');
assert.strictEqual(result.getState(), 'WRONG');
assert.strictEqual(result.finalize(), 'WRONG');
result = run('ESPLUSPLAYER', '71Surround', 'PCM');
assert.strictEqual(result.state, 'WRONG');
assert.strictEqual(result.channels, 8);
result = run('EMSS', '51Surround', 'DOLBY');
assert.strictEqual(result.state, 'OK');
assert.strictEqual(result.outputMode, 'DOLBY');
result = run('ESPLUSPLAYER', '71Surround', 'DOLBY_DIGITAL_PLUS');
assert.strictEqual(result.state, 'OK');
result = run('EMSS', 'Stereo', 'PCM');
assert.strictEqual(result.state, 'OK');
assert.strictEqual(result.calls, 0);
result = run('Disabled', '51Surround', 'PCM');
assert.strictEqual(result.state, 'OK');
assert.strictEqual(result.calls, 0);
result = run('EMSS', '51Surround', null, {missingApi: true});
assert.strictEqual(result.state, 'OK');
assert.strictEqual(result.calls, 0);
result = run('EMSS', '51Surround', null, {throwApi: true});
assert.strictEqual(result.state, 'OK');
result = run('EMSS', '51Surround', '');
assert.strictEqual(result.state, 'OK');
result = run('EMSS', '51Surround', 'PCM');
assert.strictEqual(result.state, 'WRONG');
result = run('EMSS', 'Stereo', 'PCM');
assert.strictEqual(result.state, 'OK', 'each session must start from OK');
console.log('PASS: TV audio compatibility diagnostic is conservative and fail-safe');
