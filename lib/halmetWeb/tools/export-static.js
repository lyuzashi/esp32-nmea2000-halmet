#!/usr/bin/env node
/*
 * Export a static-hostable HALMET web UI bundle.
 *
 * Produces a directory suitable for GitHub Pages / Cloudflare Pages:
 *   index.html, index.js, index.css, config.json, xdrconfig.json, md5.js
 *   firmware.json (optional, when a firmware bin is found/provided)
 *   <firmware>.bin (optional copy)
 *
 * Usage:
 *   node lib/halmetWeb/tools/export-static.js --out dist
 *   node lib/halmetWeb/tools/export-static.js --out dist --bin .pio/build/halmet-ble/halmet-ble-dev20261222-update.bin
 */
'use strict';
const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..', '..', '..'); // repo root
const WEB = path.join(ROOT, 'web');
const GEN = path.join(ROOT, 'lib', 'generated');
const HALMET_INI = path.join(ROOT, 'lib', 'halmettask', 'platformio.ini');

function arg(name, def) {
  const i = process.argv.indexOf(name);
  if (i < 0) return def;
  return process.argv[i + 1] || def;
}
function has(name) { return process.argv.indexOf(name) >= 0; }

function parseIniList(file, key) {
  try {
    const content = fs.readFileSync(file, 'utf8');
    const m = content.match(new RegExp('^' + key + '=(.+)$', 'm'));
    if (!m) return [];
    return m[1].split(/[\n,]/).map(s => s.trim()).filter(Boolean);
  } catch (e) { return []; }
}
function taskFiles(itemName) {
  const rt = [];
  let dirs = [];
  try { dirs = fs.readdirSync(path.join(ROOT, 'lib')); } catch (e) { return rt; }
  dirs.filter(d => d.indexOf('task') >= 0).sort().forEach(d => {
    const f = path.join(ROOT, 'lib', d, itemName);
    if (fs.existsSync(f)) rt.push(path.join('lib', d, itemName));
  });
  return rt;
}
function assemble(list) {
  const parts = [];
  list.forEach(rel => {
    const f = path.join(ROOT, rel);
    if (fs.existsSync(f)) parts.push(fs.readFileSync(f));
    else console.error('[export] missing ' + rel);
  });
  return Buffer.concat(parts.map(p => Buffer.isBuffer(p) ? p : Buffer.from(p)));
}
function cp(src, dst) {
  fs.mkdirSync(path.dirname(dst), { recursive: true });
  fs.copyFileSync(src, dst);
  console.log('[export] ' + path.relative(ROOT, dst));
}
function write(dst, buf) {
  fs.mkdirSync(path.dirname(dst), { recursive: true });
  fs.writeFileSync(dst, buf);
  console.log('[export] ' + path.relative(ROOT, dst));
}

const out = path.resolve(ROOT, arg('--out', 'dist-halmet-web'));
const binArg = arg('--bin', null);
const noBin = has('--no-bin');

const customJs = parseIniList(HALMET_INI, 'custom_js');
const customCss = parseIniList(HALMET_INI, 'custom_css');
const JS_LIST = ['web/index.js'].concat(taskFiles('index.js'), customJs);
const CSS_LIST = ['web/index.css'].concat(taskFiles('index.css'), customCss);

fs.mkdirSync(out, { recursive: true });
// --- PWA meta injection (build output only - the web/index.html source
// stays pristine). The tag set + rationale live in tools/pwa-inject.js,
// shared with the dev server so they never drift apart.
const pwa = require('./pwa-inject');
const indexHtml = fs.readFileSync(path.join(WEB, 'index.html'), 'utf8');
write(path.join(out, 'index.html'), Buffer.from(pwa.injectPwaMeta(indexHtml)));
cp(path.join(WEB, 'md5.js'), path.join(out, 'md5.js'));
write(path.join(out, 'index.js'), assemble(JS_LIST));
write(path.join(out, 'index.css'), assemble(CSS_LIST));

const cfg = fs.existsSync(path.join(GEN, 'config.json'))
  ? path.join(GEN, 'config.json') : path.join(WEB, 'config.json');
