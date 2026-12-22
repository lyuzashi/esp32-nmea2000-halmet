/*
 * BLE OTA smoke test - runs the halmetWeb transport + OTA client in a mocked
 * browser context against a mock board that speaks the halmetBleOtatask
 * protocol (CTRL JSON commands + DATA chunk writes). Verifies the upload
 * flow contract: auth-hash wiring, chunk accounting, otaStatus/otaEnd
 * sequencing, disconnect-tolerant otaEnd, the Update-tab interception and
 * the post-reboot verification.
 *
 * Run with: npm test   (from lib/halmetWeb)
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');
const nodeCrypto = require('crypto');

const TRANSPORT = path.resolve(__dirname, '..', 'web', 'ble-transport.js');
const OTA = path.resolve(__dirname, '..', 'web', 'ble-ota.js');

let failures = 0;
function check(name, cond) {
    if (cond) console.log('  ok   ' + name);
    else { failures++; console.log('  FAIL ' + name); }
}

function encodeFrame(obj) {
    const payload = Buffer.from(JSON.stringify(obj), 'utf8');
    const frame = Buffer.alloc(payload.length + 3);
    frame[0] = 0;
    frame[1] = payload.length & 0xff;
    frame[2] = (payload.length >> 8) & 0xff;
    payload.copy(frame, 3);
    return frame;
}

function makeBoard(record) {
    let notificationHandler = null;
    let streamHandler = null;
    let ctrlHandler = null;
    let disconnectHandler = null;
    let frameAcc = [];
    record.apiRequests = [];
    record.otaCommands = [];
    record.dataWrites = [];
    record.alerts = [];
    record.confirms = [];
    record.prompts = 0;
    record.nativeCalls = [];

    const otaState = {
        active: false, written: 0, total: 0,
        beginOk: true, endDisconnect: false,
        bleOtaFast: true, imgHashMismatch: false,
        dropFn: null, writeCount: 0
    };

    const boardResponse = function (req) {
        const base = { ok: true, cmd: req.cmd, id: req.id };
        if (req.cmd === 'status') {
            base.data = JSON.stringify({
                heap: 134000, mtu: 185, version: 'devTEST', salt: 'AABBCCDD'
            });
        } else if (req.cmd === 'capabilities') {
            base.data = { halmet: 'true', bleOta: 'true' };
            if (otaState.bleOtaFast) base.data.bleOtaFast = 'true';
        } else {
            base.data = {};
        }
        return base;
    };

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
            record.apiRequests.push(req);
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

    // NAVLink stream characteristic - separate so it cannot clobber the API
    // notification handler when the transport attaches both services
    const streamCharacteristic = {
        startNotifications: async function () { },
        stopNotifications: async function () {
            record.streamStops = (record.streamStops || 0) + 1;
        },
        addEventListener: function (evt, fn) {
            if (evt === 'characteristicvaluechanged') streamHandler = fn;
        },
        writeValueWithResponse: async function () { }
    };

    const respondCtrl = function (obj) {
        const bytes = Buffer.from(JSON.stringify(obj), 'utf8');
        setImmediate(function () {
            if (ctrlHandler) {
                ctrlHandler({
                    target: { value: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength) }
                });
            }
        });
    };

    const ctrlCharacteristic = {
        startNotifications: async function () { },
        addEventListener: function (evt, fn) {
            if (evt === 'characteristicvaluechanged') ctrlHandler = fn;
        },
        writeValueWithResponse: async function (chunk) {
            const cmd = JSON.parse(Buffer.from(chunk).toString('utf8'));
            record.otaCommands.push(cmd);
            if (cmd.cmd === 'otaBegin') {
                if (!otaState.beginOk) {
                    respondCtrl({ ok: false, cmd: 'otaBegin', error: 'auth-failed' });
                    return;
                }
                otaState.active = true;
                otaState.written = 0;
                otaState.total = cmd.size;
                respondCtrl({ ok: true, cmd: 'otaBegin' });
            } else if (cmd.cmd === 'otaStatus') {
                respondCtrl({
                    ok: true, cmd: 'otaStatus',
                    active: otaState.active, written: otaState.written, total: otaState.total
                });
            } else if (cmd.cmd === 'otaEnd') {
                if (otaState.endDisconnect) {
                    // the board reboots before the response can land
                    if (disconnectHandler) disconnectHandler();
                    throw new Error('disconnected');
                }
                if (otaState.imgHashMismatch && cmd.imgHash) {
                    respondCtrl({ ok: false, cmd: 'otaEnd', error: 'hash-mismatch' });
                    return;
                }
                otaState.active = false;
                respondCtrl({ ok: true, cmd: 'otaEnd' });
            } else {
                respondCtrl({ ok: false, cmd: cmd.cmd, error: 'unknown-command' });
            }
        }
    };

    const dataCharacteristic = {
        writeValueWithResponse: async function (chunk) {
            record.dataWrites.push(Buffer.from(chunk));
            otaState.written += chunk.length;
        },
        writeValueWithoutResponse: async function (chunk) {
            const n = otaState.writeCount++;
            if (otaState.dropFn && otaState.dropFn(n)) return;   // simulate a drop
            record.dataWrites.push(Buffer.from(chunk));
            otaState.written += chunk.length;
        }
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
                                if (c.indexOf('f1b7c6d3') >= 0) return ctrlCharacteristic;
                                if (c.indexOf('f1b7c6d4') >= 0) return dataCharacteristic;
                                return apiCharacteristic;
                            }
                        };
                    }
                };
            },
            disconnect: function () { }
        }
    };

    return { device: device, otaState: otaState };
}

function makeSandbox(opts) {
    opts = opts || {};
    const record = { nativeCalls: [] };
    const board = makeBoard(record);
    const loadHandlers = {};
    const progressEl = { style: {} };
    const fileInput = { files: opts.files || [] };
    const versionEl = { textContent: 'devCURRENT' };
    const store = opts.localStorage || {};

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

    const nativeFetch = async function (url) {
        const u = String(url);
        record.nativeCalls.push(u);
        if (u.indexOf('firmware.json') >= 0) {
            if (opts.metaFail) return { ok: false, status: 404 };
            return {
                ok: true, status: 200,
                json: async function () {
                    return opts.meta || { version: 'devTEST', url: 'fw.bin' };
                }
            };
        }
        if (u.indexOf('fw.bin') >= 0) {
            const bytes = opts.binBytes || Buffer.alloc(0);
            return {
                ok: true, status: 200,
                arrayBuffer: async function () {
                    return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length);
                }
            };
        }
        return { ok: false, status: 404 };
    };

    // scaled timers: everything fires quickly; mock responses land via
    // setImmediate (faster), so command timeouts never race the replies
    const scaledTimeout = function (fn, ms) {
        return setTimeout(fn, Math.min(ms || 0, 30));
    };
    const scaledClear = function (t) { clearTimeout(t); };

    const windowObj = {
        location: { href: 'http://localhost:4174/', pathname: '/' },
        fetch: nativeFetch,
        addEventListener: function (evt, fn) { loadHandlers[evt] = fn; },
        setTimeout: scaledTimeout,
        clearTimeout: scaledClear,
        setInterval: function () { return 1; },
        clearInterval: function () { },
        confirm: function (msg) {
            record.confirms.push(msg);
            return opts.confirmResult !== undefined ? opts.confirmResult : true;
        },
        alert: function (msg) { record.alerts.push(msg); },
        prompt: function () { record.prompts++; return opts.promptResult || ''; },
        MD5: function (s) { return 'MOCKMD5(' + s + ')'; },
        // Node webcrypto backs the fast mode's SHA-256 (ble-ota sha256Hex)
        crypto: { subtle: nodeCrypto.webcrypto.subtle },
        localStorage: {
            getItem: function (k) {
                return Object.prototype.hasOwnProperty.call(store, k) ? store[k] : null;
            },
            setItem: function (k, v) { store[k] = String(v); },
            removeItem: function (k) { delete store[k]; }
        }
    };

    const ctx = {
        window: windowObj,
        navigator: {
            bluetooth: {
                requestDevice: async function () { return board.device; }
            }
        },
        document: {
            readyState: 'complete',
            querySelector: function (sel) { return sel === '.status-version' ? versionEl : null; },
            querySelectorAll: function () { return []; },
            getElementById: function (id) {
                if (id === 'uploadDone') return progressEl;
                if (id === 'uploadFile') return fileInput;
                return null;
            },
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
        btoa: btoa,
        // ble-ota.js calls bare fetch/setTimeout - delegate to the mocks
        fetch: function () { return nativeFetch.apply(null, arguments); },
        setTimeout: function () { return scaledTimeout.apply(null, arguments); },
        clearTimeout: function () { return scaledClear.apply(null, arguments); }
    };
    vm.createContext(ctx);
    vm.runInContext(fs.readFileSync(TRANSPORT, 'utf8'), ctx, { filename: 'ble-transport.js' });
    vm.runInContext(fs.readFileSync(OTA, 'utf8'), ctx, { filename: 'ble-ota.js' });

    return {
        ctx: ctx, windowObj: windowObj, record: record, board: board,
        loadHandlers: loadHandlers, progressEl: progressEl, fileInput: fileInput
    };
}

function fakeFile(bytes) {
    const whole = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
    return {
        size: bytes.length,
        // upload() reads the whole image via the Blob/File arrayBuffer() API
        arrayBuffer: async function () { return whole; },
        slice: function (start, end) {
            const part = bytes.slice(start, end);
            const ab = part.buffer.slice(part.byteOffset, part.byteOffset + part.byteLength);
            return { arrayBuffer: async function () { return ab; } };
        }
    };
}

async function waitFor(cond, timeoutMs) {
    const deadline = Date.now() + (timeoutMs || 4000);
    while (Date.now() < deadline) {
        if (cond()) return true;
        await new Promise(function (r) { setImmediate(r); });
        await new Promise(function (r) { setTimeout(r, 5); });
    }
    return cond();
}

function clickUploadBin(s) {
    let stopped = false;
    s.loadHandlers['click']({
        target: { id: 'uploadBin' },
        preventDefault: function () { },
        stopPropagation: function () { stopped = true; }
    });
    return stopped;
}

async function main() {
    console.log('halmetWeb BLE OTA smoke test');

    // --- T1: happy-path upload from a File (stored password) ---
    {
        const bytes = Buffer.alloc(5000, 7);
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        await s.windowObj.halmetBle.connect();
        check('T1: OTA ready after connect', s.windowObj.halmetBle.isOtaReady() === true);
        const result = await s.windowObj.halmetOta.upload({
            file: fakeFile(bytes),
            onProgress: function () { }
        });
        const begin = s.record.otaCommands.find(function (c) { return c.cmd === 'otaBegin'; });
        check('T1: otaBegin sent with size', begin && begin.size === 5000);
        check('T1: hash = MD5(salt+pass)', begin && begin._hash === 'MOCKMD5(AABBCCDDsecret)');
        const total = s.record.dataWrites.reduce(function (a, b) { return a + b.length; }, 0);
        check('T1: all bytes written', total === 5000);
        check('T1: board state full', s.board.otaState.written === 5000);
        check('T1: otaStatus checked',
            s.record.otaCommands.some(function (c) { return c.cmd === 'otaStatus'; }));
        check('T1: otaEnd sent',
            s.record.otaCommands.some(function (c) { return c.cmd === 'otaEnd'; }));
        check('T1: needsReconnect', result && result.needsReconnect === true);
        check('T1: version reported', result && result.current === 'devTEST');
        const end = s.record.otaCommands.find(function (c) { return c.cmd === 'otaEnd'; });
        check('T1: otaEnd carries imgHash (fast mode)',
            end && typeof end.imgHash === 'string' && /^[0-9a-f]{64}$/.test(end.imgHash));
    }

    // --- T2: otaEnd disconnect tolerance (board reboots before replying) ---
    {
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        s.board.otaState.endDisconnect = true;
        await s.windowObj.halmetBle.connect();
        const result = await s.windowObj.halmetOta.upload({ file: fakeFile(Buffer.alloc(3000, 3)) });
        check('T2: disconnect-tolerant otaEnd resolves', result && result.needsReconnect === true);
        check('T2: now disconnected', s.windowObj.halmetBle.isConnected() === false);
    }

    // --- T3: otaBegin rejection (auth) surfaces; prompter used w/o stored pass ---
    {
        const s = makeSandbox({ localStorage: {} });
        s.windowObj.halmetOta.setPasswordPrompter(async function () { return 'pw'; });
        s.board.otaState.beginOk = false;
        await s.windowObj.halmetBle.connect();
        let err = null;
        await s.windowObj.halmetOta
            .upload({ file: fakeFile(Buffer.alloc(100)) })
            .catch(function (e) { err = e; });
        check('T3: otaBegin rejection throws', err && /otaBegin rejected/.test(err.message));
        const begin = s.record.otaCommands.find(function (c) { return c.cmd === 'otaBegin'; });
        check('T3: prompter password used for hash',
            begin && begin._hash === 'MOCKMD5(AABBCCDDpw)');
    }

    // --- T4: Update-tab interception in BLE mode ---
    {
        const bytes = Buffer.alloc(2000, 9);
        const s = makeSandbox({
            localStorage: { adminPass: 'secret' },
            files: [fakeFile(bytes)]
        });
        await s.windowObj.halmetBle.connect();
        const stopped = clickUploadBin(s);
        check('T4: core handler blocked', stopped === true);
        const done = await waitFor(function () {
            return s.record.otaCommands.some(function (c) { return c.cmd === 'otaEnd'; });
        }, 6000);
        check('T4: BLE flow ran to otaEnd', done === true);
        check('T4: confirm shown', s.record.confirms.length === 1);
        // The progress bar and reboot alert are set asynchronously after
        // upload() resolves (which happens after the otaEnd command is sent
        // and its reply/disconnect is handled) - wait for them instead of
        // checking immediately, or the assertions race the flow.
        const progressDone = await waitFor(function () {
            return s.progressEl.style.width === '100%';
        }, 4000);
        check('T4: progress bar filled', progressDone === true);
        const alertDone = await waitFor(function () {
            return s.record.alerts.some(function (a) { return /rebooting/.test(a); });
        }, 4000);
        check('T4: reboot alert shown', alertDone === true);
    }

    // --- T5: no interception when BLE is not connected (core keeps HTTP mode) ---
    {
        const s = makeSandbox({ files: [fakeFile(Buffer.alloc(100))] });
        const stopped = clickUploadBin(s);
        check('T5: no intercept when disconnected', stopped === false);
        check('T5: no upload started', s.record.otaCommands.length === 0);
    }

    // --- T6: static-host flow (firmware.json + image download) ---
    {
        const bytes = Buffer.alloc(1500, 5);
        const s = makeSandbox({
            localStorage: { adminPass: 'secret' },
            meta: { version: 'devNEW', url: 'fw.bin' },
            binBytes: bytes
        });
        await s.windowObj.halmetBle.connect();
        const result = await s.windowObj.halmetOta.uploadFromHost();
        check('T6: metadata fetched',
            s.record.nativeCalls.some(function (u) { return u.indexOf('firmware.json') >= 0; }));
        check('T6: image fetched',
            s.record.nativeCalls.some(function (u) { return u.indexOf('fw.bin') >= 0; }));
        const begin = s.record.otaCommands.find(function (c) { return c.cmd === 'otaBegin'; });
        check('T6: otaBegin with image size', begin && begin.size === 1500);
        check('T6: needsReconnect', result && result.needsReconnect === true);
    }

    // --- T7: same-version metadata -> confirm -> cancel ---
    {
        const s = makeSandbox({
            localStorage: { adminPass: 'secret' },
            meta: { version: 'devTEST', url: 'fw.bin' },
            binBytes: Buffer.alloc(100),
            confirmResult: false
        });
        await s.windowObj.halmetBle.connect();
        let err = null;
        await s.windowObj.halmetOta.uploadFromHost().catch(function (e) { err = e; });
        check('T7: same version -> cancelled', err && /cancelled/.test(err.message));
        check('T7: no otaBegin sent',
            !s.record.otaCommands.some(function (c) { return c.cmd === 'otaBegin'; }));
    }

    // --- T8: post-reboot verification fires on reconnect ---
    {
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        await s.windowObj.halmetBle.connect();
        await s.windowObj.halmetOta.upload({ file: fakeFile(Buffer.alloc(800, 1)) });
        check('T8: pendingOta set', s.windowObj.halmetOta.hasPendingOta() === true);
        s.record.alerts.length = 0;
        // simulate the user reconnecting after the board rebooted
        await s.windowObj.halmetBle.connect();
        const done = await waitFor(function () {
            return s.record.alerts.some(function (a) { return /Update complete/.test(a); });
        }, 5000);
        check('T8: post-reconnect verification alert', done === true);
        check('T8: pendingOta cleared', s.windowObj.halmetOta.hasPendingOta() === false);
    }

    // --- T9: slow-mode fallback when the board lacks bleOtaFast ---
    {
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        s.board.otaState.bleOtaFast = false;
        await s.windowObj.halmetBle.connect();
        const result = await s.windowObj.halmetOta.upload({ file: fakeFile(Buffer.alloc(1200, 4)) });
        const end = s.record.otaCommands.find(function (c) { return c.cmd === 'otaEnd'; });
        check('T9: slow mode completes', result && result.needsReconnect === true);
        check('T9: no imgHash in slow mode', end && !end.imgHash);
    }

    // --- T10: hash mismatch aborts the boot switch ---
    {
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        s.board.otaState.imgHashMismatch = true;
        await s.windowObj.halmetBle.connect();
        let err = null;
        await s.windowObj.halmetOta
            .upload({ file: fakeFile(Buffer.alloc(600, 6)) })
            .catch(function (e) { err = e; });
        check('T10: hash mismatch surfaces', err && /hash-mismatch/.test(err.message));
    }

    // --- T11: fast-mode resume after a simulated TAIL drop ---
    {
        const s = makeSandbox({ localStorage: { adminPass: 'secret' } });
        // 5000 bytes = 28 writes (27 full + 1 partial). Drop the LAST four
        // (the stream tail, like a queue-overflow drop): the client must
        // detect the shortfall at final verification and resume from the
        // board's intact chunk-aligned offset within the same session.
        s.board.otaState.dropFn = function (n) { return n >= 24 && n < 28; };
        await s.windowObj.halmetBle.connect();
        const result = await s.windowObj.halmetOta.upload({ file: fakeFile(Buffer.alloc(5000, 8)) });
        check('T11: resume completes upload', result && result.needsReconnect === true);
        check('T11: board received every byte once', s.board.otaState.written === 5000);
        const total = s.record.dataWrites.reduce(function (a, b) { return a + b.length; }, 0);
        check('T11: no duplicates or gaps', total === 5000);
    }

    console.log(failures === 0
        ? 'ALL OTA SMOKE TESTS PASSED'
        : (failures + ' OTA SMOKE FAILURES'));
    process.exit(failures === 0 ? 0 : 1);
}

main().catch(function (e) {
    console.error('test error:', e);
    process.exit(1);
});