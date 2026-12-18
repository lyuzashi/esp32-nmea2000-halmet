/**
 * Halmet Dashboard - Core
 * 
 * N2K stream management (PDGY over the BLE NAVLink characteristic) and
 * Preact setup. Requires halmet-libraries.js to be loaded first.
 */

// Preact globals (populated after hdLoadDependencies)
let html, h, render, useState, useEffect, useRef, useMemo, useCallback;

// Canboat parser (populated after hdLoadDependencies)
let FromPgn = null;
let toPgn = null;

// Stream state (PDGY lines dispatched by lib/halmetWeb/web/ble-stream-bridge.js)
let hdMessageHandlers = [];  // Array of handlers for multi-tab support
let hdStatusHandlers = [];   // Array of status handlers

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
    if (FromPgn && toPgn) {
        return {
            FromPgn,
            toPgn
        };
    }
    const canboatBundle = await hdLoadCanboat();
    FromPgn = canboatBundle.FromPgn;
    toPgn = canboatBundle.toPgn;
    window.FromPgn = FromPgn;
    window.toPgn = toPgn;
    console.log('Halmet: Canboat loaded', {
        FromPgn: !!FromPgn,
        toPgn: !!toPgn
    });
    return {
        FromPgn,
        toPgn
    };
}

/**
 * Connect to the N2K stream and add handlers (supports multiple handlers
 * for multi-tab scenarios). The bridge (lib/halmetWeb/web/ble-stream-bridge.js)
 * delivers raw PDGY lines from the board's NAVLink characteristic; panels
 * decode them natively with canboatjs - FromPgn.parseString understands
 * !PDGY lines directly, no intermediate format.
 */
function hdConnectStream(onMessage, onStatus) {
    // Add handlers to arrays (avoiding duplicates)
    if (onMessage && !hdMessageHandlers.includes(onMessage)) {
        hdMessageHandlers.push(onMessage);
    }
    if (onStatus && !hdStatusHandlers.includes(onStatus)) {
        hdStatusHandlers.push(onStatus);
    }
    if (window.halmetStreamBridge) {
        window.halmetStreamBridge.bind(hdMessageHandlers, hdStatusHandlers);
    }
}

/**
 * Send a complete PDGY line to the board (switch control etc.).
 */
function hdSendMessage(data) {
    return window.halmetStreamBridge ? window.halmetStreamBridge.send(data) : false;
}
