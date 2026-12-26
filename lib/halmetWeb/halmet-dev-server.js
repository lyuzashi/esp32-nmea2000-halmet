#!/usr/bin/env node
/*
 * HALMET dev server (halmet-owned - tools/halmet-dev-server.js)
 *
 * Node-only replacement for the old python halmet-dev.py. Lives in
 * lib/halmetWeb - start it from there:
 *
 *     cd lib/halmetWeb && npm run dev                 # BLE mode, port 4174
 *     cd lib/halmetWeb && npm run dev -- 192.168.1.5  # + HTTP/WS proxy
 *     npm run dev --prefix lib/halmetWeb -- 192.168.1.5 8080
 *
 * Features:
 * - Serves the UI from the root URL. /index.js and /index.css are assembled
 *   on the fly from web/ + the custom_js/custom_css lists in
 *   lib/halmettask/platformio.ini (which include the lib/halmetWeb BLE
 *   wrapper), so JS/CSS edits show up on browser reload without any build.
 * - /config.json serves the merged lib/generated/config.json and regenerates
 *   it via `pio run -e halmet -t compiledb` when a config source changes.
 * - /api/* and /ws are proxied to the board when an IP is given; without one
 *   they fail with a hint (the BLE adapter handles /api/* client-side).
 * - No npm dependencies - Node built-ins only.
 */
'use strict';

const http = require('http');
const fs = require('fs');
const path = require('path');
const net = require('net');
const { spawn } = require('child_process');

const ROOT = path.resolve(__dirname, '..', '..'); // repo root (this file is lib/halmetWeb/)
const GEN = path.join(ROOT, 'lib', 'generated');
const WEB = path.join(ROOT, 'web');
const ASSETS = path.join(ROOT, 'lib', 'halmetWeb', 'assets');
// Shared with the static exporter so the injected PWA tags never drift
const pwa = require('./tools/pwa-inject');
const PWA_ASSETS = pwa.PWA_ASSETS;

// --- arguments: [board-ip] [port] ---
const boardArg = (process.argv[2] && ['none', '-'].indexOf(process.argv[2]) < 0)
    ? process.argv[2] : null;
const port = parseInt(process.argv[3] || '4174', 10);

// --- parse custom_js/custom_css from the halmet platformio.ini ---
function parseIniList(file, key) {
    try {
        const content = fs.readFileSync(file, 'utf8');
        const m = content.match(new RegExp('^' + key + '=(.+)$', 'm'));
        if (!m) return [];
        return m[1].split(/[\n,]/).map(s => s.trim()).filter(Boolean);
    } catch (e) {
        return [];
    }
}
const HALMET_INI = path.join(ROOT, 'lib', 'halmettask', 'platformio.ini');
const customJs = parseIniList(HALMET_INI, 'custom_js');
const customCss = parseIniList(HALMET_INI, 'custom_css');

// task directories with their own index.js/index.css (mirrors the core
// createUserItemList(["web"]+userTaskDirs, ...) bundle order)
function taskFiles(itemName) {
    const rt = [];
    let dirs = [];
    try {
        dirs = fs.readdirSync(path.join(ROOT, 'lib'));
    } catch (e) {
        return rt;
    }
    dirs.filter(d => d.indexOf('task') >= 0).sort().forEach(d => {
        const f = path.join(ROOT, 'lib', d, itemName);
        if (fs.existsSync(f)) rt.push(path.join('lib', d, itemName));
    });
    return rt;
}

const JS_LIST = ['web/index.js'].concat(taskFiles('index.js'), customJs);
const CSS_LIST = ['web/index.css'].concat(taskFiles('index.css'), customCss);

// --- on-the-fly bundle assembly (matches joinFiles: raw concatenation) ---
function assemble(list) {
    const parts = [];
    list.forEach(rel => {
        try {
            parts.push(fs.readFileSync(path.join(ROOT, rel)));
        } catch (e) {
            console.error('[dev] bundle: missing ' + rel);
        }
    });
    return Buffer.concat(parts.map(p => Buffer.isBuffer(p) ? p : Buffer.from(p)));
}

