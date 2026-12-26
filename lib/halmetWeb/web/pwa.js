/*
 * HALMET PWA bootstrap (halmet-owned - lib/halmetWeb).
 *
 * Registers the service worker when one actually exists - i.e. on the
 * static export (GitHub Pages, or a test host serving dist/ under any
 * path). The dev server has no sw.js, so dev never registers: a
 * cache-first SW would hide live-edited JS during development.
 *
 * The probe (relative HEAD) works under any host and any base path,
 * including an nginx subpath like /halmet/.
 *
 * Why "display": "browser" in the manifest (not standalone): on iOS a
 * standalone web app cannot run Safari extensions, and beacio's Web
 * Bluetooth bridge IS a Safari extension - the home-screen shortcut must
 * open a Safari tab for BLE to work at all.
 */
(function () {
    'use strict';
    if (!('serviceWorker' in navigator)) return;
    window.addEventListener('load', function () {
        fetch('sw.js', { method: 'HEAD' }).then(function (r) {
            if (!r || !r.ok) return;   // no export here (dev server) - skip
            return navigator.serviceWorker.register('sw.js').catch(function (e) {
                console.warn('HALMET PWA: service worker registration failed:', e);
            });
        }).catch(function () { /* sw.js not reachable - not a PWA host */ });
    });
}());
