#!/usr/bin/env node
/*
 * HALMET environment verifier — bluetooth-over-dbus check (halmet-owned, ground rule 2.1).
 *
 * Speaks the D-Bus wire protocol directly (Node built-ins only — no npm deps,
 * no bluez userspace tools required). Verifies:
 *   1. the system bus socket accepts an AUTH EXTERNAL handshake,
 *   2. Hello succeeds (we get a unique connection name),
 *   3. org.bluez (bluetoothd) is present on the bus,
 *   4. the hci0 adapter object exists and reports its Powered property.
 *
 * Usage: node lib/halmettask/tools/dbus-bt-verify.js
 * Exit code 0 = all checks passed, 1 = a check failed, 2 = bus unreachable.
 */
'use strict';

const net = require('net');
const fs = require('fs');

// Bus path resolution order:
//   1. DBUS_SYSTEM_BUS env override
//   2. the host-side relay socket (halmet-dbus-relay.py) when present - the
//      container's direct cross-netns connects to the bus path are answered
//      by a stray/unknown acceptor that RSTs on write
//   3. the /run/... string - the registration the real dbus-daemon owns (a
//      stray standalone dbus-daemon squats the /var/run/... string)
const RELAY = '/var/lib/halmet-dbus/system_bus.sock';
const BUS = process.env.DBUS_SYSTEM_BUS
    || (fs.existsSync(RELAY) ? RELAY : '/run/dbus/system_bus_socket');
const results = [];
function check(name, ok, detail) {
    results.push({ name, ok, detail });
    console.log((ok ? 'PASS' : 'FAIL') + '  ' + name + (detail ? '  — ' + detail : ''));
}

function u32(v) { const b = Buffer.alloc(4); b.writeUInt32LE(v >>> 0); return b; }
function cstr(s) { return Buffer.concat([Buffer.from(s, 'utf8'), Buffer.from([0])]); }

/* Build a method-call message (little-endian, empty or given body). */
function methodCall(serial, path, iface, member, dest, body) {
    body = body || Buffer.alloc(0);
    const strs = [path, iface, member];
    if (dest) strs.push(dest);
    const nFields = strs.length;
    let off = 4 + 8 * nFields;               // offsets relative to start of fields array
    const strBufs = strs.map(s => {
        const b = cstr(s);
        const o = off;
        off += b.length;
        if (off % 4) off += 4 - (off % 4);   // uint32 alignment
        return { b, o };
    });
    const contents = [u32(nFields)];
    const codes = [1, 2, 3];                 // PATH, INTERFACE, MEMBER
    if (dest) codes.push(6);                 // DESTINATION
    codes.forEach((code, i) => {
        contents.push(Buffer.from([code, 1, 0x75, 0x00])); // code, siglen=1, "u\0"
        contents.push(u32(strBufs[i].o));
    });
    strBufs.forEach(s => contents.push(s.b));
    const fields = Buffer.concat(contents);
    return Buffer.concat([
        Buffer.from([0x41, 0x01]),           // method_call, little-endian, version 1
        u32(body.length), u32(serial), u32(fields.length), fields
    ]);
}

/* Body helper: two strings ('ss') — used for Properties.Get(iface, prop). */
function bodyStrings(strs) {
    let off = 8;
    const bufs = strs.map(s => {
        const b = cstr(s);
        const o = off;
        off += b.length;
        if (off % 4) off += 4 - (off % 4);
        return { b, o };
    });
    const parts = bufs.map(x => u32(x.o));
    bufs.forEach(x => parts.push(x.b));
    return Buffer.concat(parts);
}

const sock = net.connect(BUS);
sock.setTimeout(6000, () => { console.log('FAIL  bus timeout at stage ' + stage); process.exit(2); });

let buf = Buffer.alloc(0);
let stage = 'auth';
let serial = 0;
let helloSerial = 0, listSerial = 0, introSerial = 0, powerSerial = 0;

