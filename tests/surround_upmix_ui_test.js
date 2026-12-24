'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const handlerStart = source.indexOf('function resetSurroundUpmixFailureState() {');
const statusStart = source.indexOf('\nfunction getSurroundUpmixStatus() {', handlerStart);
const setterStart = source.indexOf('function setSurroundUpmixEnabled(enabled) {', statusStart);
const stopStart = source.indexOf('\nfunction requestManualStreamStop() {', setterStart);

assert.ok(handlerStart >= 0 && statusStart > handlerStart &&
  setterStart > statusStart && stopStart > setterStart,
  'the upmix failure handler, status reader and setter must remain present');

const upmixFunctions = source.slice(handlerStart, stopStart);
const buttonState = {disabled: false, ariaDisabled: null, label: ''};
const snackbars = [];
const messageCalls = [];
const context = {
  surroundUpmixFailed: false,
  surroundUpmixFailureReason: null,
  surroundUpmixFailureDiagnostic: null,
  performanceStatsCollectionRequested: false,
  window: {
    _activeStreamingEngine: 'EMSS',
    MoonlightPlatformProbe: {
      getApplicationBackend: function() { return 'WASM'; }
    },
    ESPlusPlayerTransport: {
      getSurroundUpmixStatus: function() {
        return Promise.resolve({status: 'ok', payload: {status: 19}});
      }
    }
  },
  isNativeApplicationBackendRequired: function() {
    return context.window.MoonlightPlatformProbe.getApplicationBackend() === 'WMP';
  },
  t: function(key) { return key; },
  snackbarLog: function(message) { snackbars.push(message); },
  sendKeysMenuOption: function(id, label) { return {id: id, text: label, action: function() {}}; },
  sendMessage: function(name, args) {
    messageCalls.push({name: name, args: args});
    if (name === 'getSurroundUpmixStatus') return Promise.resolve(3);
    if (name === 'setSurroundUpmixEnabled') return Promise.resolve(true);
    return Promise.reject(new Error('Unexpected message: ' + name));
  },
  isPerformanceStatsOverlayVisible: function() { return false; },
  togglePerformanceStatsOverlay: function() {},
  console: {error: function() {}},
  $: function(selector) {
    assert.strictEqual(selector, '#streamMenuToggleSurroundUpmix');
    return {
      length: 1,
      prop: function(name, value) { buttonState[name] = value; return this; },
      attr: function(name, value) {
        if (name === 'aria-disabled') buttonState.ariaDisabled = value;
        else buttonState[name] = value;
        return this;
      },
      find: function() {
        return {text: function(value) { buttonState.label = value; }};
      }
    };
  },
  Promise: Promise,
  Number: Number
};

vm.createContext(context);
vm.runInContext(upmixFunctions, context, {filename: 'wasm/platform/index.js'});

function findUpmixOption(status, requestedAudioConfig) {
  var group = context.getStreamMenuOptions(status, requestedAudioConfig).filter(function(item) {
    return item.group === 'upmix';
  })[0];
  return group && group.option;
}

context.window._activeStreamingEngine = 'WEBAUDIO';
assert.strictEqual(findUpmixOption(3, '51Surround'), undefined,
  'Web Audio must not expose an upmix control that its decoder path cannot apply');
context.window._activeStreamingEngine = 'EMSS';
const emssOption = findUpmixOption(3, '51Surround');
assert.ok(emssOption,
  'EMSS must show the control for a host-negotiated multichannel session');
assert.strictEqual(emssOption.disabled, false,
  'EMSS enables the control when FFmpeg converts between multichannel layouts');
emssOption.action();
assert.ok(messageCalls.some(function(call) {
  return call.name === 'setSurroundUpmixEnabled' && call.args[0] === true;
}), 'the EMSS menu action must send the runtime upmix enable request');
const emssDisableOption = findUpmixOption(7, '51Surround');
assert.strictEqual(emssDisableOption.text, 'Disable surround upmix');
emssDisableOption.action();
assert.ok(messageCalls.some(function(call) {
  return call.name === 'setSurroundUpmixEnabled' && call.args[0] === false;
}), 'the EMSS menu action must also send the runtime upmix disable request');

const emssPassthroughOption = findUpmixOption(1, '51Surround');
assert.ok(emssPassthroughOption,
  'EMSS must show the control for multichannel host input even when audio is passed directly');
assert.strictEqual(emssPassthroughOption.disabled, true,
  'EMSS passthrough must leave the visible control disabled');
const emssDownmixOption = findUpmixOption(1, 'Stereo');
assert.ok(emssDownmixOption,
  'EMSS must keep the control visible when FFmpeg converts multichannel input to stereo');
assert.strictEqual(emssDownmixOption.disabled, true,
  'a conversion with fewer than six output channels must not enable the filter');
assert.strictEqual(findUpmixOption(0, '51Surround'), undefined,
  'EMSS must hide the control when the host sends fewer than six channels');

context.window._activeStreamingEngine = 'ESPLUSPLAYER';
const wmpAvailableOption = findUpmixOption(3, 'Unknown');
assert.ok(wmpAvailableOption,
  'WMP visibility must not be reconstructed from the requested output layout');
assert.strictEqual(wmpAvailableOption.disabled, false,
  'WMP enables the control for an active multichannel FFmpeg conversion');
const wmpPassthroughOption = findUpmixOption(1, '51Surround');
assert.ok(wmpPassthroughOption,
  'WMP must show the control for multichannel host input with direct passthrough');
assert.strictEqual(wmpPassthroughOption.disabled, true,
  'WMP passthrough must leave the visible control disabled');
assert.strictEqual(findUpmixOption(0, '51Surround'), undefined,
  'WMP must hide the control when the host sends fewer than six channels');

const availableOption = findUpmixOption(3, '51Surround');
assert.strictEqual(availableOption.disabled, false,
  'a supported and available upmix control starts enabled');
assert.ok(findUpmixOption(3, '71Surround'),
  'the host multichannel layout, not the requested output layout, controls visibility');

const terminalBitOption = findUpmixOption(19, '51Surround');
assert.strictEqual(terminalBitOption.disabled, true,
  'native status bit 16 makes the control terminal and disabled');
assert.strictEqual(terminalBitOption.text, 'Surround upmix unavailable');

context.handleSurroundUpmixFailure(4);
assert.strictEqual(context.surroundUpmixFailed, true,
  'the event sets terminal state for the current page/session');
assert.strictEqual(context.surroundUpmixFailureReason, 4);
assert.strictEqual(buttonState.disabled, true,
  'an already-open Stream Menu button is disabled immediately');
assert.strictEqual(buttonState.ariaDisabled, 'true');
assert.strictEqual(buttonState.label, 'Surround upmix unavailable');
assert.deepStrictEqual(snackbars, ['Surround upmix failed (4)']);

context.resetSurroundUpmixFailureState();
assert.strictEqual(context.surroundUpmixFailed, false,
  'a new WMP session clears the previous session terminal state');
assert.strictEqual(context.surroundUpmixFailureReason, null);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, null);