// --- merged config staleness + regeneration via pio compiledb ---
let regenProc = null;
function configSources() {
    const rt = [path.join(WEB, 'config.json')];
    try {
        fs.readdirSync(path.join(ROOT, 'lib')).forEach(d => {
            const f = path.join(ROOT, 'lib', d, 'config.json');
            if (fs.existsSync(f)) rt.push(f);
        });
    } catch (e) { /* ignore */ }
    return rt;
}
function configStale() {
    const gen = path.join(GEN, 'config.json');
    let genM = 0;
    try {
        genM = fs.statSync(gen).mtimeMs;
    } catch (e) {
        return true;
    }
    return configSources().some(f => {
        try { return fs.statSync(f).mtimeMs > genM; } catch (e) { return false; }
    });
}
function maybeRegenConfig() {
    if (regenProc || !configStale()) return;
    console.log('[dev] config sources changed - regenerating merged config (pio compiledb)...');
    regenProc = spawn('pio', ['run', '-e', 'halmet', '-t', 'compiledb'],
        { cwd: ROOT, stdio: 'ignore' });
    regenProc.on('close', code => {
        regenProc = null;
        // compiledb drops compile_commands.json in the repo root - remove it
        // again so the tree stays clean (it is gitignored anyway)
        try { fs.unlinkSync(path.join(ROOT, 'compile_commands.json')); } catch (e) { }
        console.log('[dev] config regeneration finished (' + code + ')');
    });
    regenProc.on('error', () => {
        regenProc = null;
        console.log('[dev] pio not found on PATH - run a firmware build to regenerate config');
    });
}

// --- static file helpers ---
const TYPES = {
    '.html': 'text/html',
    '.js': 'application/javascript',
    '.css': 'text/css',
    '.json': 'application/json',
    '.webmanifest': 'application/manifest+json',
    '.png': 'image/png',
    '.jpg': 'image/jpeg',
    '.gif': 'image/gif',
    '.svg': 'image/svg+xml',
    '.ico': 'image/x-icon',
    '.bin': 'application/octet-stream',
    '.wasm': 'application/wasm'
};
function contentType(p) {
    return TYPES[path.extname(p).toLowerCase()] || 'application/octet-stream';
}
function sendFile(res, file, isGz, forceType) {
    fs.readFile(file, (err, data) => {
        if (err) {
            res.writeHead(500, { 'Content-Type': 'text/plain' });
            res.end('read error');
            return;
        }
        const headers = { 'Cache-Control': 'no-store' };
        if (isGz) {
            headers['Content-Type'] = contentType(file.slice(0, -3));
            headers['Content-Encoding'] = 'gzip';
        } else {
            headers['Content-Type'] = forceType || contentType(file);
        }
        res.writeHead(200, headers);
        res.end(data);
    });
}
// lib/generated first (fresh build artifacts, .gz supported), then web/
function resolveStatic(relPath) {
    const candidates = [
        [path.join(GEN, relPath), false],
        [path.join(GEN, relPath + '.gz'), true],
        [path.join(WEB, relPath), false],
        [path.join(WEB, relPath + '.gz'), true]
    ];
    for (const pair of candidates) {
        const f = pair[0];
        try {
            if (fs.statSync(f).isFile()) return { file: f, isGz: pair[1] };
        } catch (e) { /* try next */ }
    }
    return null;
}

// --- HTTP API proxy ---
function proxyApi(req, res) {
    if (!boardArg) {
        res.writeHead(502, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify({
            error: 'No board configured - start with an IP for HTTP proxy, ' +
                'or use BLE (Connect BLE button)'
        }));
        return;
    }
    const preq = http.request({
        host: boardArg,
        port: 80,
        path: req.url,
        method: req.method,
        headers: Object.assign({}, req.headers, { host: boardArg })
    }, pres => {
        res.writeHead(pres.statusCode, pres.headers);
        pres.pipe(res);
    });
    preq.on('error', e => {
        if (!res.headersSent) {
            res.writeHead(502, { 'Content-Type': 'application/json' });
        }
        res.end(JSON.stringify({ error: 'Bad gateway: ' + e.message }));
    });
    preq.setTimeout(10000, () => {
        preq.destroy(new Error('Gateway timeout'));
    });
    req.pipe(preq);
}

