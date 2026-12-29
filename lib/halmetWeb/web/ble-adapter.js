/*
 * HALMET BLE adapter (halmet-owned - lib/halmetWeb).
 *
 * Makes the built-in web UI BLE-capable without touching any core web file:
 *
 * 1. Intercepts window.fetch and routes /api/* through window.halmetBle when
 *    a BLE connection is active (the endpoint map mirrors createApiRequest
 *    in src/main.cpp; unknown endpoints - e.g. OTA - are rejected).
 * 2. Holds the initial api/capabilities request: on a BLE-only setup no HTTP
 *    board answers, so after a short native probe the request is held until
 *    the user connects BLE. The config form then builds once, with the
 *    board's real capabilities (which gate the halmet task config items).
 * 3. DOM-injects the "Connect BLE" button into the first row of the page.
 * 4. Keeps the "connected" indicator cleared until a genuine /api/status
 *    answer has been seen (the core initialises its freshness timer at page
 *    load, which would otherwise flash green for ~3s).
 *
 * This file runs as part of the concatenated web bundle (custom_js), after
 * the core index.js but before the window 'load' event, so the fetch patch
 * is in place before the first config request fires.
 */
(function () {
    'use strict';

    if (!window.halmetBle || !navigator.bluetooth || !window.fetch) return;
    const halmetBle = window.halmetBle;
    const nativeFetch = window.fetch.bind(window);

    let seenRealStatus = false;

    function resolveUrl(input) {
        if (typeof input === 'string') return new URL(input, window.location.href);
        if (input instanceof URL) return input;
        if (input && input.url) return new URL(input.url, window.location.href);
        return null;
    }
    function isApiPath(url) {
        return url.pathname.toLowerCase().lastIndexOf('/api/') >= 0;
    }
    function apiPathname(url) {
        // 'api/status' style - works with any page path prefix (e.g. /web/)
        return url.pathname.slice(url.pathname.toLowerCase().lastIndexOf('/api/') + 1);
    }
    function isStatus(url) {
        return /^api\/status\/?$/i.test(apiPathname(url));
    }
    function isCapabilities(url) {
        return /^api\/capabilities\/?$/i.test(apiPathname(url));
    }

    // The two static JSON files the core's init chain needs (config.json ->
    // xdrconfig.json -> page building). The core's getJson() parses bodies
    // WITHOUT checking resp.ok, so any HTML that comes back (error pages,
    // flaky-signal middleboxes) surfaces as the baffling
    // "SyntaxError: The string did not match the expected pattern" alert -
    // and the dead chain takes the N2K dashboard and switch panel down with
    // it. Bounded retry + an honest error for these two, independent of the
    // service worker (which is not yet registered on a first visit).
    const CHAIN_JSON = /\/(config|xdrconfig)\.json$/i;

    function fetchChainJson(url, init) {
        function attempt(left) {
            return nativeFetch(url.href, init).catch(function (err) {
                if (left <= 0) throw err;
                return new Promise(function (resolve) {
                    window.setTimeout(resolve, 300);
                }).then(function () { return attempt(left - 1); });
            }).then(function (resp) {
                if (!resp.ok) {
                    throw new Error(url.pathname.split('/').pop() + ' HTTP ' + resp.status);
                }
                return resp;
            });
        }
        return attempt(1);
    }

    function fakeResponse(value) {
        return {
            ok: true,
            status: 200,
            json: function () { return Promise.resolve(value); },
            text: function () {
                return Promise.resolve(typeof value === 'string' ? value : JSON.stringify(value));
            }
        };
    }

    function changedValuesFromBody(body) {
        let fields = new URLSearchParams(body || '');
        let values = {};
        let loaded = new Map();
        document.querySelectorAll('.configForm [name]').forEach(function (element) {
            loaded.set(element.getAttribute('name'), element.getAttribute('data-loaded'));
        });
        fields.forEach(function (value, key) {
            if (key !== '_hash' && (!loaded.has(key) || loaded.get(key) !== value)) {
                values[key] = value;
            }
        });
        return { hash: fields.get('_hash') || '', values: values };
    }

    // ---------------------------------------------------------------------
    // Halmet capability gating: the halmet board advertises halmet:"true"
    // in /api/capabilities (GwHalmetTask). When seen, halmetBoard turns on
    // the halmet-specific UI behaviour below and adds .halmetBoard to the
    // <body> (halmet.css scopes the dead-UI hiding to that class). On a
    // board without the capability nothing is hidden or stubbed - this
    // bundle stays honest if it ever faces a stock gateway.
    // ---------------------------------------------------------------------
    let halmetBoard = false;

    function applyHalmetCapability(value) {
        if (halmetBoard || !value || value.halmet !== 'true') return;
        halmetBoard = true;
        if (document.body) document.body.classList.add('halmetBoard');
    }

    // ---------------------------------------------------------------------
    // NMEA0183 / boat-data endpoints are stubbed out in this firmware build:
    // the converter libraries (nmea2kto0183, nmea0183ton2k, xdrmappings,
    // boatData) are excluded via lib_ignore in lib/halmettask/platformio.ini
    // and replaced by no-op stubs, so the board can only ever answer with
    // empty values. Answer locally with the SAME empty values instead of
    // burning BLE air time + board cycles on a round trip that cannot
    // return anything - but ONLY once the board has identified itself as a
    // halmet board (halmetBoard); a stock board with real converters must
    // still get its real answers. If the converter libs are ever
    // re-enabled, remove the matching entries here.
    // ---------------------------------------------------------------------
    const NMEA0183_STUBS = {
        'api/converterInfo': { nmea0183: '', nmea2000: '' },
        'api/boatData': {},
        'api/boatDataString': '',
        'api/xdrUnmapped': '',
        'api/xdrExample': ''
    };

    // ---------------------------------------------------------------------
    // Poll throttling: the core UI polls /api/status every second. Over BLE
    // that is needless air time and board load (the live N2K data arrives
    // through the stream bridge, not this poll). Serve cached answers for
    // CACHE_TTL_MS; the real request goes out at most once per TTL.
    // ---------------------------------------------------------------------
    const CACHE_TTL_MS = 5000;
    const CACHED_ENDPOINTS = {
        'api/status': null
    };

    function clearPollCache() {
        for (let k in CACHED_ENDPOINTS) CACHED_ENDPOINTS[k] = null;
    }

    function bleRoute(url, init) {
        let path = apiPathname(url);
        let query = url.searchParams;
        let method = (init && init.method ? init.method : 'GET').toUpperCase();
        let promise;
        if (method === 'GET' && halmetBoard && NMEA0183_STUBS.hasOwnProperty(path)) {
            // Halmet board identified: NMEA0183/boatData endpoints are
            // stubbed in its firmware - never leave the browser. Until the
            // capabilities have resolved (small race window right after
            // connect) these fall through to the real request branches
            // below, so nothing is ever rejected.
            return Promise.resolve(fakeResponse(NMEA0183_STUBS[path]));
        }
        if (CACHED_ENDPOINTS.hasOwnProperty(path) && method === 'GET') {
            let cached = CACHED_ENDPOINTS[path];
            if (cached && (Date.now() - cached.at) < CACHE_TTL_MS) {
                return Promise.resolve(fakeResponse(cached.value));
            }
            promise = halmetBle.request('status')
                .then(function (value) {
                    CACHED_ENDPOINTS[path] = { value: value, at: Date.now() };
                    return value;
                });
        }
        else if (path === 'api/config') promise = halmetBle.request('config');
        else if (path === 'api/capabilities') promise = halmetBle.request('capabilities').then(function (value) {
            // The board identifies itself here - from this moment on the
            // halmet UI gating applies (dead-UI hiding via .halmetBoard and
            // the NMEA0183 endpoint stubs above).
            applyHalmetCapability(value);
            return value;
        });
        // Real-request fallbacks for the stubbed endpoints: only reached
        // when the board has NOT identified as halmet (or before its
        // capabilities resolve) - a stock board must get its real answers.
        else if (path === 'api/converterInfo') promise = halmetBle.request('converterInfo');
        else if (path === 'api/boatData') promise = halmetBle.request('boatData');
        else if (path === 'api/boatDataString') promise = halmetBle.request('boatDataString');
        else if (path === 'api/n2kDeviceList') promise = halmetBle.request('n2kDeviceList');
        else if (path === 'api/tankCal') {
            // Halmet-custom command (not in the core factory): the BLE task
            // answers it directly from the ADC task's accessors.
            if (method === 'POST') {
                let body = {};
                try { body = JSON.parse(init && init.body); } catch (e) { }
                promise = halmetBle.request('tankCal', {
                    action: 'save', tank: body.tank, points: body.points
                });
            } else {
                promise = halmetBle.request('tankCal', {
                    action: query.get('action') || 'read'
                });
            }
        }
        else if (path === 'api/xdrUnmapped') promise = halmetBle.request('xdrUnmapped');
        else if (path === 'api/xdrExample') {
            promise = halmetBle.request('xdrExample', {
                mapping: query.get('mapping') || '',
                value: Number(query.get('value') || 0)
            });
        }
        else if (path === 'api/checkPass') promise = halmetBle.request('checkPass', { hash: query.get('hash') || '' });
        else if (path === 'api/reset') promise = halmetBle.request('reset', { hash: query.get('_hash') || '' });
        else if (path === 'api/resetConfig') promise = halmetBle.request('resetConfig', { hash: query.get('_hash') || '' });
        else if (path === 'api/setConfig' && method === 'POST') {
            let parsed = changedValuesFromBody(init && init.body);
            // BLE PIN enforcement: adminPassword *is* the 6-digit PIN that gates
            // config+OTA (core syncs it to localStorage['adminPass']). ble-pin.js
            // constrains the field to 6 digits; this is the hard gate that
            // rejects a malformed PIN before it is pushed to the board. Only
            // validated when adminPassword is actually part of the change.
            let pin = parsed.values.adminPassword;
            let pinOk = (pin === undefined) ||
                (window.halmetPin ? window.halmetPin.validate(pin) : /^\d{6}$/.test(pin));
            if (!pinOk) {
                // Resolve with an error status rather than reject. Core's
                // changeConfig fires this setConfig fetch fire-and-forget (its
                // inner .then chain has no .catch and is not returned), so a
                // rejection would surface ONLY as an unhandled console error.
                // Resolving {status:...} instead hits core's existing
                // alert("unable to set config: " + status) - the same path the
                // board uses for e.g. an invalid password - so the reason is
                // actually shown to the user.
                promise = Promise.resolve({ status: 'PIN must be exactly 6 digits' });
            } else {
                promise = halmetBle.request('setConfig', { hash: parsed.hash, values: parsed.values });
            }
        }
        else promise = Promise.reject(new Error('This API operation is not available over BLE: ' + path));
        // The core UI consumes window.fetch results as Response objects
        // (getJson/getText call r.json()/r.text()), so wrap the decoded
        // payload in a fetch-like Response.
        return promise.then(function (value) { return fakeResponse(value); });
    }

    function probeNative(url, init, timeoutMs) {
        return new Promise(function (resolve, reject) {
            let timer = window.setTimeout(function () {
                reject(new Error('native probe timeout'));
            }, timeoutMs);
            nativeFetch(url.href, init).then(function (resp) {
                window.clearTimeout(timer);
                if (resp && resp.ok) resolve(resp);
                else reject(new Error('native probe failed'));
            }, function (error) {
                window.clearTimeout(timer);
                reject(error);
            });
        });
    }

    function holdUntilConnected(url, init, maxMs) {
        return new Promise(function (resolve) {
            let settled = false;
            function finish(promise) {
                if (settled) return;
                settled = true;
                halmetBle.removeConnectListener(onConnected);
                window.clearTimeout(timer);
                resolve(promise);
            }
            function onConnected(connected) {
                if (connected) finish(bleRoute(url, init));
            }
            let timer = window.setTimeout(function () {
                // No BLE connection after the grace period - fall through to the
                // native request so the page degrades to HTTP-only behaviour.
                finish(nativeFetch(url.href, init));
            }, maxMs);
            halmetBle.addConnectListener(onConnected, true);
            // Race safety: connection may have happened while we were setting up.
            if (halmetBle.isConnected()) finish(bleRoute(url, init));
        });
    }

    window.fetch = function (input, init) {
        let url = resolveUrl(input);
        if (!url) return nativeFetch(input, init);

        if (!isApiPath(url)) {
            // Plain static dev server serving the repo root: a page under /web/
            // would fetch the stale web/config.json source instead of the merged
            // build artifact. halmet-dev.py already prefers lib/generated.
            if (window.location.pathname.indexOf('/web/') >= 0 &&
                /\/config\.json$/i.test(url.pathname) &&
                url.pathname.indexOf('/lib/generated/') < 0) {
                return nativeFetch('/lib/generated/config.json', init);
            }
            if (CHAIN_JSON.test(url.pathname)) return fetchChainJson(url, init);
            return nativeFetch(input, init);
        }

        if (halmetBle.isConnected()) {
            return bleRoute(url, init).then(function (resp) {
                if (isStatus(url)) seenRealStatus = true;
                return resp;
            });
        }

        if (isCapabilities(url)) {
            // First request of the config chain. On a BLE-only setup there is no
            // reachable HTTP board: probe briefly and, if nothing answers, hold
            // the chain until the user connects BLE. The config form then builds
            // once, with the board's real capabilities.
            return probeNative(url, init, 1200).then(function (resp) {
                return resp;
            }, function () {
                return holdUntilConnected(url, init, 60000);
            });
        }

        return nativeFetch(input, init).then(function (resp) {
            if (isStatus(url) && resp && resp.ok) seenRealStatus = true;
            return resp;
        });
    };

    // Keep the "connected" indicator cleared until a genuine /api/status answer
    // has been seen (or the initial 3s window has expired), because the core
    // initialises its freshness timer at page load.
    let enforceStart = Date.now();
    let enforceTimer = window.setInterval(function () {
        if (seenRealStatus || Date.now() - enforceStart > 3500) {
            window.clearInterval(enforceTimer);
            return;
        }
        let ce = document.getElementById('connected');
        if (ce) ce.classList.remove('ok');
    }, 250);

    // ---------------------------------------------------------------------
    // Progress bar for the INITIAL config chain only.
    //
    // The initial load is a chain of serialised BLE requests (capabilities,
    // status, config, converterInfo, ...) that can take several seconds. The
    // old per-request bar restarted from 0 for every request, so the chain
    // looked like repeated 0->100 sweeps. Now the bar aggregates the whole
    // chain:
    //
    //   fraction = (settled + in-flight byte progress) / (settled + backlog)
    //
    // where the backlog is the transport's queue depth. New requests joining
    // the queue grow the denominator, so the bar steps BACK when more work
    // appears, and only reaches 100% when everything has settled. The bar is
    // retired for good once the config has loaded AND the queue has drained -
    // the UI's periodic polling must never flash it again.
    // ---------------------------------------------------------------------
    const CHAIN_GAP_MS = 600;        // let the chain settle before hiding the bar
    const CHAIN_MAX_MS = 20000;      // give up on the bar if config never lands
    let barWrap = null, barFg = null, percentLabel = null;
    let chainDone = 0;          // requests settled in this chain
    let chainQueued = 0;        // transport backlog (enqueued, not settled)
    let currentFraction = 0;    // byte progress of the in-flight request
    let currentHasData = false; // has the in-flight request delivered bytes?
    let configDone = false;     // the config response has been seen
    let initialLoadDone = false;
    let hideTimer = null;
    let chainStartedAt = 0;     // first progress event of this chain

    function injectBarStyle() {
        if (document.getElementById('bleProgressStyle')) return;
        let style = document.createElement('style');
        style.id = 'bleProgressStyle';
        style.textContent =
            '#bleProgress{padding-top:0;padding-bottom:0}' +
            '#bleProgress .progress-track{flex:1;height:8px;margin-right:10px;' +
            'border-radius:4px;background:rgba(128,128,128,0.25);overflow:hidden}' +
            '#bleProgress .progress-fill{height:100%;width:0;border-radius:4px;' +
            'background:#1f6feb;transition:width 0.15s ease-out}' +
            '#bleProgress .progress-fill.indeterminate{width:30%;' +
            'animation:bleProgressSlide 1.1s ease-in-out infinite}' +
            '@keyframes bleProgressSlide{0%{margin-left:-30%}100%{margin-left:100%}}';
        (document.head || document.documentElement).appendChild(style);
    }

    function buildBar() {
        // One-shot: created on the first watched request, reused after.
        if (barWrap || !document.body) return;
        injectBarStyle();
        barWrap = document.createElement('div');
        barWrap.className = 'row';
        barWrap.setAttribute('id', 'bleProgress');
        barWrap.style.display = 'none';
        let track = document.createElement('div');
        track.setAttribute('class', 'progress-track');
        barFg = document.createElement('div');
        barFg.setAttribute('class', 'progress-fill');
        track.appendChild(barFg);
        percentLabel = document.createElement('span');
        percentLabel.setAttribute('class', 'value');
        percentLabel.setAttribute('id', 'bleProgressPct');
        barWrap.appendChild(track);
        barWrap.appendChild(percentLabel);
        // Directly under the first row (the status/connect row).
        let row = document.querySelector('.row');
        if (row && row.nextSibling) {
            row.parentNode.insertBefore(barWrap, row.nextSibling);
        } else {
            document.body.insertBefore(barWrap, document.body.firstChild);
        }
    }

    function setBar(fraction, label) {
        if (!barFg) return;
        if (fraction == null) {
            // Indeterminate: width comes from the animation.
            barFg.style.width = '';
            percentLabel.textContent = label || '';
            return;
        }
        let pct = Math.max(0, Math.min(100, Math.round(fraction * 100)));
        barFg.style.width = pct + '%';
        percentLabel.textContent = label != null ? label : (pct + '%');
    }

    function hideBar() {
        if (hideTimer) { window.clearTimeout(hideTimer); hideTimer = null; }
        if (barWrap) {
            setBar(1, '');
            barWrap.style.display = 'none';
        }
    }

    // Recompute the aggregated chain fraction and repaint.
    //
    //   fraction = (settled + in-flight byte progress) / (settled + backlog)
    //
    // The backlog (chainQueued) is the transport's queue depth and INCLUDES
    // the in-flight request. New requests joining the queue grow the
    // denominator, so the bar steps back when more work appears; it only
    // reaches 100% when everything known has settled.
    function renderChain() {
        if (!barFg) return;
        let total = chainDone + chainQueued;
        if (total <= 0) {
            // Nothing known yet - shimmer until the first event lands.
            barFg.classList.add('indeterminate');
            setBar(null, 'connecting…');
            return;
        }
        barFg.classList.remove('indeterminate');
        let inFlight = (chainQueued > 0 && currentHasData) ? currentFraction : 0;
        let fraction = (chainDone + inFlight) / total;
        if (fraction >= 1) {
            setBar(1, '');
        } else {
            setBar(fraction, chainQueued > 1 ? (chainQueued + ' queued') : '');
        }
    }

    // Retire the bar once the config has loaded AND the queue has fully
    // drained - not a moment before, so trailing chain requests (the
    // "several rapid loads" after pairing) are still covered. The elapsed
    // fallback retires the bar even if config never lands (failed request),
    // so later polling can never resurrect it.
    function maybeRetire() {
        if (initialLoadDone) return;
        let elapsed = chainStartedAt ? (Date.now() - chainStartedAt) : 0;
        let timedOut = elapsed > CHAIN_MAX_MS;
        if ((configDone || timedOut) && chainQueued <= 0) {
            initialLoadDone = true;
            if (hideTimer) window.clearTimeout(hideTimer);
            hideTimer = window.setTimeout(function () {
                hideTimer = null;
                hideBar();
            }, CHAIN_GAP_MS);
        }
    }

    function onProgress(evt) {
        // One-shot: the bar exists only for the initial config load.
        if (initialLoadDone) return;
        if (!chainStartedAt) chainStartedAt = Date.now();
        buildBar();
        if (evt.phase === 'queued') {
            // A request joined the queue: the backlog (and denominator) grew.
            chainQueued = evt.queued;
            if (hideTimer) { window.clearTimeout(hideTimer); hideTimer = null; }
            barWrap.style.display = '';
            renderChain();
            // Past the deadline with no config: don't let a late poll (or a
            // stuck request finally settling) bring the bar back.
            maybeRetire();
            return;
        }
        if (evt.phase === 'start') {
            chainQueued = evt.queued != null ? evt.queued : chainQueued;
            currentFraction = 0;
            currentHasData = false;
            if (hideTimer) { window.clearTimeout(hideTimer); hideTimer = null; }
            barWrap.style.display = '';
            renderChain();
            return;
        }
        if (evt.phase === 'data') {
            if (!evt.total) return;
            currentFraction = evt.received / evt.total;
            currentHasData = true;
            renderChain();
            return;
        }
        // done: this request settled.
        chainDone++;
        chainQueued = evt.queued != null ? evt.queued : Math.max(0, chainQueued - 1);
        currentFraction = 0;
        currentHasData = false;
        if (evt.command === 'config') configDone = true;
        renderChain();
        maybeRetire();
    }

    // A (re)connect must not inherit chain state from the previous link.
    function resetChain() {
        chainDone = 0;
        chainQueued = 0;
        currentFraction = 0;
        currentHasData = false;
        configDone = false;
        chainStartedAt = 0;
        if (hideTimer) { window.clearTimeout(hideTimer); hideTimer = null; }
        hideBar();
    }

    window.addEventListener('load', function () {
        let row = document.querySelector('.row');
        if (!row || document.getElementById('bleConnect')) return;
        let button = document.createElement('button');
        button.setAttribute('id', 'bleConnect');
        button.setAttribute('type', 'button');
        button.textContent = 'Connect BLE';
        let status = document.createElement('span');
        status.setAttribute('class', 'value');
        status.setAttribute('id', 'bleStatus');
        status.textContent = 'HTTP API';
        row.appendChild(button);
        row.appendChild(status);
        button.addEventListener('click', function () {
            if (halmetBle.isConnected()) {
                halmetBle.disconnect();
                return;
            }
            halmetBle.connect().catch(function (error) {
                alert('Unable to connect over BLE: ' + (error.message || error));
            });
        });
        halmetBle.addConnectListener(function (connected) {
            button.textContent = connected ? 'Disconnect BLE' : 'Connect BLE';
            // The BLE-only board advertises both the API service and the
            // NAVLinkBlue stream service under one device name.
            status.textContent = connected ? 'BLE connected' : 'HTTP API';
            // A (re)connect must not serve stale cached polls, and must not
            // inherit the previous link's progress-bar chain state.
            if (!connected) { clearPollCache(); resetChain(); }
        });
        halmetBle.addProgressListener(onProgress);
    });
}());