context.handleSurroundUpmixFailure(6, 138, -22);
assert.strictEqual(context.surroundUpmixFailureReason, 6);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, '6:138:-22');
assert.strictEqual(snackbars[1], 'Surround upmix failed (6:138:-22)',
  'structured diagnostic must be visible in the snackbar');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(6, 133, -22);
assert.strictEqual(context.surroundUpmixFailureDiagnostic, '6:133:-22');
assert.strictEqual(snackbars[2], 'Surround upmix failed (6:133:-22)',
  'an individual option-set stage is preserved in the snackbar');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(0);
assert.strictEqual(context.surroundUpmixFailureReason, 0,
  'a zero failure reason is retained as a valid numeric reason');
assert.strictEqual(snackbars[3], 'Surround upmix failed',
  'reason zero displays the translated failure message without a numeric suffix');

context.resetSurroundUpmixFailureState();
context.handleSurroundUpmixFailure(7);
assert.strictEqual(snackbars[4], 'Surround upmix failed (7)',
  'a non-zero failure reason remains visible in the translated message');
context.resetSurroundUpmixFailureState();


context.window._activeStreamingEngine = 'EMSS';
context.getSurroundUpmixStatus().then(function(status) {
  assert.strictEqual(status, 3,
    'EMSS status is read through the WASM message bridge');
  context.window._activeStreamingEngine = 'ESPLUSPLAYER';
  return context.getSurroundUpmixStatus();
}).then(function(status) {
  assert.strictEqual(status & 16, 16,
    'a native status response containing bit 16 persists terminal state');
  return context.setSurroundUpmixEnabled(true).then(function() {
    throw new Error('terminal upmix must reject new enable requests');
  }, function(error) {
    assert.ok(/failed for this session/.test(error.message));
  });
}).then(function() {
  console.log('PASS: terminal upmix status, open-menu disablement and request guard');
}).catch(function(error) {
  console.error(error);
  process.exitCode = 1;
});
