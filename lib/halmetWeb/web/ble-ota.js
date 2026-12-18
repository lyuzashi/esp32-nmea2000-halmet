/*
 * HALMET BLE OTA client (halmet-owned - lib/halmetWeb).
 *
 * High-level firmware update over BLE on top of halmetBle (ble-transport.js):
 * admin-hash auth, chunked upload with progress, disconnect-tolerant otaEnd
 * (the board verifies the image, switches the boot partition and reboots
 * ~800ms later), and post-reboot verification once the user reconnects.
 *
 * Update-tab wiring: when the board is connected and offers OTA, the core
 * XHR upload path is intercepted (window capture phase on #uploadBin) and
 * replaced by the BLE stream - core files stay untouched.
 *
 * Static-host flow: serve firmware.json next to the page (same origin => no
 * CORS): {"version":"dev20261218","url":"halmet-ble-update.bin"} then
 * halmetOta.uploadFromHost() compares versions and streams the image.
 * Exposed as window.halmetOta.
 */
(function () {
    'use strict';

    const META_URL = 'firmware.json';
    let pendingOta = null;   // {versionBefore} while awaiting post-reboot verification

    function sleep(ms) {
        return new Promise(function (resolve) { setTimeout(resolve, ms); });
    }

    async function getStatus() {
        // ble-transport unwraps status envelopes into a plain object
        let status = await window.halmetBle.request('status');
        return (status && typeof status === 'object') ? status : {};
    }

    function md5(text) {
        if (typeof window.MD5 === 'function') return window.MD5(text);
        throw new Error('MD5 implementation not available (md5.js not loaded)');
    }

    function getPassword() {
        // core's saveAdminPass stores the plaintext password in localStorage
        let stored = null;
        try { stored = window.localStorage.getItem('adminPass'); } catch (e) { }
        if (stored) return Promise.resolve(stored);
        return Promise.resolve(window.prompt('HALMET admin password (for firmware update):') || '');
    }

    /**
     * Upload firmware over BLE.
     * opts: { file?: File|Blob, bytes?: Uint8Array, url?: string,
     *         expectedVersion?: string, password?: string,
     *         onProgress?: (done, total) => void }
     * The board always reboots after otaEnd, so the result carries
     * needsReconnect: verification happens after the user reconnects.
     */
    async function upload(opts) {
        if (!window.halmetBle || !window.halmetBle.isConnected()) {
            throw new Error('not connected to a board');
        }
        if (!window.halmetBle.isOtaReady()) {
            throw new Error('board does not offer BLE OTA (old firmware?)');
        }

        // 1. resolve the firmware source
        let total, readChunk;
        if (opts.file) {
            total = opts.file.size;
            readChunk = async function (off, len) {
                return new Uint8Array(await opts.file.slice(off, off + len).arrayBuffer());
            };
        } else if (opts.bytes) {
            total = opts.bytes.length;
            readChunk = async function (off, len) {
                return opts.bytes.slice(off, off + len);
            };
        } else if (opts.url) {
            let resp = await fetch(opts.url);
            if (!resp.ok) throw new Error('download failed: HTTP ' + resp.status);
            let buf = new Uint8Array(await resp.arrayBuffer());
            total = buf.length;
            readChunk = async function (off, len) { return buf.slice(off, off + len); };
        } else {
            throw new Error('upload needs opts.file, opts.bytes or opts.url');
        }
        if (!total) throw new Error('empty firmware image');

        // 2. status: current version + salt for the admin hash
        let status = await getStatus();
        let current = status.version || '?';
        if (opts.expectedVersion && opts.expectedVersion === current) {
            if (!window.confirm('Board already runs ' + current + ' - upload anyway?')) {
                throw new Error('cancelled (same version)');
            }
        }
        let password = (opts.password !== undefined) ? opts.password : await getPassword();
        let salt = status.salt || '';
        // same algorithm as the core UI's verifyPass: MD5(salt + password);
        // the board retries the 8-second time window 5x, so latency is fine
        let hash = salt ? md5(salt + password) : '';

        // 3. otaBegin (board auths the hash and starts the free OTA partition)
        let env = await window.halmetBle.otaCommand('otaBegin', { size: total, _hash: hash });
        if (!env || !env.ok) {
            throw new Error('otaBegin rejected: ' + ((env && env.error) || 'no response'));
        }

        // 4. stream the image; write-with-response is the flow control (each
        //    chunk is acked at the ATT level, so nothing can drop silently)
        let chunk = Math.max(20, Math.min((status.mtu || 185) - 3, 512));
        let done = 0;
        let t0 = Date.now();
        let lastLog = t0;
        for (let off = 0; off < total; off += chunk) {
            let part = await readChunk(off, chunk);
            await window.halmetBle.otaWriteChunk(part);
            done = Math.min(off + chunk, total);
            if (opts.onProgress) opts.onProgress(done, total);
            let now = Date.now();
            if (now - lastLog >= 5000) {
                lastLog = now;
                let rate = done / 1024 / ((now - t0) / 1000);
                console.log('HALMET OTA: ' + Math.round(done * 100 / total) +
                    '% (' + rate.toFixed(1) + ' KiB/s)');
            }
        }
        let el = (Date.now() - t0) / 1000;
        let rate = el > 0.05 ? (total / 1024 / el).toFixed(1) : '?';
        console.log('HALMET OTA: streamed ' + total + ' bytes in ' + el.toFixed(1) +
            's (' + rate + ' KiB/s)');

        // 5. sanity check the received state on the board
        env = await window.halmetBle.otaCommand('otaStatus');
        if (!env || env.written !== total || !env.active || env.error) {
            throw new Error('upload state mismatch: ' + JSON.stringify(env));
        }

        // 6. otaEnd: the board verifies the image, switches the boot partition
        // and reboots ~800ms later. A disconnect around it is EXPECTED.
        let rebooting = false;
        try {
            env = await window.halmetBle.otaCommand('otaEnd', undefined, 120000);
            if (!env || !env.ok) {
                throw new Error('otaEnd rejected: ' + ((env && env.error) || 'no response'));
            }
        } catch (e) {
            await sleep(1500);   // let the disconnect event land
            if (window.halmetBle.isConnected()) throw e;
            rebooting = true;
            console.log('HALMET OTA: board disconnected during otaEnd - rebooting (expected)');
        }
        pendingOta = { versionBefore: current, rebooting: rebooting };
        return { current: current, needsReconnect: true };
    }

    /** Post-reboot verification: fresh OTA state + the running version. */
    async function verifyNow() {
        let status = await getStatus();
        let env = await window.halmetBle.otaCommand('otaStatus', undefined, 15000);
        let ok = env && !env.active && !env.error;
        return { versionAfter: status.version, otaFresh: !!ok };
    }

    /**
     * Static-host flow: read firmware.json (same origin), compare versions and
     * upload the referenced image over BLE.
     */
    async function uploadFromHost(opts) {
        opts = opts || {};
        let resp = await fetch(opts.metaUrl || META_URL, { cache: 'no-store' });
        if (!resp.ok) throw new Error('firmware metadata not found: HTTP ' + resp.status);
        let meta = await resp.json();
        if (!meta.url) throw new Error('firmware.json has no url');
        return upload({
            url: meta.url,
            expectedVersion: meta.version,
            password: opts.password,
            onProgress: opts.onProgress
        });
    }

    // --- built-in Update tab wiring (BLE mode) ---
    function bleUpdateFlow(file, button) {
        let progressEl = document.getElementById('uploadDone');
        button.disabled = true;
        if (progressEl) progressEl.style.width = '0%';
        (async function () {
            try {
                let versionEl = document.querySelector('.status-version');
                let current = versionEl ? versionEl.textContent : '?';
                let proceed = window.confirm(
                    'Ready to update firmware over BLE?\n' +
                    'Current version: ' + current + '\n' +
                    'The board verifies the image before switching partitions and reboots.'
                );
                if (!proceed) return;
                let result = await upload({
                    file: file,
                    onProgress: function (done, total) {
                        if (progressEl) {
                            progressEl.style.width = (100 * done / total).toFixed(1) + '%';
                        }
                    }
                });
                if (progressEl) progressEl.style.width = '100%';
                if (result.needsReconnect) {
                    window.alert('Firmware uploaded and accepted by the board.\n' +
                        'The board is rebooting - click Connect to reconnect and see the new version.');
                }
            } catch (e) {
                window.alert('update error: ' + (e && e.message ? e.message : e));
            } finally {
                button.disabled = false;
            }
        })();
    }

    function wireUpdateTab() {
        // capture phase: runs before the core's own handler on the button
        window.addEventListener('click', function (ev) {
            let target = ev.target;
            if (!target || target.id !== 'uploadBin') return;
            if (!window.halmetBle || !window.halmetBle.isConnected() ||
                    !window.halmetBle.isOtaReady()) {
                return;   // HTTP mode (or no OTA): let the core handler run
            }
            let fileInput = document.getElementById('uploadFile');
            if (!fileInput || fileInput.files.length < 1) return;   // core shows its own hint
            ev.preventDefault();
            ev.stopPropagation();
            bleUpdateFlow(fileInput.files[0], target);
        }, true);
    }

    function wirePostRebootVerification() {
        if (!window.halmetBle || !window.halmetBle.addConnectListener) return;
        window.halmetBle.addConnectListener(function (connected) {
            if (!connected || !pendingOta) return;
            let info = pendingOta;
            pendingOta = null;
            (async function () {
                try {
                    let result = await verifyNow();
                    window.alert('Update complete.\nNow running: ' + result.versionAfter +
                        (result.otaFresh ? '' : '\n(warning: OTA state not fresh)'));
                } catch (e) {
                    window.alert('Could not verify after update: ' +
                        (e && e.message ? e.message : e));
                    pendingOta = info;   // keep the flag for a later reconnect
                }
            })();
        });
    }

    window.halmetOta = {
        upload: upload,
        uploadFromHost: uploadFromHost,
        verifyNow: verifyNow,
        hasPendingOta: function () { return !!pendingOta; }
    };

    function init() {
        wireUpdateTab();
        wirePostRebootVerification();
    }
    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', init);
    } else {
        init();
    }
}());