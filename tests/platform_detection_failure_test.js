const assert = require('assert');
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const read = file => fs.readFileSync(path.join(root, file), 'utf8');
const common = read('wasm/platform/common.js');
const index = read('wasm/platform/index.js');
const splash = read('wasm/platform/launch_splash.js');
const html = read('wasm/index.html');
const css = read('wasm/static/css/style.css');

assert.ok(common.includes('window.MOONLIGHT_PLATFORM_DETECTION_FAILED = true;'),
  'a failed or missing backend probe must latch a terminal startup failure');
assert.ok(/if \(applicationBackend === null\) return;/.test(common),
  'the WASM runtime must not load when the backend is unknown');
assert.ok(/getDetectedApplicationBackend\(\) === 'WASM'\) attachWasmMessageBridge/.test(common),
  'the WASM message bridge must only attach for a confirmed WASM backend');
assert.ok(/if \(window\.MOONLIGHT_PLATFORM_DETECTION_FAILED === true\) \{[\s\S]{0,900}return;/.test(index),
  'normal UI listeners and startup services must be skipped after detection failure');
assert.ok(/showPlatformDetectionFailureDialog\(\);[\s\S]{0,80}return;/.test(index),
  'the startup preflight must show the fatal dialog and stop initialization');
assert.ok(splash.includes("splashHiddenEvent.initEvent('moonlight-launch-splash-hidden'"),
  'the fatal dialog must have a signal that fires only after the splash is removed');
assert.ok(/window\._normalLaunchSplashActive === true[\s\S]{0,450}moonlight-launch-splash-hidden/.test(index),
  'the fatal dialog must wait until the splash is fully hidden');
assert.ok(/if \(!_directSmartHubLaunch\) \{\s*document\.documentElement\.classList\.remove\('app-starting'\);/.test(index),
  'the normal interface must be visible behind the fatal dialog after the splash is gone');
const fatalDialog = html.split('id="platformDetectionFailureDialog"')[1].split('</dialog>')[0];
assert.ok(fatalDialog.includes('id="platformDetectionFailureExit"') &&
  !/data-i18n="(?:Cancel|Continue)"/.test(fatalDialog),
  'the fatal dialog must expose an exit action without a cancel/continue alternative');
assert.ok(/#platformDetectionFailureDialog\s*\{[^}]*top:\s*50%;[^}]*left:\s*50%;[^}]*transform:\s*translate\(-50%,\s*-50%\)/.test(css),
  'the fatal dialog must be centered in the viewport');

const locales = ['en-US', 'de-DE', 'es-ES', 'fr-FR', 'it-IT', 'pt-BR', 'ru-RU'];
const title = 'Platform detection failed';
const message = 'Moonlight could not determine the Tizen platform version. Normal application functions have been disabled to prevent compatibility issues. Please restart the application or update your TV firmware if the problem persists.';
locales.forEach(locale => {
  const translations = JSON.parse(read('wasm/static/locales/' + locale + '.json'));
  assert.ok(translations[title], 'missing platform-failure title translation for ' + locale);
  assert.ok(translations[message], 'missing platform-failure message translation for ' + locale);
});
console.log('Platform-detection failure path checks passed.');
