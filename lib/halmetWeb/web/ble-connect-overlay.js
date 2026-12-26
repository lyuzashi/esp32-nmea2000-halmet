/*
 * HALMET BLE connect overlay (halmet-owned - lib/halmetWeb).
 *
 * On page load the raw core interface is an unpopulated shell until the
 * board connects over BLE. This overlay covers it with a clean splash:
 * title, connection status and a Connect button (the user gesture
 * WebBluetooth requires). It hides once the link is up (giving the config
 * chain a moment to populate the UI) and reappears on disconnect.
 *
 * Reuses the core overlay CSS (.overlayContainer / .overlay / .overlayContent
 * / .overlayButtons - same look as the admin-password prompt), so core files
 * stay untouched.
 *
 * Fallback: when WebBluetooth is unavailable (non-secure context, unsupported
 * browser) the overlay explains why and offers "Continue anyway", so the user
 * is never trapped behind it. If the BLE bundle itself is missing, no overlay
 * is shown at all (raw UI, old behaviour).
 */
(function () {
    'use strict';

    var HIDE_DELAY_MS = 1200; // let the config chain start populating first
    var CONNECT_LABEL = 'Connect to board';

    var container = null;
    var statusEl = null;
    var connectBtn = null;
    var dismissBtn = null;
    var safariBtn = null;
    var isHidden = true;
    var connecting = false;

    function build() {
        container = document.createElement('div');
        container.className = 'overlayContainer';
        container.id = 'bleConnectOverlayContainer';

        var card = document.createElement('div');
        card.className = 'overlay';

        var content = document.createElement('div');
        content.className = 'overlayContent';
        content.style.textAlign = 'center';
        content.style.minWidth = '17em';

        var h = document.createElement('h2');
        h.textContent = 'HALMET';
        h.style.marginBottom = '0.3em';
        content.appendChild(h);

        statusEl = document.createElement('div');
        statusEl.id = 'bleConnectStatus';
        statusEl.style.cssText = 'margin:0.6em 0;opacity:0.85;';
        content.appendChild(statusEl);

        var buttons = document.createElement('div');
        buttons.className = 'overlayButtons';
        buttons.style.justifyContent = 'center';

        connectBtn = document.createElement('button');
        connectBtn.id = 'bleConnectBtn';
        connectBtn.textContent = CONNECT_LABEL;
        connectBtn.addEventListener('click', onConnectClick);
        buttons.appendChild(connectBtn);

        dismissBtn = document.createElement('button');
        dismissBtn.id = 'bleConnectDismiss';
        dismissBtn.textContent = 'Continue anyway';
        dismissBtn.className = 'hidden';
        dismissBtn.addEventListener('click', hide);
        buttons.appendChild(dismissBtn);

        // "Open in Safari" handoff for Chrome-on-iOS (shown in init()): the
        // native share sheet lists Safari for any URL, so one tap moves this
        // page into the only iOS context where beacio can run - without
        // changing the default browser.
        safariBtn = document.createElement('button');
        safariBtn.id = 'bleConnectSafari';
        safariBtn.textContent = 'Open in Safari';
        safariBtn.className = 'hidden';
        safariBtn.addEventListener('click', onSafariClick);
        buttons.appendChild(safariBtn);

        content.appendChild(buttons);
        card.appendChild(content);
        container.appendChild(card);
        document.body.appendChild(container);
    }

    function setStatus(text) {
        if (statusEl) statusEl.textContent = text;
    }

    function show(status) {
        if (!container) build();
        isHidden = false;
        container.classList.remove('hidden');
        if (status !== undefined) setStatus(status);
    }

    function hide() {
        isHidden = true;
        if (container) container.classList.add('hidden');
    }

    function resetButton() {
        connecting = false;
        if (connectBtn) {
            connectBtn.disabled = false;
            connectBtn.textContent = CONNECT_LABEL;
        }
    }

    function onConnectClick() {
        if (connecting || !window.halmetBle) return;
        connecting = true;
        connectBtn.disabled = true;
        connectBtn.textContent = 'Connecting...';
        setStatus('Waiting for the browser device picker...');
        var p = window.halmetBle.connect();
        if (p && p.then) {
            p.then(function () {
                setStatus('Connected - loading data...');
                setTimeout(hide, HIDE_DELAY_MS);
            }, function (err) {
                resetButton();
                var msg = (err && err.message) ? err.message : String(err);
                // Cancelling the picker is the common case - stay friendly.
                setStatus(/cancel|user|gesture/i.test(msg)
                    ? 'Not connected.'
                    : 'Connect failed: ' + msg);
            });
        } else {
            // No promise support: rely on the connect listener; clear the
            // busy state after a generous timeout so we never wedge.
            setTimeout(resetButton, 30000);
        }
    }

    function onSafariClick() {
        // x-safari-https:// is Safari's private URL scheme (registered in
        // Safari's Info.plist): navigating to it hands the page straight to
        // Safari, regardless of the default browser - no share sheet, no
        // "Open App" guessing. Confirmed on iOS 15/17/18+ (iOS 16 is the
        // known gap). Must run inside the tap handler: custom-scheme
        // navigation without a user gesture is unreliable. iOS may ask
        // "Open in Safari?" once - that single system confirm is expected.
        location.href = location.href.replace(/^https?:\/\//, 'x-safari-https://');
    }

    function init() {
        if (!window.halmetBle) return; // BLE bundle missing: leave the raw UI alone
        if (document.getElementById('bleConnectOverlayContainer')) return;

        if (typeof navigator === 'undefined' || !navigator.bluetooth) {
            // WebBluetooth unavailable - explain and offer an escape so the
            // overlay can never trap the user. On iOS the message points at
            // the only working BLE path: a Safari tab with the beacio
            // extension (standalone web apps cannot run Safari extensions).
            // Chrome-on-iOS gets its own message: home-screen shortcuts open
            // in the DEFAULT browser, so a Chrome default silently lands the
            // user here - tell them exactly how to fix it.
            show();
            const ua = navigator.userAgent;
            const ios = /iPhone|iPad|iPod/.test(ua) ||
                (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
            const chromeIOS = /CriOS/.test(ua);
            let msg;
            if (chromeIOS) {
                msg = 'Chrome on iOS cannot run the beacio Bluetooth extension. ' +
                    'Tap "Open in Safari" to hand this page to Safari, or set ' +
                    'Safari as the default browser (Settings > Apps > Default Apps > ' +
                    'Browser) so the home-screen icon opens in Safari directly.';
                if (safariBtn) safariBtn.classList.remove('hidden');
            } else if (ios) {
                msg = 'Bluetooth on iPhone/iPad runs through Safari with the beacio extension - installed web apps cannot use it. Open this page in Safari with beacio enabled.';
            } else {
                msg = 'WebBluetooth is not available here. It needs a secure ' +
                    'context (https:// or localhost) and a Bluetooth-capable browser.';
            }
            setStatus(msg);
            connectBtn.disabled = true;
            dismissBtn.classList.remove('hidden');
            return;
        }

        build();
        show('Not connected.');

        if (window.halmetBle.addConnectListener) {
            window.halmetBle.addConnectListener(function (connected) {
                if (connected) {
                    resetButton();
                    if (!isHidden) {
                        setStatus('Connected - loading data...');
                        setTimeout(hide, HIDE_DELAY_MS);
                    }
                } else {
                    resetButton();
                    show('Disconnected.');
                }
            });
        }
    }

    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', init);
    } else {
        init();
    }
}());