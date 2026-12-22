/**
 * Halmet Dashboard - Library Loader
 * 
 * ESM modules bundled into firmware for offline support.
 * Must be loaded first before other dashboard files.
 */

// === Local embedded ESM bundles ===
// halmet_preact.js: preact + hooks + htm (bundled together)
// halmet_canboat.js: canboat parser + formatter (single bundle, ~320 KB gzipped)
//
// Relative URLs (not absolute "/..."): the UI is served from the site root in
// local dev but is also reachable behind a reverse proxy on a sub-path (e.g.
// https://host/halmet/). An absolute path would drop the proxy prefix and 404,
// which is exactly how the N2K Stream tab failed to load. These bundles live
// next to index.html/index.js, so a "./" specifier resolves correctly at the
// root and under any sub-path - mirroring web/index.html's own relative
// src="index.js" / href="index.css". import() (preact) and fetch() (canboat)
// both resolve "./" against the page/module directory.
const HD_PREACT_BUNDLE_URL = './halmet_preact.js';
const HD_CANBOAT_URL = './halmet_canboat.js';
const HD_CANBOAT_STATUS_EVENT = 'halmet:canboat-status';

let hdCanboatPromise = null;

/**
 * Load ESM module from local embedded file
 */
async function hdLoadModule(url) {
    try {
        return await import(url);
    } catch (e) {
        console.error('Halmet: Failed to load module', url, e);
        throw e;
    }
}

function hdEmitCanboatStatus(detail) {
    window.dispatchEvent(new CustomEvent(HD_CANBOAT_STATUS_EVENT, { detail }));
}

/**
 * Load heavy canboat module on demand. The browser streams the response with
 * native back-pressure; the <progress> bar is fed from byte counts when the
 * server provides Content-Length, otherwise it just toggles loading/ready.
 */
function hdLoadCanboat() {
    if (!hdCanboatPromise) {
        hdCanboatPromise = (async () => {
            console.log('Halmet: loading canboat bundle...');
            hdEmitCanboatStatus({ state: 'loading', current: 0, total: 1 });

            const res = await fetch(HD_CANBOAT_URL);
            if (!res.ok) {
                throw new Error(`HTTP ${res.status} fetching ${HD_CANBOAT_URL}`);
            }

            // Stream the body so we can emit progress while bytes arrive.
            const totalHeader = res.headers.get('Content-Length');
            const total = totalHeader ? parseInt(totalHeader, 10) : 0;
            const reader = res.body && res.body.getReader ? res.body.getReader() : null;
            let blob;
            if (reader) {
                const chunks = [];
                let received = 0;
                // Indeterminate progress when total unknown (gzip after-decode size hidden).
                hdEmitCanboatStatus({ state: 'loading', current: 0, total: total || 1 });
                while (true) {
                    const { done, value } = await reader.read();
                    if (done) break;
                    chunks.push(value);
                    received += value.length;
                    if (total > 0) {
                        hdEmitCanboatStatus({ state: 'loading', current: received, total });
                    }
                }
                blob = new Blob(chunks, { type: 'text/javascript' });
            } else {
                blob = await res.blob();
            }

            const blobUrl = URL.createObjectURL(blob);
            try {
                const mod = await import(blobUrl);
                console.log('Halmet: canboat module imported');
                hdEmitCanboatStatus({ state: 'ready', current: 1, total: 1 });
                return mod;
            } finally {
                URL.revokeObjectURL(blobUrl);
            }
        })().catch((err) => {
            hdCanboatPromise = null;
            hdEmitCanboatStatus({ state: 'error', current: 0, total: 1, error: String(err) });
            throw err;
        });
    }
    return hdCanboatPromise;
}
