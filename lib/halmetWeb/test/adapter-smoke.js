/*
 * Adapter smoke test - runs the halmetWeb BLE transport + adapter in a mocked
 * browser context and verifies the fetch interception contract the core UI
 * depends on (getJson/getText call r.json()/r.text() on the fetch result).
 *
 * Run with: npm test   (from lib/halmetWeb)
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const TRANSPORT = path.resolve(__dirname, '..', 'web', 'ble-transport.js');
const ADAPTER = path.resolve(__dirname, '..', 'web', 'ble-adapter.js');
const BRIDGE = path.resolve(__dirname, '..', 'web', 'ble-stream-bridge.js');

let failures = 0;
function check(name, cond) {
    if (cond) console.log('  ok   ' + name);
    else { failures++; console.log('  FAIL ' + name); }
}

// --- mock board: responds to framed BLE requests ---
function encodeFrame(obj) {
    const payload = Buffer.from(JSON.stringify(obj), 'utf8');
    const frame = Buffer.alloc(payload.length + 3);
    frame[0] = 0;
    frame[1] = payload.length & 0xff;
    frame[2] = (payload.length >> 8) & 0xff;
    payload.copy(frame, 3);
    return frame;
}

function boardResponse(req) {
    const base = { ok: true, cmd: req.cmd, id: req.id };
    if (req.cmd === 'status') {
        base.data = JSON.stringify({ heap: 134000, heapMin: 129000, mtu: 185 });
    } else if (req.cmd === 'capabilities') {
        base.data = { halmet: 'true' };
    } else if (req.cmd === 'config') {
        base.data = { systemName: 'TestBoard', useAdminPass: 'true' };
    } else if (req.cmd === 'setConfig') {
        base.data = '{"status":"OK"}';
    } else {
        base.data = {};
    }
    return base;
}

function makeBoard(record) {
    let notificationHandler = null;
    let streamHandler = null;
    let disconnectHandler = null;
    let frameAcc = [];
    record.streamWrites = [];
    const apiCharacteristic = {
        startNotifications: async function () { },
        addEventListener: function (evt, fn) {
            if (evt === 'characteristicvaluechanged') notificationHandler = fn;
        },
        writeValueWithResponse: async function (chunk) {
            for (const b of chunk) frameAcc.push(b);
            if (frameAcc.length < 3) return;
            const len = frameAcc[1] | (frameAcc[2] << 8);
            if (frameAcc.length < 3 + len) return;
            const req = JSON.parse(Buffer.from(frameAcc.slice(3, 3 + len)).toString('utf8'));
            frameAcc = [];
            record.push(req);
            const bytes = encodeFrame(boardResponse(req));
            setImmediate(function () {
                if (notificationHandler) {
                    notificationHandler({
                        target: {
                            value: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
                        }
                    });
                }
            });
        }
    };
    // NAVLink stream characteristic (ABF2): raw PDGY text in both directions
    const streamCharacteristic = {
        startNotifications: async function () { },
        addEventListener: function (evt, fn) {
            if (evt === 'characteristicvaluechanged') streamHandler = fn;
        },
        writeValueWithResponse: async function (chunk) {
            record.streamWrites.push(Buffer.from(chunk).toString('utf8'));
        }
    };
    // OTA service stub - the adapter test never uploads; this just keeps the
    // transport's OTA attachment from clobbering the API notification handler
    const otaStubCharacteristic = {
        startNotifications: async function () { },
        addEventListener: function () { },
        writeValueWithResponse: async function () { }
    };
    const device = {
        addEventListener: function (evt, fn) {
            if (evt === 'gattserverdisconnected') disconnectHandler = fn;
        },
        gatt: {
            connected: true,
            connect: async function () {
                return {
                    getPrimaryService: async function (uuid) {
                        // accepts 'abf0', '0xabf0' or the canonical 128-bit form
                        const u = String(uuid).toLowerCase();
                        if (u.indexOf('abf0') >= 0) {
                            return {
                                getCharacteristic: async function () { return streamCharacteristic; }
                            };
                        }
                        // OTA characteristics live under the API service now
                        return {
                            getCharacteristic: async function (cu) {
                                const c = String(cu).toLowerCase();
                                if (c.indexOf('f1b7c6d3') >= 0 || c.indexOf('f1b7c6d4') >= 0) {
                                    return otaStubCharacteristic;
                                }
                                return apiCharacteristic;
                            }
                        };
                    }
                };
            },
            disconnect: function () { }
        }
    };
    return {
        device: device,
        notifyStream: function (bytes) {
            if (!streamHandler) return;
            streamHandler({
                target: {
                    value: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
                }
            });
        },
        pushStreamLine: function (text) {
            this.notifyStream(Buffer.from(text, 'utf8'));
        },
        fireDisconnect: function () {
            if (disconnectHandler) disconnectHandler();
        }
    };
}

// --- mocked browser context ---
function makeSandbox() {
    const record = [];
    const board = makeBoard(record);
    const loadHandlers = {};
    const appended = [];
    const rowElement = { appendChild: function (el) { appended.push(el); } };

    function fakeElement() {
        return {
            setAttribute: function () { },
            addEventListener: function () { },
            classList: {
                add: function () { }, remove: function () { },
                toggle: function () { }, contains: function () { return false; }
            },
            textContent: ''
        };
    }

    const nativeCalls = [];
    const nativeFetch = function (url) {
        nativeCalls.push(String(url));
        return Promise.resolve({
            ok: false, status: 404,
            json: function () { return Promise.reject(new Error('not json')); },
            text: function () { return Promise.resolve(''); }
        });
    };

    const windowObj = {
        location: { href: 'http://localhost:4174/', pathname: '/' },
        fetch: nativeFetch,
        addEventListener: function (evt, fn) { loadHandlers[evt] = fn; },
        setInterval: function () { return 1; },
        clearInterval: function () { },
        setTimeout: function () { return 1; },
        clearTimeout: function () { }
    };

    const ctx = {
        window: windowObj,
        navigator: {
            bluetooth: {
                requestDevice: async function () { return board.device; }
            }
        },
        document: {
            querySelector: function (sel) { return sel === '.row' ? rowElement : null; },
            querySelectorAll: function () { return []; },
            getElementById: function () { return null; },
            createElement: function () { return fakeElement(); }
        },
        console: console,
        URL: URL,
        URLSearchParams: URLSearchParams,
        TextEncoder: TextEncoder,
        TextDecoder: TextDecoder,
        Promise: Promise,
        Map: Map,
        Date: Date,
        performance: performance,
        atob: atob,
        btoa: btoa
    };
    vm.createContext(ctx);
    vm.runInContext(fs.readFileSync(TRANSPORT, 'utf8'), ctx, { filename: 'ble-transport.js' });
    vm.runInContext(fs.readFileSync(ADAPTER, 'utf8'), ctx, { filename: 'ble-adapter.js' });
    vm.runInContext(fs.readFileSync(BRIDGE, 'utf8'), ctx, { filename: 'ble-stream-bridge.js' });

    return { ctx: ctx, windowObj: windowObj, record: record, board: board, nativeCalls: nativeCalls, appended: appended, loadHandlers: loadHandlers };
}

async function main() {
    console.log('halmetWeb adapter smoke test');

    // --- T1: BLE-connected fetch returns Response-like objects ---
    {
        const s = makeSandbox();
        await s.windowObj.halmetBle.connect();
        check('connect: isConnected', s.windowObj.halmetBle.isConnected() === true);

        const r = await s.windowObj.fetch('/api/status');
        check('status: r.json is a function', typeof r.json === 'function');
        check('status: r.ok === true', r.ok === true);
        check('status: r.status === 200', r.status === 200);
        const data = await r.json();
        check('status: payload unwrapped', data && data.heap === 134000 && data.mtu === 185);
        check('status: board received cmd', s.record.length > 0 && s.record[s.record.length - 1].cmd === 'status');

        const r2 = await s.windowObj.fetch('/api/config');
        const cfg = await r2.json();
        check('config: flat map returned', cfg && cfg.systemName === 'TestBoard');

        const r3 = await s.windowObj.fetch('/api/capabilities');
        const caps = await r3.json();
        check('capabilities: halmet declared', caps && caps.halmet === 'true');

        // setConfig POST - core sends a STRING body "_hash=..&name=value&"
        const body = '_hash=abc123&systemName=NewName&useAdminPass=true&';
        const r4 = await s.windowObj.fetch('/api/setConfig', {
            method: 'POST',
            headers: { 'Content-Type': 'application/octet-stream' },
            body: body
        });
        check('setConfig: Response-like', typeof r4.json === 'function' && r4.status === 200);
        const status = await r4.json();
        check('setConfig: status OK parsed', status && status.status === 'OK');
        const setReq = s.record[s.record.length - 1];
        check('setConfig: hash passed', setReq && setReq.hash === 'abc123');
        check('setConfig: values serialized', setReq && setReq.values &&
            setReq.values.systemName === 'NewName' && setReq.values.useAdminPass === 'true');

        // unknown endpoints (OTA etc.) must be rejected over BLE
        let rejected = false;
        await s.windowObj.fetch('/api/update').catch(function () { rejected = true; });
        check('unknown endpoint rejected', rejected);
    }

    // --- T2: capabilities hold until BLE connects (page-load flow) ---
    {
        const s = makeSandbox();
        const holdPromise = s.windowObj.fetch('/api/capabilities');
        let settled = false;
        holdPromise.then(function () { settled = true; }, function () { settled = true; });
        await new Promise(function (res) { setImmediate(res); });
        await new Promise(function (res) { setImmediate(res); });
        check('capabilities: held while BLE not connected', settled === false);
        await s.windowObj.halmetBle.connect();
        const r = await holdPromise;
        check('capabilities: resolves after connect', settled === true);
        check('capabilities: Response-like', typeof r.json === 'function');
        const caps = await r.json();
        check('capabilities: data correct', caps && caps.halmet === 'true');
    }

    // --- T3: Connect button DOM-injected on window load ---
    {
        const s = makeSandbox();
        if (s.loadHandlers['load']) s.loadHandlers['load']();
        check('button: injected into first row', s.appended.length === 2);
    }

    // --- T4: stream bridge - raw PDGY pass-through, native end to end ---
    {
        const s = makeSandbox();
        await s.windowObj.halmetBle.connect();
        check('bridge: registered', !!s.windowObj.halmetStreamBridge);
        const received = [];
        const statuses = [];
        s.windowObj.halmetStreamBridge.bind(
            [function (data) { received.push(data); }],
            [function (st) { statuses.push(st); }]
        );
        check('bridge: bind dispatches connected status', statuses[statuses.length - 1] === 'connected');

        // Fragmented PDGY line reassembly
        const full = Buffer.from('!PDGY,127501,3,22,255,0.000,AAE=\r\n', 'utf8');
        s.board.notifyStream(full.slice(0, 20));
        check('bridge: fragment buffered (no line yet)', received.length === 0);
        s.board.notifyStream(full.slice(20));
        check('bridge: fragmented line reassembled', received.length === 1);
        check('bridge: raw PDGY passed through unchanged (CRLF stripped by transport)',
            received[0] === '!PDGY,127501,3,22,255,0.000,AAE=');

        // Outgoing: PDGY line written verbatim to ABF2
        const ok = s.windowObj.halmetStreamBridge.send('!PDGY,127502,3,0,255,0.000,AP8=\r\n');
        check('bridge: send returns true', ok === true);
        check('bridge: PDGY written verbatim',
            s.record.streamWrites[0] === '!PDGY,127502,3,0,255,0.000,AP8=\r\n');

        // Disconnect -> status dispatched; sends refused
        s.board.fireDisconnect();
        check('bridge: disconnected status', statuses[statuses.length - 1] === 'disconnected');
        check('bridge: send false when disconnected',
            s.windowObj.halmetStreamBridge.send('!PDGY,127502,3,0,255,0.000,AP8=\r\n') === false);
    }

    console.log(failures === 0 ? 'ALL TESTS PASSED' : failures + ' TEST(S) FAILED');
    process.exit(failures === 0 ? 0 : 1);
}

main().catch(function (e) {
    console.error(e);
    process.exit(1);
});