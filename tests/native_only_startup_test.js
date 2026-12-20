'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const platform = path.join(__dirname, '../wasm/platform');
const commonJs = fs.readFileSync(path.join(platform, 'common.js'), 'utf8');
const messagesJs = fs.readFileSync(path.join(platform, 'messages.js'), 'utf8');
const indexJs = fs.readFileSync(path.join(platform, 'index.js'), 'utf8');

function fixture(legacyPackage, wasm) {
  const scripts = [];
  const warnings = [];
  const window = { MOONLIGHT_TIZEN50: legacyPackage };
  const context = {
    window, WebAssembly: wasm,
    console: { log() {}, info() {}, warn(...args) { warnings.push(args); }, error() {} },
    document: {
      addEventListener() {},
      getElementById(id) { return id === 'canvas' ? { getContext() {} } : null; },
      createElement() { return {}; },
      body: { appendChild(script) { scripts.push(script); } }
    }
  };
  vm.createContext(context);
  vm.runInContext(commonJs, context);
  return { context, window, common: context.common, scripts, warnings };
}

const modern = fixture(false, WebAssembly);
assert.strictEqual(modern.common.configureNativeOnlyStartup('5.5'), false);
modern.common.domContentLoaded();
assert.strictEqual(modern.window.startNormalStartupWasm(), true);
assert.strictEqual(modern.scripts[0].src, 'moonlight-wasm.js');
assert.strictEqual(modern.window.startNormalStartupWasm(), true);
assert.strictEqual(modern.scripts.length, 1);
assert.strictEqual(fixture(false, WebAssembly).common.configureNativeOnlyStartup('5.0'), true);
assert.strictEqual(fixture(true, WebAssembly).window.MOONLIGHT_NATIVE_ONLY, true);
assert.strictEqual(fixture(false, { instantiate() {} }).window.WASM_COMPATIBILITY_FAILED, true);
assert.strictEqual(fixture(false, undefined).window.MOONLIGHT_NATIVE_ONLY, true);

function sliceBetween(source, from, to) {
  const start = source.indexOf(from);
  const end = source.indexOf(to, start);
  assert.ok(start >= 0 && end > start, from);
  return source.slice(start, end);
}

async function main() {
  const calls = [];
  const window = {
    MOONLIGHT_NATIVE_ONLY: true,
    atob: base64 => Buffer.from(base64, 'base64').toString('binary')
  };
  const ok = payload => ({ status: 'ok', payload });
  const transport = window.ESPlusPlayerTransport = {
    prepare() { calls.push('prepare'); return Promise.resolve(); },
    openUrl(url, ppk) {
      calls.push(['open_url', url, ppk]);
      return Promise.resolve(ok({ dataBase64: Buffer.from(url).toString('base64') }));
    },
    pair(...args) {
      calls.push(['pair', ...args]);
      return Promise.resolve(ok({ serverCertPem: 'test-certificate' }));
    },
    cancelRequest() { calls.push('cancel'); return Promise.resolve(ok({})); }
  };
  const context = vm.createContext({
    window, console: { warn() {} },
    _directSmartHubLaunch: false, isStartupHttpReady: false, myUniqueid: 'client',
    withOperationTimeout: operation => operation, STREAM_OPERATION_TIMEOUTS: { streamConnection: 1000 },
    initializeESPlusNativeHttp() { calls.push('http_init'); return Promise.resolve('credential'); },
    _base64ToArrayBuffer: base64 => Uint8Array.from(Buffer.from(base64, 'base64')).buffer
  });
  vm.runInContext(sliceBetween(indexJs, 'var nativeOnlyHttpInitialization = null;', 'function loadHTTPCerts()'), context);
  vm.runInContext(sliceBetween(indexJs, 'function getEffectiveStreamingEngine(', 'function saveStreamingEngine()'), context);
  vm.runInContext(sliceBetween(messagesJs, 'var _httpLock = Promise.resolve();', 'var sendMessage = function'), context);

  assert.strictEqual(context.getEffectiveStreamingEngine('EMSS'), 'ESPLUSPLAYER');
  assert.strictEqual(context.getEffectiveNativeAudioMode('EMSS_OPUS_HARDWARE'), 'WMP_DIRECT');
  assert.strictEqual(context.getEffectiveNativeAudioMode('DISABLED'), 'DISABLED');
  window.MOONLIGHT_NATIVE_ONLY = false;
  assert.strictEqual(context.getEffectiveStreamingEngine('EMSS'), 'EMSS');
  assert.strictEqual(context.getEffectiveNativeAudioMode('EMSS_OPUS_HARDWARE'), 'EMSS_OPUS_HARDWARE');
  window.MOONLIGHT_NATIVE_ONLY = true;

  const send = (method, args) => context.sendNativeOnlyMessage(method, args);
  assert.strictEqual(await send('openUrl', ['게임', 'pin', false]), '게임');
  const buffer = await send('openUrl', ['image', 'pin', true]);
  assert.strictEqual(Buffer.from(buffer).toString(), 'image');
  assert.strictEqual(await send('pair', ['7', 'pc', 47989, '0123']), 'test-certificate');
  assert.deepStrictEqual(calls.slice(0, 5), [
    'prepare', 'http_init', ['open_url', '게임', 'pin'], ['open_url', 'image', 'pin'],
    ['pair', 7, 'pc', 47989, '0123']
  ]);
  await assert.rejects(send('wakeOnLan', ['00:00:00:00:00:00']), /unavailable in native-only mode/);
  assert.strictEqual(await send('STUN', []), null);
  context.invalidateNativeOnlyHttp();
  await send('openUrl', ['next', null, false]);
  assert.deepStrictEqual(calls.slice(-3), ['prepare', 'http_init', ['open_url', 'next', null]]);

  let completeRequest;
  transport.openUrl = () => new Promise(resolve => { completeRequest = resolve; });
  const previous = send('openUrl', ['delayed', null, false]);
  const pairing = send('pair', ['7', 'pc', 47989, '1234']);
  const canceled = assert.rejects(pairing, error => error === -1);
  while (!completeRequest) await new Promise(resolve => setImmediate(resolve));
  await send('cancelRequest', []);
  completeRequest(ok({ dataBase64: '' }));
  await previous;
  await canceled;
  assert.strictEqual(calls.filter(call => Array.isArray(call) && call[0] === 'pair').length, 1);
  assert.strictEqual(calls[calls.length - 1], 'cancel');

  context.invalidateNativeOnlyHttp();
  transport.prepare = () => Promise.reject(new Error('service down'));
  await assert.rejects(context.ensureNativeOnlyHttpReady(), /service down/);
  transport.prepare = () => Promise.resolve();
  assert.strictEqual(await context.ensureNativeOnlyHttpReady(), 'credential');
}

main().then(() => console.log('Native-only startup and HTTP routing tests passed.'), error => {
  console.error(error);
  process.exitCode = 1;
});