// --- HTTP server ---
const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://localhost');
    const p = u.pathname;

    if (p.toLowerCase().indexOf('/api/') === 0) return proxyApi(req, res);

    if (p === '/' || p === '/index.html') {
        // Serve with the PWA meta tags injected (the same set the static
        // export ships) so Add-to-Home-Screen install testing works from
        // the dev/proxy URL. The web/index.html source stays pristine.
        try {
            const html = fs.readFileSync(path.join(WEB, 'index.html'), 'utf8');
            res.writeHead(200, {
                'Content-Type': 'text/html',
                'Cache-Control': 'no-store'
            });
            res.end(Buffer.from(pwa.injectPwaMeta(html)));
        } catch (e) {
            res.writeHead(500, { 'Content-Type': 'text/plain' });
            res.end('read error');
        }
        return;
    }
    if (p === '/index.js') {
        res.writeHead(200, {
            'Content-Type': 'application/javascript',
            'Cache-Control': 'no-store'
        });
        res.end(assemble(JS_LIST));
        return;
    }
    if (p === '/index.css') {
        res.writeHead(200, {
            'Content-Type': 'text/css',
            'Cache-Control': 'no-store'
        });
        res.end(assemble(CSS_LIST));
        return;
    }
    if (p === '/config.json') {
        maybeRegenConfig();
        const gen = path.join(GEN, 'config.json');
        const file = fs.existsSync(gen) ? gen : path.join(WEB, 'config.json');
        return sendFile(res, file, false, 'application/json');
    }
    if (p === '/xdrconfig.json') {
        return sendFile(res, path.join(WEB, 'xdrconfig.json'), false,
            'application/json');
    }

    // Hosted-OTA convenience: serve firmware.json / .bin from local build output
    // so the Update tab can "check for update" during local dev.
    if (p === '/firmware.json' || /\.bin$/i.test(p)) {
        const buildDir = path.join(ROOT, '.pio', 'build', 'halmet-ble');
        if (p === '/firmware.json') {
            // ALWAYS regenerate from the freshest *-update.bin (by mtime) so a
            // rebuild is served immediately. A stale firmware.json left in the
            // build dir must never shadow a fresh build - that is the whole
            // point of "reload a fresh build while the server is running".
            try {
                let best = null, bestMtime = 0;
                for (const n of fs.readdirSync(buildDir)) {
                    if (!/-update\.bin$/.test(n)) continue;
                    const st = fs.statSync(path.join(buildDir, n));
                    if (st.mtimeMs > bestMtime) { bestMtime = st.mtimeMs; best = n; }
                }
                if (best) {
                    const st = fs.statSync(path.join(buildDir, best));
                    const m = best.match(/(dev\d{8})/);
                    const meta = { version: m ? m[1] : null, url: best, fwtype: 'halmet-ble', size: st.size };
                    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
                    res.end(JSON.stringify(meta, null, 2));
                    return;
                }
            } catch (e) { /* no build yet */ }
        } else {
            const relBuild = path.normalize(p.slice(1));
            const bf = path.join(buildDir, relBuild);
            if (relBuild.indexOf('..') < 0) {
                try {
                    if (fs.statSync(bf).isFile()) return sendFile(res, bf, false);
                } catch (e) { /* fall through */ }
            }
        }
    }

    // PWA install assets (manifest + icons) - the same files the static
    // export ships, served from lib/halmetWeb/assets. Deliberately NO sw.js
    // route in dev: a cache-first service worker under a fixed dev cache
    // name would serve stale JS and break live-edit testing. pwa.js probes
    // for sw.js, gets a 404, and simply doesn't register - install/A2HS
    // works from the proxy URL; offline-cache testing belongs on the
    // exported bundle (or the Pages deploy).
    if (PWA_ASSETS.some(function (a) { return p === '/' + a; })) {
        const f = path.join(ASSETS, path.basename(p));
        if (fs.existsSync(f)) return sendFile(res, f, false);
    }

    // generic static: lib/generated first, then web/ (with .gz fallback)
    const rel = path.normalize(p.slice(1));
    if (rel.indexOf('..') >= 0) {
        res.writeHead(403, { 'Content-Type': 'text/plain' });
        res.end('forbidden');
        return;
    }
    const hit = resolveStatic(rel);
    if (hit) return sendFile(res, hit.file, hit.isGz);

    console.log('[dev] 404 ' + p);
    res.writeHead(404, { 'Content-Type': 'text/plain' });
    res.end('Not found');
});

