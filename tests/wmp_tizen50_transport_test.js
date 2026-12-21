"use strict";
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const platform = path.join(__dirname, '../wasm/platform');
const commonSource = fs.readFileSync(path.join(platform, 'common.js'), 'utf8');
const transportSource = fs.readFileSync(path.join(platform, 'wmp_transport.js'), 'utf8');

async function verifyPlatform(version, legacy, delayedDetection = false) {
  const suffix = legacy ? 'Legacy' : '';
  const unusedSuffix = legacy ? '' : 'Legacy';
  const host = 'MoonLightS.WmpService' + suffix;
  const supervisor = 'MoonLightS.WmpSupervisor' + suffix;
  const unusedHost = 'MoonLightS.WmpService' + unusedSuffix;
  const unusedSupervisor = 'MoonLightS.WmpSupervisor' + unusedSuffix;
  const running = new Set([host, supervisor, unusedHost, unusedSupervisor]);
  const commands = [];
  const launches = [];
  const kills = [];
  const listeners = new Map();
  let nextListener = 0;
  const localPort = {
    addMessagePortListener(callback) {
      const id = ++nextListener;
      listeners.set(id, callback);
      return id;
    },
    removeMessagePortListener(id) {
      listeners.delete(id);
    }
  };
  const tizen = {
    systeminfo: {
      getCapability(name) {
        assert.strictEqual(name, 'http://tizen.org/feature/platform.version');
        if (delayedDetection) throw new Error('Initial capability unavailable');
        return version;
      }
    },
    application: {
      getAppsContext(callback) {
        callback(Array.from(running, appId => ({appId, id: appId})));
      },
      addAppStatusChangeListener(callback, appId) {
        assert.strictEqual(appId, host);
        return 1;
      },
      removeAppStatusChangeListener(id) {
        assert.strictEqual(id, 1);
      },
      launch(appId, callback) {
        assert([host, supervisor].includes(appId), 'must launch the selected platform pair');
        launches.push(appId);
        running.add(appId);
        callback();
      },
      kill(contextId, callback) {
        assert(!legacy, 'legacy host cleanup must not use partner-level appmanager.kill');
        assert([host, supervisor].includes(contextId));
        kills.push(contextId);
        running.delete(contextId);
        callback();
      }
    },
    messageport: {
      requestTrustedLocalMessagePort(name) {
        assert(['MoonlightWmpReply', 'MoonlightWmpLegacyStop'].includes(name));
        return localPort;
      },
      requestTrustedRemoteMessagePort(appId, name) {
        assert([host, supervisor].includes(appId), 'must address the selected platform pair');
        assert(running.has(appId), 'must address a running app');
        assert.strictEqual(name, appId === supervisor
          ? 'MoonlightWmpSupervisorControl' : 'MoonlightWmpControl');
        return {
          isTrusted: true,
          sendMessage(items, replyPort) {
            assert.strictEqual(replyPort, localPort);
            const request = Object.fromEntries(items.map(item => [item.key, item.value]));
            commands.push([appId, request.command]);
            if (appId === supervisor) {
              assert.strictEqual(request.protocol, 'moonlight-wmp-supervisor/1');
              assert.strictEqual(request.command, 'shutdown');
              running.delete(appId);
              return;
            }
            assert.strictEqual(request.protocol, 'moonlight-wmp/1');
            if (request.command === 'release_session') running.delete(appId);

            const reply = Object.entries({
              protocol: request.protocol,
              type: 'response',
              id: request.id,
              status: 'ok',
              payload: '{}'
            }).map(([key, value]) => ({key, value}));
            const untrustedReply = reply.map(item => item.key === 'status'
              ? {key: 'status', value: 'error'} : item);
            for (const callback of Array.from(listeners.values())) {
              callback(untrustedReply, {appId, isTrusted: false});
              callback(untrustedReply, {appId: 'unrelated.app', isTrusted: true});
              callback(reply, {appId, isTrusted: true});
            }
          }
        };
      }
    }
  };
  const window = { tizen, setTimeout, clearTimeout, addEventListener() {}, console };
  const context = vm.createContext({
    window, tizen, WebAssembly, DEBUG_MODE: false,
    document: { addEventListener() {} }
  });
  vm.runInContext(commonSource, context);
  vm.runInContext(transportSource, context);
  if (delayedDetection) {
    context.common.configureNativeOnlyStartup(version);
  }
  assert.strictEqual(window.MOONLIGHT_LEGACY_HOST, legacy);

  const transport = window.ESPlusPlayerTransport;
  const connection = await transport.connect();
  assert.strictEqual(connection.serviceAppId, host);
  assert.deepStrictEqual(launches, [supervisor, host]);
  assert.strictEqual(await transport.abortPreparedStartup(), true);
  if (legacy) {
    const expectedShutdown = [
      [supervisor, 'shutdown'],
      [host, 'stop_session'],
      [host, 'release_session']
    ];
    assert.deepStrictEqual(commands, expectedShutdown.concat(expectedShutdown));
    assert.strictEqual(kills.length, 0);
  } else {
    assert.deepStrictEqual(kills, [supervisor, host, supervisor, host]);
    assert.strictEqual(commands.length, 0);
  }
  assert.deepStrictEqual(running, new Set([unusedHost, unusedSupervisor]));
  assert.strictEqual(listeners.size, 0);
}

(async function() {
  await verifyPlatform('5.0', true);
  await verifyPlatform('5.5', true);
  await verifyPlatform('5.0', true, true);
  await verifyPlatform('6.0', false);
  await verifyPlatform('6.5', false);
  await verifyPlatform('10.0', false);
  console.log('Unified WGT host selection and trusted shutdown tests passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