cp(cfg, path.join(out, 'config.json'));
if (fs.existsSync(path.join(WEB, 'xdrconfig.json'))) {
  cp(path.join(WEB, 'xdrconfig.json'), path.join(out, 'xdrconfig.json'));
}

// --- N2K Stream dashboard ESM bundles -------------------------------------
// halmet-libraries.js loads './halmet_preact.js' (dynamic import) and
// './halmet_canboat.js' (fetch -> blob import). In HTTP mode the BOARD serves
// these from the firmware-embedded .gz files with Content-Encoding: gzip;
// static hosting does no such negotiation, so the export gunzips them into
// plain .js next to index.html. The SW precaches both (see SHELL), which is
// what finally makes the dashboard work offline over HTTPS.
['halmet_preact.js.gz', 'halmet_canboat.js.gz'].forEach(function (g) {
  const src = path.join(GEN, g);
  if (!fs.existsSync(src)) {
    console.error('[export] missing ' + g + ' (run a firmware build first) - the N2K Stream dashboard will not load');
    return;
  }
  write(path.join(out, g.replace(/\.gz$/, '')), zlib.gunzipSync(fs.readFileSync(src)));
});

function findBin() {
  if (binArg) return path.resolve(ROOT, binArg);
  const dir = path.join(ROOT, '.pio/build/halmet-ble');
  if (!fs.existsSync(dir)) return null;
  const bins = fs.readdirSync(dir).filter(n => /-update\.bin$/.test(n)).sort();
  return bins.length ? path.join(dir, bins[bins.length - 1]) : null;
}

// post.py names images <fwname>-<version>-update.bin (fwname=halmet-ble).
// The version is dev<date> for branch builds or the git tag (v stripped)
// for releases: halmet-ble-0.1.0-update.bin -> "0.1.0".
function versionFromBinName(name) {
  const base = name.replace(/-update\.bin$/, '');
  const prefix = 'halmet-ble-';
  return base.startsWith(prefix) ? base.slice(prefix.length) : base;
}

if (!noBin) {
  const bin = findBin();
  if (bin && fs.existsSync(bin)) {
    const name = path.basename(bin);
    cp(bin, path.join(out, name));
    const meta = { version: versionFromBinName(name) || null, url: name, file: name, fwtype: 'halmet-ble', size: fs.statSync(bin).size };
    write(path.join(out, 'firmware.json'), JSON.stringify(meta, null, 2) + '\n');
  } else {
    console.log('[export] no firmware bin found (pass --bin or build halmet-ble); skipping firmware.json');
  }
}

// --- PWA assets: manifest, icons, service worker -------------------------
const ASSETS = path.join(ROOT, 'lib', 'halmetWeb', 'assets');
pwa.PWA_ASSETS.forEach(function (f) {
    const src = path.join(ASSETS, f);
    if (fs.existsSync(src)) cp(src, path.join(out, f));
    else console.error('[export] missing PWA asset ' + f);
});

// Service worker with a per-build cache name so a new deploy always wins
// over a stale shell. Build id: firmware version when a bin was found,
// otherwise today's date.
const swBin = noBin ? null : findBin();
const swVer = swBin ? versionFromBinName(path.basename(swBin)) : null;
// Cache id: unique per DEPLOY, not per firmware version. A web-only release
// re-deploys the SAME firmware version - without a per-deploy id the old
// shell would keep winning under cache-first. CI sets HALMET_BUILD_ID; local
// exports fall back to the bin version, then the date.
const buildId = process.env.HALMET_BUILD_ID || swVer || ('dev' + new Date().toISOString().slice(0, 10).replace(/-/g, ''));
const swTemplate = fs.readFileSync(path.join(__dirname, 'sw.js.template'), 'utf8');
write(path.join(out, 'sw.js'), Buffer.from(swTemplate.split('__BUILDID__').join(buildId)));
console.log('[export] PWA: manifest + icons + sw.js (cache "' + buildId + '")');

console.log('[export] done -> ' + out);
console.log('[export] serve over HTTPS (or localhost) for WebBluetooth.');
