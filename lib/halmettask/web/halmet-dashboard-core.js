/**
 * Halmet Dashboard - Core
 * 
 * WebSocket management and Preact setup.
 * Requires halmet-libraries.js to be loaded first.
 */

// Preact globals (populated after hdLoadDependencies)
let html, h, render, useState, useEffect, useRef, useMemo, useCallback;

// Canboat parser (populated after hdLoadDependencies)
let FromPgn = null;
let pgnToActisenseSerialFormat = null;

// WebSocket state
let hdWsConnection = null;
let hdWsReconnectTimer = null;
let hdMessageHandlers = [];  // Array of handlers for multi-tab support
let hdStatusHandlers = [];   // Array of status handlers
const HD_WS_RECONNECT_DELAY = 3000;

/**
 * Load bundled dependencies via ESM
 */
async function hdLoadDependencies() {
    if (html) return; // Already loaded
    
    // Load lightweight UI runtime first; canboat is loaded on demand.
    const preactBundle = await hdLoadModule(HD_PREACT_BUNDLE_URL);
    
    // Assign Preact globals from bundle
    h = preactBundle.h;
    render = preactBundle.render;
    html = preactBundle.html;
    useState = preactBundle.useState;
    useEffect = preactBundle.useEffect;
    useRef = preactBundle.useRef;
    useMemo = preactBundle.useMemo;
    useCallback = preactBundle.useCallback;
    
    console.log('Halmet: Base dependencies loaded');
}

/**
 * Lazy-load canboat only when parser/formatter features are needed.
 */
async function hdEnsureCanboat() {
    if (FromPgn && pgnToActisenseSerialFormat) {
        return {
            FromPgn,
            pgnToActisenseSerialFormat
        };
    }
    const canboatBundle = await hdLoadCanboat();
    FromPgn = canboatBundle.FromPgn;
    pgnToActisenseSerialFormat = canboatBundle.pgnToActisenseSerialFormat;
    window.FromPgn = FromPgn;
    window.pgnToActisenseSerialFormat = pgnToActisenseSerialFormat;
    console.log('Halmet: Canboat loaded', {
        FromPgn: !!FromPgn,
        pgnToActisenseSerialFormat: !!pgnToActisenseSerialFormat
    });
    return {
        FromPgn,
        pgnToActisenseSerialFormat
    };
}

/**
 * Connect to WebSocket (or add handlers to existing connection)
 * Supports multiple handlers for multi-tab scenarios.
 */
function hdConnectWebSocket(onMessage, onStatus) {
    // Add handlers to arrays (avoiding duplicates)
    if (onMessage && !hdMessageHandlers.includes(onMessage)) {
        hdMessageHandlers.push(onMessage);
    }
    if (onStatus && !hdStatusHandlers.includes(onStatus)) {
        hdStatusHandlers.push(onStatus);
    }
    
    // If already connected, just notify status and return
    if (hdWsConnection && hdWsConnection.readyState === WebSocket.OPEN) {
        if (onStatus) onStatus('connected');
        return hdWsConnection;
    }
    
    // If already connecting, just wait
    if (hdWsConnection && hdWsConnection.readyState === WebSocket.CONNECTING) {
        return hdWsConnection;
    }

    const protocol = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
    const wsUrl = `${protocol}//${window.location.host}/ws`;
    
    hdStatusHandlers.forEach(h => h('connecting'));
    
    const ws = new WebSocket(wsUrl);
    
    ws.onopen = () => {
        console.log('Dashboard WS connected');
        hdStatusHandlers.forEach(h => h('connected'));
        if (hdWsReconnectTimer) {
            clearTimeout(hdWsReconnectTimer);
            hdWsReconnectTimer = null;
        }
    };
    
    ws.onmessage = (event) => {
        hdMessageHandlers.forEach(h => h(event.data));
    };
    
    ws.onerror = (err) => {
        console.error('Dashboard WS error:', err);
        hdStatusHandlers.forEach(h => h('error'));
    };
    
    ws.onclose = () => {
        console.log('Dashboard WS closed');
        hdStatusHandlers.forEach(h => h('disconnected'));
        hdWsConnection = null;
        
        if (!hdWsReconnectTimer) {
            hdWsReconnectTimer = setTimeout(() => {
                hdWsReconnectTimer = null;
                // Reconnect with existing handlers
                if (hdMessageHandlers.length > 0 || hdStatusHandlers.length > 0) {
                    hdConnectWebSocket(null, null);
                }
            }, HD_WS_RECONNECT_DELAY);
        }
    };
    
    hdWsConnection = ws;
    return ws;
}

/**
 * Send message via WebSocket
 */
function hdSendMessage(data) {
    if (hdWsConnection && hdWsConnection.readyState === WebSocket.OPEN) {
        hdWsConnection.send(data);
        return true;
    }
    return false;
}

// === PGN subscription control (proprietary PGN 65280) ===
// Sends a control line to the WS server to manage per-client PGN subscriptions.
// Opcodes mirror lib/halmetWSStreamtask/GwHalmetWSStreamtask.cpp:
const HD_WS_CTRL_PGN = 65280;
const HD_CTRL_OP_SUB          = 0x01;
const HD_CTRL_OP_UNSUB        = 0x02;
const HD_CTRL_OP_CLEAR        = 0x03;
const HD_CTRL_OP_WILDCARD_ON  = 0x04;
const HD_CTRL_OP_WILDCARD_OFF = 0x05;

function hdToHex2(byte) {
    return (byte & 0xff).toString(16).padStart(2, '0');
}

function hdBuildCtrlLine(payload) {
    // Actisense ASCII: <iso8601>.<ms>Z,7,65280,0,255,<len>,<hex bytes csv>
    const now = new Date();
    const iso = now.toISOString().replace('Z', 'Z');  // already has Z
    let line = `${iso},7,${HD_WS_CTRL_PGN},0,255,${payload.length}`;
    for (let i = 0; i < payload.length; i++) {
        line += ',' + hdToHex2(payload[i]);
    }
    return line;
}

function hdSendCtrl(payload) {
    if (!hdWsConnection || hdWsConnection.readyState !== WebSocket.OPEN) return false;
    return hdSendMessage(hdBuildCtrlLine(payload));
}

function hdEncodePgnList(opcode, pgns) {
    const out = [opcode, pgns.length & 0xff];
    for (const pgn of pgns) {
        out.push(pgn & 0xff, (pgn >> 8) & 0xff, (pgn >> 16) & 0xff);
    }
    return out;
}

function hdSubscribe(pgns) {
    if (!pgns || pgns.length === 0) return false;
    return hdSendCtrl(hdEncodePgnList(HD_CTRL_OP_SUB, pgns));
}

function hdUnsubscribe(pgns) {
    if (!pgns || pgns.length === 0) return false;
    return hdSendCtrl(hdEncodePgnList(HD_CTRL_OP_UNSUB, pgns));
}

function hdSubscribeAll(minIntervalMs = 0) {
    const lo = minIntervalMs & 0xff;
    const hi = (minIntervalMs >> 8) & 0xff;
    return hdSendCtrl([HD_CTRL_OP_WILDCARD_ON, lo, hi]);
}

function hdUnsubscribeAll() {
    return hdSendCtrl([HD_CTRL_OP_WILDCARD_OFF]);
}

function hdClearSubscriptions() {
    return hdSendCtrl([HD_CTRL_OP_CLEAR]);
}
