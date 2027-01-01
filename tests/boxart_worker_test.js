'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const utilsSource = fs.readFileSync(
  path.join(__dirname, '../wasm/static/js/utils.js'),
  'utf8'
);
const workerSource = fs.readFileSync(
  path.join(__dirname, '../wasm/static/js/boxart-worker.js'),
  'utf8'
);
const platformSource = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'),
  'utf8'
);
const serviceSource = fs.readFileSync(
  path.join(__dirname, '../res/service/service.js'),
  'utf8'
);

const utilsContext = vm.createContext({
  navigator: {},
  console: { log() {}, warn() {}, error() {} }
});
vm.runInContext(utilsSource, utilsContext);

assert.equal(
  utilsContext.getSmartHubPreviewFileName('server:uid', 42),
  'boxart-v3-server_uid-42.jpg',
  'Moonlight and Smart Hub must resolve the same host-scoped canonical JPEG filename'
);
assert.equal(utilsContext.BOX_ART_IMAGE_OPTIONS.aspectRatio, 43 / 55);
assert.equal(utilsContext.BOX_ART_IMAGE_OPTIONS.maxWidth, 430);
assert.equal(utilsContext.BOX_ART_IMAGE_OPTIONS.maxHeight, 550);
assert.match(utilsSource, /readAsDataURL\(new Blob\(\[cachedBlob\], \{ type: 'image\/jpeg' \}\)\)/,
  'A cache hit must load the canonical JPEG rather than the original PNG');
assert.match(utilsSource, /resolve\(reader\.result\);/,
  'The downloaded PNG must be returned without waiting for JPEG persistence');
assert.match(utilsSource, /new Worker\('static\/js\/boxart-worker\.js'\)/,
  'Modern devices must use the packaged image worker');
assert.match(utilsSource, /processBoxArtOnMainThread\(blob, appId\)/,
  'Older devices must retain a main-thread Canvas fallback');
assert.match(utilsSource, /savePreviewImage: function\(appId, jpegBlob, generation\)/,
  'Only the optimized JPEG Blob is persisted by the canonical cache writer');
assert.match(utilsSource, /filename\.startsWith\('boxart-'\).*filename\.endsWith\('\.jpg'\)/,
  'Clear-cache must remove canonical JPEG artwork');

assert.match(platformSource, /return 'boxart-v3-' \+ hostKey \+ '-' \+ appKey \+ '\.jpg';/,
  'Smart Hub must point at the same canonical filename');
assert.match(platformSource, /image_ratio: '2by3'/,
  'Smart Hub must keep its documented supported ratio while presenting the canonical artwork');
assert.match(serviceSource, /\(\?:boxart-v3\|preview-v2\)/,
  'The background service must serve canonical files after a TV restart');

async function testLegacyFeatureGate() {
  assert.equal(
    await utilsContext.getBoxArtWorker(),
    null,
    'Tizen 5/Chrome 63 without OffscreenCanvas must use the main-thread fallback'
  );
}

async function testWorkerPipeline() {
  const posted = [];
  const drawCalls = [];
  let canvasWidth = 0;
  let canvasHeight = 0;
  let bitmapCloseCount = 0;

  class FakeOffscreenCanvas {
    constructor(width, height) {
      canvasWidth = width;
      canvasHeight = height;
      this.width = width;
      this.height = height;
    }
    getContext() {
      return {
        drawImage() {
          drawCalls.push(Array.from(arguments));
        }
      };
    }
    convertToBlob(options) {
      assert.equal(options.type, 'image/jpeg');
      return Promise.resolve({ type: 'image/jpeg', size: 1024 });
    }
  }

  const fakeSelf = {
    postMessage(message) {
      posted.push(message);
    }
  };
  const fakeBitmap = {
    width: 1200,
    height: 1800,
    close() {
      bitmapCloseCount++;
    }
  };
  const workerContext = vm.createContext({
    self: fakeSelf,
    OffscreenCanvas: FakeOffscreenCanvas,
    createImageBitmap() {
      return Promise.resolve(fakeBitmap);
    }
  });
  vm.runInContext(workerSource, workerContext);

  const ready = posted.shift();
  assert.equal(ready.type, 'ready');
  assert.equal(ready.supported, true,
    'The worker must advertise support only when all required APIs exist');

  fakeSelf.onmessage({
    data: {
      type: 'process',
      id: 7,
      blob: { type: 'image/png', size: 50000 },
      options: utilsContext.BOX_ART_IMAGE_OPTIONS
    }
  });

  await new Promise(resolve => setImmediate(resolve));
  await new Promise(resolve => setImmediate(resolve));

  const result = posted.find(message => message.type === 'result');
  assert.ok(result, 'The worker must return the encoded JPEG');
  assert.equal(result.id, 7);
  assert.equal(result.blob.type, 'image/jpeg');
  assert.ok(result.blob.size <= utilsContext.BOX_ART_IMAGE_OPTIONS.maxFileSize);
  assert.equal(canvasWidth, 430, 'The canonical crop must fit the Moonlight card width at 2x');
  assert.equal(canvasHeight, 550, 'The canonical crop must fit the Moonlight card height at 2x');
  assert.ok(drawCalls.length > 0, 'The worker must draw the centered source crop');
  assert.equal(bitmapCloseCount, 1, 'The decoded bitmap must be released after encoding completes');
}

testLegacyFeatureGate().then(testWorkerPipeline).then(() => {
  console.log('Canonical box-art cache and Worker tests passed');
}).catch(error => {
  console.error(error);
  process.exitCode = 1;
});
