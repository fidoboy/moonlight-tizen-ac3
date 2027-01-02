'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'),
  'utf8'
);

const updateStart = source.indexOf('function updateGameTitleOverflow(card)');
const observerStart = source.indexOf('function initializeGameTitleOverflowTracking()', updateStart);
assert.notStrictEqual(updateStart, -1, 'Game-title overflow updater must exist');
assert.notStrictEqual(observerStart, -1, 'Game-title mutation observer must exist');

const updater = source.slice(updateStart, observerStart);
assert.match(
  updater,
  /if \(title\.classList\.contains\('is-overflowing'\)\) \{\s*title\.classList\.remove\('is-overflowing'\);/,
  'Removing the overflow class must be conditional'
);
assert.match(
  updater,
  /if \(!title\.classList\.contains\('is-overflowing'\)\) \{\s*title\.classList\.add\('is-overflowing'\);/,
  'Adding the overflow class must be conditional'
);

const observerEnd = source.indexOf('\nfunction onWindowLoad()', observerStart);
const observer = source.slice(observerStart, observerEnd);
assert.match(
  observer,
  /record\.type === 'attributes'[\s\S]*?target\.classList\.contains\('game-text'\)[\s\S]*?return;/,
  'The observer must ignore title-class mutations produced by its own updater'
);

console.log('Game-title overflow observer feedback regression test passed.');
