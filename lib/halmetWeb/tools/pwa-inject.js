'use strict';
/*
 * Shared PWA meta injection for the HALMET web bundle (halmet-owned).
 *
 * Used by BOTH the static exporter (tools/export-static.js) and the dev
 * server (halmet-dev-server.js) so the injected tags never drift apart.
 *
 * Deliberately NO apple-mobile-web-app-capable and NO display:standalone
 * in the manifest: on iOS those turn the home-screen shortcut into a
 * standalone web app, where Safari extensions (beacio's Web Bluetooth
 * bridge) cannot run. display:browser keeps Add-to-Home-Screen opening a
 * Safari tab - the only iOS context where BLE works.
 *
 * Note: the dev server serves these tags + the assets below but NOT sw.js
 * (a cache-first worker under a fixed dev cache name would hide live
 * edits). pwa.js probes for sw.js, 404s in dev, and simply doesn't
 * register - install/A2HS testing works; offline-cache testing belongs on
 * the exported bundle.
 */

const PWA_META_TAGS = [
    '<link rel="manifest" href="manifest.webmanifest">',
    '<meta name="theme-color" content="#1f6feb">',
    '<link rel="apple-touch-icon" href="apple-touch-icon.png">',
    '<meta name="apple-mobile-web-app-title" content="HALMET">',
    '<meta name="apple-mobile-web-app-status-bar-style" content="default">'
].join('\n');

// The installable set served next to index.html (sw.js is generated into
// the static export only - see the note above).
const PWA_ASSETS = [
    'manifest.webmanifest',
    'apple-touch-icon.png',
    'icon-192.png',
    'icon-512.png'
];

function injectPwaMeta(html) {
    return html.indexOf('</head>') >= 0
        ? html.replace('</head>', PWA_META_TAGS + '\n</head>')
        : PWA_META_TAGS + '\n' + html;
}

module.exports = { PWA_META_TAGS: PWA_META_TAGS, PWA_ASSETS: PWA_ASSETS, injectPwaMeta: injectPwaMeta };
