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
cp(path.join(WEB, 'index.html'), path.join(out, 'index.html'));
cp(path.join(WEB, 'md5.js'), path.join(out, 'md5.js'));
write(path.join(out, 'index.js'), assemble(JS_LIST));
write(path.join(out, 'index.css'), assemble(CSS_LIST));

const cfg = fs.existsSync(path.join(GEN, 'config.json'))
  ? path.join(GEN, 'config.json') : path.join(WEB, 'config.json');
cp(cfg, path.join(out, 'config.json'));
if (fs.existsSync(path.join(WEB, 'xdrconfig.json'))) {
  cp(path.join(WEB, 'xdrconfig.json'), path.join(out, 'xdrconfig.json'));
}

function findBin() {
  if (binArg) return path.resolve(ROOT, binArg);
  const dir = path.join(ROOT, '.pio/build/halmet-ble');
  if (!fs.existsSync(dir)) return null;
  const bins = fs.readdirSync(dir).filter(n => /-update\.bin$/.test(n)).sort();
  return bins.length ? path.join(dir, bins[bins.length - 1]) : null;
}

if (!noBin) {
  const bin = findBin();
  if (bin && fs.existsSync(bin)) {
    const name = path.basename(bin);
    cp(bin, path.join(out, name));
    const m = name.match(/(dev\d{8,})/);
    const meta = { version: m ? m[1] : null, url: name, file: name, fwtype: 'halmet-ble', size: fs.statSync(bin).size };
    write(path.join(out, 'firmware.json'), JSON.stringify(meta, null, 2) + '\n');
  } else {
    console.log('[export] no firmware bin found (pass --bin or build halmet-ble); skipping firmware.json');
  }
}

console.log('[export] done -> ' + out);
console.log('[export] serve over HTTPS (or localhost) for WebBluetooth.');
