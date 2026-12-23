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

    function bleRoute(url, init) {
        let path = apiPathname(url);
        let query = url.searchParams;
        let method = (init && init.method ? init.method : 'GET').toUpperCase();
        let promise;
        if (path === 'api/status') promise = halmetBle.request('status');
        else if (path === 'api/config') promise = halmetBle.request('config');
        else if (path === 'api/capabilities') promise = halmetBle.request('capabilities');
        else if (path === 'api/converterInfo') promise = halmetBle.request('converterInfo');
        else if (path === 'api/boatData') promise = halmetBle.request('boatData');
        else if (path === 'api/boatDataString') promise = halmetBle.request('boatDataString');
        else if (path === 'api/n2kDeviceList') promise = halmetBle.request('n2kDeviceList');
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
        });
    });
}());