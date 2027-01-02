'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/navigation.js'),
  'utf8'
);

assert.ok(
  source.includes("new AudioContextConstructor({ sampleRate: 48000, latencyHint: 'interactive' })"),
  'The shared local UI audio context must request 48 kHz while retaining interactive latency'
);

const closeStart = source.indexOf('function closeActiveVisibleMenu(menuId)');
assert.notStrictEqual(closeStart, -1, 'Shared popup dismissal must exist');
const closeEnd = source.indexOf('// Handle the state of the IP address', closeStart);
assert.notStrictEqual(closeEnd, -1, 'Popup dismissal must end before IP field handling');
const closeImplementation = source.slice(closeStart, closeEnd);

assert.match(
  closeImplementation,
  /if \(navigationMenuClosePending\) return false/,
  'Re-entrant popup dismissal must not pop the navigation stack twice'
);
assert.match(
  closeImplementation,
  /Navigation\.pop\(\)/,
  'A successfully dismissed popup must remove its navigation view'
);
assert.match(
  closeImplementation,
  /function closePopupMenu\(id\) \{\s*return closeActiveVisibleMenu\(id\);\s*\}/,
  'Closing a named popup must not click its trigger and invoke a second pop'
);
assert.doesNotMatch(
  closeImplementation,
  /clickElement\(id\)/,
  'Popup dismissal must not activate the trigger click handler'
);

const focusStart = source.indexOf('function focusElement(target)');
const focusEnd = source.indexOf('// Safely remove focus', focusStart);
assert.notStrictEqual(focusStart, -1, 'Central focus helper must exist');
const focusImplementation = source.slice(focusStart, focusEnd);
assert.ok(
  focusImplementation.indexOf('if (!element)') < focusImplementation.indexOf('blurElement(previousActiveElement)'),
  'An unresolved focus target must not clear the existing focus'
);
assert.match(
  focusImplementation,
  /if \(previousActiveElement !== element\) \{\s*blurElement\(previousActiveElement\);/,
  'Focusing the already active element must not blur it first'
);

assert.match(
  source,
  /selectedPopupMenuContainer\.querySelectorAll\('\.mdl-menu__item\.' \+ hoveredClassName\)[\s\S]*?item\.classList\.remove\(hoveredClassName\)/,
  'Closing a popup must remove its selected-option highlight before another control receives focus'
);

assert.match(
  source,
  /const menu = document\.querySelector\('\.mouseEmulationStickMenu'\);\s*return menu \? menu\.children : \[\];/,
  'The mouse-stick menu view must tolerate a missing menu element'
);
const dialogSource = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/local_audio_test_dialog.js'),
  'utf8'
);
assert.match(
  dialogSource,
  /navigationView\.view\.index = 2;\s*Navigation\.push\(navigationView\);/,
  'Opening the sound-test dialog must still initialize Play as its default focus'
);
const navigationViewStart = dialogSource.indexOf('var navigationView = {');
const navigationViewEnd = dialogSource.indexOf('function prepareCodecMenuContainer()', navigationViewStart);
assert.notStrictEqual(navigationViewStart, -1, 'The sound-test navigation view must exist');
assert.notStrictEqual(navigationViewEnd, -1, 'The sound-test navigation view must end before menu setup');
const navigationViewSource = dialogSource.slice(navigationViewStart, navigationViewEnd);
const enterStart = navigationViewSource.indexOf('enter: function()');
const enterEnd = navigationViewSource.indexOf('leave: function()', enterStart);
assert.notStrictEqual(enterStart, -1, 'The sound-test navigation view must define enter()');
const enterImplementation = navigationViewSource.slice(enterStart, enterEnd);
assert.doesNotMatch(
  enterImplementation,
  /this\.view\.index\s*=/,
  'Re-entering the dialog after popup dismissal must preserve the previously focused control'
);
assert.match(
  enterImplementation,
  /focusCurrentOrFirstAvailable\(\)/,
  'Re-entering the dialog must restore focus to the preserved control'
);


console.log('Navigation popup dismissal and focus safety tests passed.');
