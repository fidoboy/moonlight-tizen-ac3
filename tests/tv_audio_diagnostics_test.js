'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/tv_audio_diagnostics.js'), 'utf8');

function create(audioBackend, audioConfig, outputMode, options) {
  options = options || {};
  let publicCalls = 0;
  let nativeCalls = 0;
  const nativeResolvers = [];
  const windowObject = {};
  if (!options.missingApi) {
    windowObject.tizen = {tvaudiocontrol: {getOutputMode: function() {
      publicCalls++;
      if (options.throwApi) throw new Error('simulated TV API failure');
      return outputMode;
    }}};
  }
  if (options.nativePayload !== undefined || options.nativeReject || options.nativePending) {
    windowObject.ESPlusPlayerTransport = {
      getTvAudioDiagnostics: function() {
        nativeCalls++;
        if (options.nativeReject) return Promise.reject(new Error('simulated native failure'));
        if (options.nativePending) {
          return new Promise(function(resolve) { nativeResolvers.push(resolve); });
        }
        return Promise.resolve({status: 'ok', payload: options.nativePayload || {}});
      }
    };
  }
  const context = {window: windowObject, Promise: Promise};
  vm.createContext(context);
  vm.runInContext(source, context, {filename: 'tv_audio_diagnostics.js'});
  const api = windowObject.MoonlightTvAudioDiagnostics;
  const state = api.beginSession(audioBackend, audioConfig);
  return {
    window: windowObject,
    api: api,
    state: state,
    publicCalls: publicCalls,
    nativeCalls: function() { return nativeCalls; },
    resolveNativeAt: function(index, value) { if (nativeResolvers[index]) nativeResolvers[index](value); }
  };
}

(async function() {
  let result = create('EMSS', '51Surround', 'PCM', {nativePayload:{avocAudioFormat:8}});
  assert.strictEqual(result.state, 'WRONG');
  assert.strictEqual(result.window.tvAudioCompatibilityChannelCount, 6);
  assert.strictEqual(result.window.tvAudioOutputModeForSession, 'PCM');
  assert.strictEqual(result.nativeCalls(), 0, 'public PCM mismatch short-circuits native probes');
  assert.strictEqual(result.api.finalize(), 'WRONG');

  result = create('EMSS', '51Surround', 'DOLBY', {nativePayload:{avocAudioFormat:3}});
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'WRONG', 'AVOC PCM is incompatible with multichannel');

  result = create('EMSS', '71Surround', 'DOLBY', {
    nativePayload:{avocAudioFormat:7,passThroughAvailable:false}
  });
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'WRONG', 'unavailable selected pass-through is incompatible');

  result = create('EMSS', '71Surround', 'DOLBY_DIGITAL_PLUS', {
    nativePayload:{avocAudioFormat:8,earcLinkActive:false,speakerSelection:1,
      tvSidAudioOutOptical:true,opticalOutputSelected:null}
  });
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'OK', 'unmapped route/earc values are inconclusive');

  result = create('EMSS', '71Surround', 'DOLBY', {
    nativePayload:{avocAudioFormat:8,opticalOutputSelected:true}
  });
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'WRONG', 'confirmed optical route cannot carry 7.1');

  result = create('EMSS', '51Surround', 'DOLBY', {
    nativePayload:{avocAudioFormat:8,opticalOutputSelected:true}
  });
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'OK', 'optical supports compressed 5.1');

  result = create('EMSS', '51Surround', 'DOLBY', {nativeReject:true});
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'OK', 'native failure is fail-safe');

  result = create('EMSS', '51Surround', null, {missingApi:true});
  assert.strictEqual(result.state, 'OK');
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'OK');

  result = create('EMSS', '51Surround', null, {throwApi:true});
  await result.api.runNativeDiagnostics();
  assert.strictEqual(result.api.getState(), 'OK');

  result = create('EMSS', 'Stereo', 'PCM', {nativePayload:{avocAudioFormat:3}});
  assert.strictEqual(result.state, 'OK');
  assert.strictEqual(result.nativeCalls(), 0);

  result = create('Disabled', '51Surround', 'PCM', {nativePayload:{avocAudioFormat:3}});
  assert.strictEqual(result.state, 'OK');
  assert.strictEqual(result.nativeCalls(), 0);

  result = create('EMSS', '71Surround', 'DOLBY', {nativePending:true});
  result.api.finalize();
  result.resolveNative({status:'ok',payload:{avocAudioFormat:3}});
  await Promise.resolve();
  await Promise.resolve();
  assert.strictEqual(result.api.getState(), 'OK', 'late native result cannot alter finalized state');

  result = create('EMSS', '51Surround', 'DOLBY', {nativePending:true});
  result.api.finalize();
  result.api.beginSession('EMSS', '51Surround');
  result.resolveNativeAt(0, {status:'ok',payload:{avocAudioFormat:3}});
  await Promise.resolve();
  await Promise.resolve();
  assert.strictEqual(result.api.getState(), 'OK', 'result from a previous session is ignored');
  result.resolveNativeAt(1, {status:'ok',payload:{avocAudioFormat:8}});
  await Promise.resolve();
  await Promise.resolve();
  assert.strictEqual(result.api.getState(), 'OK', 'new session remains valid after its own native result');
  console.log('PASS: TV audio diagnostics, native fallbacks and finalization');
})().catch(function(error) {
  console.error(error);
  process.exitCode = 1;
});
