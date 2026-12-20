'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const host = 'org.fidoboy.moonlight.host.WmpService';
const supervisor = 'org.fidoboy.moonlight.host.WmpSupervisor';
const running = new Set([host, supervisor]);
const commands = [];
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
  application: {
    getAppsContext(callback) {
      callback(Array.from(running, appId => ({appId, id: appId})));
    },
    kill() {
      assert.fail('legacy host cleanup must not use partner-level appmanager.kill');
    }
  },
  messageport: {
    requestTrustedLocalMessagePort(name) {
      assert.strictEqual(name, 'MoonlightWmpLegacyStop');
      return localPort;
    },
    requestTrustedRemoteMessagePort(appId, name) {
      assert(running.has(appId), 'shutdown must address a running legacy app');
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
const window = {
  MOONLIGHT_TIZEN50: true,
  tizen,
  setTimeout,
  clearTimeout,
  addEventListener() {},
  console
};
const transport = fs.readFileSync(path.join(__dirname, '../wasm/platform/wmp_transport.js'), 'utf8');
vm.runInNewContext(transport, {window, tizen, DEBUG_MODE: false});

(async function() {
  assert.strictEqual(await window.ESPlusPlayerTransport.abortPreparedStartup(), true);
  assert.deepStrictEqual(commands, [
    [supervisor, 'shutdown'],
    [host, 'stop_session'],
    [host, 'release_session']
  ]);
  assert.strictEqual(running.size, 0);
  assert.strictEqual(listeners.size, 0);
  console.log('Tizen 5.0 trusted host shutdown test passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
