/*
 * BLE PIN smoke test - verifies the 6-digit adminPassword PIN feature:
 *   - ble-pin.js  validate() / constrain() unit behaviour
 *   - ble-adapter.js setConfig gate (rejects a malformed adminPassword,
 *     passes a 6-digit one, ignores changes that don't touch adminPassword)
 *
 * Runs the real transport + adapter + pin in a mocked browser context.
 * Run with: npm test   (from lib/halmetWeb)
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const TRANSPORT = path.resolve(__dirname, '..', 'web', 'ble-transport.js');
const ADAPTER = path.resolve(__dirname, '..', 'web', 'ble-adapter.js');
const PIN = path.resolve(__dirname, '..', 'web', 'ble-pin.js');

let failures = 0;
function check(name, cond) {
    if (cond) console.log('  ok   ' + name);
    else { failures++; console.log('  FAIL ' + name); }
}

// --- minimal mock board: answers framed BLE requests (setConfig -> OK) ---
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
    let frameAcc = [];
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
            const base = { ok: true, cmd: req.cmd, id: req.id };
            base.data = (req.cmd === 'setConfig') ? '{"status":"OK"}' : {};
            const bytes = encodeFrame(base);
            setImmediate(function () {
                if (notificationHandler) {
                    notificationHandler({
                        target: { value: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength) }
                    });
                }
            });
        }
    };
    // No-op stub for the characteristics this test does not exercise (NAVLink
    // stream, OTA CTRL/DATA). Returning a distinct stub keeps the transport's
    // OTA/stream notification listeners from clobbering the API handler.
    const stubChar = {
        startNotifications: async function () { },
        addEventListener: function () { },
        writeValueWithResponse: async function () { }
    };
    const device = {
        addEventListener: function () { },
        gatt: {
            connected: true,
            connect: async function () {
                return {
                    getPrimaryService: async function (uuid) {
                        const u = String(uuid).toLowerCase();
                        if (u.indexOf('abf0') >= 0) { // NAVLink stream service
                            return { getCharacteristic: async function () { return stubChar; } };
                        }
                        // API service; OTA CTRL/DATA live under it but are stubbed
                        return {
                            getCharacteristic: async function (cu) {
                                const c = String(cu).toLowerCase();
                                if (c.indexOf('f1b7c6d3') >= 0 || c.indexOf('f1b7c6d4') >= 0) {
                                    return stubChar;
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
    return device;
}

function makeSandbox() {
    const record = [];
    const board = makeBoard(record);
    const loadHandlers = {};
    // ble-adapter wraps the existing window.fetch, so a native stub must exist
    // (it only ever fires for non-/api paths, which this test never uses).
    const nativeFetch = function () {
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
        navigator: { bluetooth: { requestDevice: async function () { return board; } } },
        document: {
            querySelector: function () { return null; },
            querySelectorAll: function () { return []; },
            getElementById: function () { return null; },
            createElement: function () {
                return { setAttribute: function () { }, addEventListener: function () { }, classList: { add: function () { }, remove: function () { }, toggle: function () { }, contains: function () { return false; } }, textContent: '' };
            }
        },
        console: console, URL: URL, URLSearchParams: URLSearchParams,
        TextEncoder: TextEncoder, TextDecoder: TextDecoder,
        Promise: Promise, Map: Map, Date: Date, performance: performance,
        atob: atob, btoa: btoa
    };
    vm.createContext(ctx);
    vm.runInContext(fs.readFileSync(TRANSPORT, 'utf8'), ctx, { filename: 'ble-transport.js' });
    vm.runInContext(fs.readFileSync(ADAPTER, 'utf8'), ctx, { filename: 'ble-adapter.js' });
    vm.runInContext(fs.readFileSync(PIN, 'utf8'), ctx, { filename: 'ble-pin.js' });
    return { ctx: ctx, windowObj: windowObj, record: record };
}

// A capable fake <input> for constrain() (tracks attributes + listeners).
function fakeInput(initialValue) {
    const attrs = { name: 'adminPassword', 'data-check': 'checkAdminPass' };
    const listeners = {};
    return {
        nodeType: 1,
        value: initialValue,
        getAttribute: function (k) { return Object.prototype.hasOwnProperty.call(attrs, k) ? attrs[k] : null; },
        setAttribute: function (k, v) { attrs[k] = String(v); },
        removeAttribute: function (k) { delete attrs[k]; },
        addEventListener: function (evt, fn) { listeners[evt] = fn; },
        matches: function (sel) { return sel === 'input[name="adminPassword"]'; },
        querySelectorAll: function () { return []; },
        _attrs: attrs, _listeners: listeners
    };
}

async function main() {
    console.log('halmetWeb BLE PIN smoke test');

    // --- T1: validate() ---
    {
        const s = makeSandbox();
        const pin = s.windowObj.halmetPin;
        check('halmetPin exposed with LEN=6', !!pin && pin.LEN === 6);
        check('validate("123456") === true', pin.validate('123456') === true);
        check('validate("000000") === true', pin.validate('000000') === true);
        check('validate("12345") === false (too short)', pin.validate('12345') === false);
        check('validate("1234567") === false (too long)', pin.validate('1234567') === false);
        check('validate("12a456") === false (non-digit)', pin.validate('12a456') === false);
        check('validate("") === false', pin.validate('') === false);
        check('validate(null) === false', pin.validate(null) === false);
        check('validate(undefined) === false', pin.validate(undefined) === false);
    }

    // --- T2: constrain() ---
    {
        const s = makeSandbox();
        const pin = s.windowObj.halmetPin;
        const el = fakeInput('12ab34567');
        check('constrain returns true (first pass)', pin.constrain(el) === true);
        check('data-check removed (bypasses core 8-char rule)', el._attrs['data-check'] === undefined);
        check('maxlength=6', el._attrs['maxlength'] === '6');
        check('inputmode=numeric', el._attrs['inputmode'] === 'numeric');
        check('constrain idempotent (2nd pass false)', pin.constrain(el) === false);
        // digit filter on input event
        check('input listener attached', typeof el._listeners['input'] === 'function');
        el._listeners['input']();
        check('input filtered to 6 digits ("12ab34567" -> "123456")', el.value === '123456');
        el.value = '99';
        el._listeners['input']();
        check('short input kept as digits ("99" -> "99")', el.value === '99');
    }

    // --- T3: setConfig gate (ble-adapter) ---
    {
        const s = makeSandbox();
        await s.windowObj.halmetBle.connect();

        // malformed PIN -> resolves with an error status (which core surfaces via
        // its "unable to set config: <status>" alert) and is NOT forwarded to the
        // board. It must not reject: core fires this fetch fire-and-forget, so a
        // rejection would be an unhandled console error instead of a visible one.
        const rBad = await s.windowObj.fetch('/api/setConfig', {
            method: 'POST', body: '_hash=abc&adminPassword=123&'
        });
        const stBad = await rBad.json();
        check('gate: 3-digit adminPassword surfaces an error status',
            stBad && stBad.status === 'PIN must be exactly 6 digits');
        check('gate: malformed PIN not forwarded to board',
            s.record.filter(function (r) { return r.cmd === 'setConfig'; }).length === 0);

        // valid 6-digit PIN passes the gate and reaches the board
        const r = await s.windowObj.fetch('/api/setConfig', {
            method: 'POST', body: '_hash=abc&adminPassword=123456&'
        });
        const st = await r.json();
        check('gate: 6-digit adminPassword accepted', st && st.status === 'OK');
        const setReq = s.record.filter(function (x) { return x.cmd === 'setConfig'; }).pop();
        check('gate: valid PIN forwarded to board', setReq && setReq.values && setReq.values.adminPassword === '123456');

        // a change that does not touch adminPassword is unaffected
        const r2 = await s.windowObj.fetch('/api/setConfig', {
            method: 'POST', body: '_hash=abc&systemName=NewName&'
        });
        const st2 = await r2.json();
        check('gate: unrelated config change unaffected', st2 && st2.status === 'OK');
    }

    // --- T4: MutationObserver hook constrains the field when core inserts it ---
    {
        const observed = [];
        let observerCb = null;
        class FakeObserver {
            constructor(cb) { observerCb = cb; }
            observe(target, opts) { observed.push({ target: target, opts: opts }); }
            disconnect() { }
        }
        const configPage = {
            nodeType: 1,
            matches: function () { return false; },
            querySelectorAll: function () { return []; }
        };
        const windowObj = {
            location: { href: 'http://localhost:4174/', pathname: '/' },
            addEventListener: function () { },
            setInterval: function () { return 1; }, clearInterval: function () { },
            setTimeout: function () { return 1; }, clearTimeout: function () { }
        };
        const ctx = {
            window: windowObj,
            MutationObserver: FakeObserver,
            document: {
                readyState: 'complete', // start() runs immediately
                getElementById: function (id) { return id === 'configPage' ? configPage : null; },
                body: { nodeType: 1, matches: function () { return false; }, querySelectorAll: function () { return []; } }
            },
            console: console, RegExp: RegExp, String: String
        };
        vm.createContext(ctx);
        vm.runInContext(fs.readFileSync(PIN, 'utf8'), ctx, { filename: 'ble-pin.js' });

        check('hook: observes #configPage (childList+subtree)',
            observed.length === 1 && observed[0].target === configPage &&
            observed[0].opts.childList === true && observed[0].opts.subtree === true);

        // Simulate core inserting the adminPassword input; the observer callback
        // must constrain it (this is the trigger that was unreliable via events).
        const el = fakeInput('');
        observerCb([{ addedNodes: [el] }]);
        check('hook: inserted field constrained by observer',
            el._attrs['maxlength'] === '6' && el._attrs['data-check'] === undefined &&
            el._attrs['data-halmet-pin'] === '1');
        // A non-matching node must not crash or constrain anything.
        observerCb([{ addedNodes: [{ nodeType: 1, matches: function () { return false; }, querySelectorAll: function () { return []; } }] }]);
        check('hook: unrelated node ignored', true);
    }

    console.log(failures === 0 ? 'ALL TESTS PASSED' : failures + ' TEST(S) FAILED');
    process.exit(failures === 0 ? 0 : 1);
}

main().catch(function (e) {
    console.error(e);
    process.exit(1);
});