function parseReply(b) {
    // returns { type, serial, body, consumed } or null if incomplete
    if (b.length < 16) return null;
    const type = b[0] & 0x0f;
    const bodyLen = b.readUInt32LE(2);
    const arrLen = b.readUInt32LE(10);
    const total = 16 + arrLen + bodyLen;
    if (b.length < total) return null;
    return { type, serial: b.readUInt32LE(6), body: b.slice(16 + arrLen, total), consumed: total };
}

function extractStrings(body) {
    // crude but sufficient: NUL-terminated printable runs in the body
    const out = [];
    let cur = [];
    for (const c of body) {
        if (c >= 0x20 && c < 0x7f) cur.push(c);
        else { if (cur.length >= 3) out.push(Buffer.from(cur).toString()); cur = []; }
    }
    if (cur.length >= 3) out.push(Buffer.from(cur).toString());
    return out;
}

function finish(code) {
    const passed = results.filter(r => r.ok).length;
    console.log('---\n' + passed + '/' + results.length + ' dbus bluetooth checks passed');
    sock.end();
    process.exit(code);
}

sock.on('data', d => {
    buf = Buffer.concat([buf, d]);
    if (stage === 'auth') {
        const i = buf.indexOf('\r\n');
        if (i < 0) return;
        const line = buf.slice(0, i).toString();
        buf = buf.slice(i + 2);
        if (!/^OK/.test(line)) { console.log('FAIL  AUTH: ' + line); process.exit(2); }
        check('dbus AUTH EXTERNAL', true);
        sock.write(Buffer.from('BEGIN\r\n'));
        stage = 'hello';
        helloSerial = ++serial;
        sock.write(methodCall(helloSerial, '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'Hello', null));
        return;
    }
    // message stages: consume complete replies from buf
    for (;;) {
        const r = parseReply(buf);
        if (!r) break;
        buf = buf.slice(r.consumed);
        if (r.serial === helloSerial) {
            if (r.type === 2) {
                const names = extractStrings(r.body);
                check('dbus Hello', names.some(n => /^:1\./.test(n)), names.join(', '));
                stage = 'list';
                listSerial = ++serial;
                sock.write(methodCall(listSerial, '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'ListNames', 'org.freedesktop.DBus'));
            } else {
                check('dbus Hello', false, 'error reply type ' + r.type);
                finish(1); return;
            }
        } else if (r.serial === listSerial) {
            const names = extractStrings(r.body);
            const hasBluez = names.some(n => n === 'org.bluez');
            check('org.bluez on bus', hasBluez, hasBluez ? 'bluetoothd present' : 'names: ' + names.join(', '));
            if (!hasBluez) { finish(1); return; }
            stage = 'intro';
            introSerial = ++serial;
            sock.write(methodCall(introSerial, '/org/bluez/hci0', 'org.freedesktop.DBus.Introspectable', 'Introspect', 'org.bluez'));
        } else if (r.serial === introSerial) {
            const ok = r.type === 2;
            const xml = extractStrings(r.body).join(' ');
            check('hci0 adapter object (/org/bluez/hci0)', ok && /Adapter1|org\.bluez/.test(xml),
                ok ? 'object responds to Introspect' : 'error reply type ' + r.type);
            stage = 'power';
            powerSerial = ++serial;
            sock.write(methodCall(powerSerial, '/org/bluez/hci0', 'org.freedesktop.DBus.Properties', 'Get',
                'org.bluez', bodyStrings(['org.bluez.Adapter1', 'Powered'])));
        } else if (r.serial === powerSerial) {
            if (r.type === 2) {
                const s = extractStrings(r.body);
                check('Adapter1.Powered readable', s.length > 0, 'reply contains: ' + JSON.stringify(s));
            } else {
                check('Adapter1.Powered readable', false, 'error reply type ' + r.type);
            }
            finish(results.every(x => x.ok) ? 0 : 1);
            return;
        }
    }
});

sock.on('error', e => { console.log('FAIL  bus socket: ' + e.message); process.exit(2); });

// kick off: AUTH EXTERNAL with hex-encoded uid
sock.write(Buffer.from('AUTH EXTERNAL ' + process.getuid().toString(16).padStart(8, '0') + '\r\n'));