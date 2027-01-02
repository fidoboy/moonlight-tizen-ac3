'use strict';

const assert = require('assert');
const childProcess = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const vm = require('vm');

const root = path.join(__dirname, '..');
const sourcePath = path.join(root, 'wasm/static/js/mdns-browser/main.js');
const minifierPath = path.join(root, 'tools/minify-web-js.sh');
const targetIp = '192.168.0.10';

function runDiscovery(source, debugMode) {
  const requests = [];
  const registeredHosts = Object.create(null);
  const logs = [];
  const fakeHost = {
    serverUid: 'sunshine-despacho-uid',
    hostname: 'Despacho',
    address: targetIp,
    localAddress: targetIp,
    externalIP: null,
    online: true,
    paired: false,
    httpPort: 47989,
    httpsPort: 47984,
    externalPort: 47989,
    _baseUrlHttp: 'http://' + targetIp + ':47989',
    _baseUrlHttps: 'https://' + targetIp + ':47984'
  };

  function NvHTTP(address) {
    this.address = address;
    this.httpPort = 47989;
    this.httpsPort = 47984;
  }
  NvHTTP.prototype.pollServer = function(callback) {
    callback(Object.assign({}, fakeHost));
  };

  const windowObject = {
    subnetScanAbortCtrl: null,
    subnetScanPromise: null,
    MoonlightPlatformProbe: null
  };
  const context = {
    window: windowObject,
    document: {
      getElementById: function(id) {
        var prefix = 'host-container-';
        var serverUid = id.indexOf(prefix) === 0 ? id.substring(prefix.length) : null;
        return serverUid && registeredHosts[serverUid] ? {} : null;
      }
    },
    initialHostStartupInProgress: false,
    DEBUG_MODE: debugMode,
    webapis: {network: {
      getIp: function() { return '192.168.0.41'; },
      getGateway: function() { return '192.168.0.1'; }
    }},
    hosts: registeredHosts,
    isInGame: false,
    myUniqueid: 'test-client-id',
    NvHTTP: NvHTTP,
    fetch: function(url) {
      const match = /^http:\/\/(\d+\.\d+\.\d+\.\d+):47989\/serverinfo$/.exec(url);
      assert.ok(match, 'scanner must probe the expected serverinfo endpoint');
      const ip = match[1];
      requests.push(ip);
      return Promise.resolve({
        ok: ip === targetIp,
        status: ip === targetIp ? 200 : 404
      });
    },
    addHostToGrid: function(host) {
      registeredHosts[host.serverUid] = host;
    },
    updateHostStatusIndicator: function() {},
    beginBackgroundPollingOfHost: function() {},
    saveHosts: function() { return Promise.resolve(); },
    console: {
      log: function() { logs.push(Array.from(arguments)); },
      info: function() { logs.push(Array.from(arguments)); },
      warn: function() { logs.push(Array.from(arguments)); },
      error: function() { logs.push(Array.from(arguments)); }
    },
    setTimeout: setTimeout,
    clearTimeout: clearTimeout,
    AbortController: AbortController,
    Date: Date,
    Promise: Promise,
    Object: Object,
    Array: Array,
    Math: Math,
    Number: Number,
    String: String,
    RegExp: RegExp
  };

  vm.runInNewContext(source, context, {filename: debugMode ? 'scanner-debug.js' : 'scanner-release.js'});
  return context.startSubnetScanner([], true).then(function(newHostCount) {
    return {
      newHostCount: newHostCount,
      targetProbeCount: requests.filter(function(ip) { return ip === targetIp; }).length,
      totalProbeCount: requests.length,
      registeredHost: registeredHosts[fakeHost.serverUid] || null,
      logs: logs
    };
  });
}

async function main() {
  const tempRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'moonlight-discovery-minify-'));
  try {
    const payload = path.join(tempRoot, 'payload');
    fs.mkdirSync(payload, {recursive: true});
    fs.copyFileSync(sourcePath, path.join(payload, 'mdns-browser-main.js'));

    // Use the exact production minification pipeline and pinned Terser version.
    childProcess.execFileSync('bash', [minifierPath, payload, 'release'], {stdio: 'inherit'});
    const originalSource = fs.readFileSync(sourcePath, 'utf8');
    const minifiedSource = fs.readFileSync(path.join(payload, 'mdns-browser-main.js'), 'utf8');

    const debugResult = await runDiscovery(originalSource, true);
    const releaseResult = await runDiscovery(minifiedSource, false);

    for (const [label, result] of [['DEBUG', debugResult], ['RELEASE', releaseResult]]) {
      if (result.newHostCount !== 1) {
        console.error(label + ' captured scanner logs:');
        result.logs.forEach(function(entry) { console.error.apply(console, entry); });
      }
      assert.strictEqual(result.newHostCount, 1, label + ' scan must report exactly one newly discovered host');
      assert.strictEqual(result.targetProbeCount, 1, label + ' scan must probe the target host exactly once');
      assert.ok(result.registeredHost, label + ' scan must register the discovered host');
      assert.strictEqual(result.registeredHost.hostname, 'Despacho', label + ' scan must register Despacho');
      assert.strictEqual(result.registeredHost.address, targetIp, label + ' scan must retain the target IPv4 address');
    }

    assert.strictEqual(releaseResult.totalProbeCount, debugResult.totalProbeCount,
      'DEBUG and RELEASE must probe the same number of candidate addresses');
    console.log('Initial host discovery behaves identically in DEBUG and Terser-minified RELEASE.');
    console.log('DEBUG:', JSON.stringify(debugResult));
    console.log('RELEASE:', JSON.stringify(releaseResult));
  } finally {
    fs.rmSync(tempRoot, {recursive: true, force: true});
  }
}

main().catch(function(error) {
  console.error(error && error.stack ? error.stack : error);
  process.exitCode = 1;
});