// --- WebSocket proxy: raw byte pump for /ws (no dependencies) ---
server.on('upgrade', (req, clientSocket, head) => {
    if (!req.url.startsWith('/ws') || !boardArg) {
        clientSocket.destroy();
        return;
    }
    const upstream = net.connect(80, boardArg, () => {
        let header = req.method + ' ' + req.url + ' HTTP/1.1\r\n';
        Object.keys(req.headers).forEach(k => {
            header += k + ': ' + req.headers[k] + '\r\n';
        });
        header += '\r\n';
        upstream.write(header);
        if (head && head.length) upstream.write(head);
        upstream.pipe(clientSocket);
        clientSocket.pipe(upstream);
    });
    upstream.on('error', () => clientSocket.destroy());
    clientSocket.on('error', () => upstream.destroy());
});

// --- source watcher (polling; JS/CSS need no rebuild - served live) ---
const watchFiles = [
    path.join(WEB, 'index.html'),
    path.join(WEB, 'index.js'),
    path.join(WEB, 'index.css'),
    path.join(WEB, 'md5.js')
].concat(customJs, customCss).map(f => path.isAbsolute(f) ? f : path.join(ROOT, f))
    .concat(configSources());
const mtimes = new Map();
setInterval(() => {
    watchFiles.forEach(f => {
        let m = 0;
        try {
            m = fs.statSync(f).mtimeMs;
        } catch (e) {
            return;
        }
        const prev = mtimes.get(f);
        if (prev === undefined) {
            mtimes.set(f, m);
            return;
        }
        if (m > prev) {
            mtimes.set(f, m);
            const rel = path.relative(ROOT, f);
            if (rel.slice(-'config.json'.length) === 'config.json') {
                console.log('[dev] ' + rel + ' changed');
                maybeRegenConfig();
            } else {
                console.log('[dev] ' + rel + ' changed - reload browser (served live)');
            }
        }
    });
}, 2000);

// --- startup ---
server.on('error', e => {
    if (e.code === 'EADDRINUSE') {
        console.error('[dev] port ' + port + ' in use - stop the old server or pass ' +
            'another port: npm run dev -- ' + (boardArg || 'none') + ' <port>');
        process.exit(1);
    }
    throw e;
});
server.listen(port, () => {
    console.log('==================================================');
    console.log(' HALMET dev server');
    console.log(' URL:       http://localhost:' + port + '/');
    console.log(' Bundle:    web/index.js + ' + taskFiles('index.js').length +
        ' task + ' + customJs.length + ' custom_js files');
    customJs.forEach(f => console.log('            + ' + f));
    console.log(' Config:    lib/generated/config.json (auto-regen on change)');
    console.log(' API proxy: ' + (boardArg ? 'http://' + boardArg + '/api' :
        'off (BLE mode - use the Connect BLE button)'));
    console.log(' WS proxy:  ' + (boardArg ? 'ws://' + boardArg + '/ws' : 'off'));
    console.log('==================================================');
});