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

    // otaStatus poll with one retry: CTRL replies ride notifications, which
    // the ATT layer does not acknowledge - a single reply can be lost on a
    // busy link (observed: poll 1 answered, poll 2 lost). One retry makes
    // transient losses a non-event; two failures mean the fast path is
    // genuinely unusable here -> tag for the slow-mode fallback.
    async function pollOtaStatus() {
        try {
            return await window.halmetBle.otaCommand('otaStatus', undefined, 10000);
        } catch (e) {
            console.warn('HALMET OTA: otaStatus poll failed (' +
                (e && e.message ? e.message : e) + ') - retrying');
            try {
                return await window.halmetBle.otaCommand('otaStatus', undefined, 10000);
            } catch (e2) {
                e2.otaFastProblem = true;
                throw e2;
            }
        }
    }

    // reject if a promise does not settle in time (hang guard for the
    // no-response write path, which otherwise has no timeout at all)
    function withTimeout(promise, ms, what) {
        return new Promise(function (resolve, reject) {
            let timer = setTimeout(function () {
                reject(new Error(what + ' timed out after ' + ms + ' ms'));
            }, ms);
            promise.then(function (value) {
                clearTimeout(timer);
                resolve(value);
            }, function (error) {
                clearTimeout(timer);
                reject(error);
            });
        });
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

    let passwordPrompter = null;   // override hook (tests)

    function defaultPasswordPrompter() {
        // window.prompt shows the password in plain text - use a masked modal
        return new Promise(function (resolve) {
            let overlay = document.createElement('div');
            overlay.style.cssText = 'position:fixed;left:0;top:0;right:0;bottom:0;' +
                'background:rgba(0,0,0,0.55);z-index:10000;display:flex;' +
                'align-items:center;justify-content:center;';
            let box = document.createElement('div');
            box.style.cssText = 'background:#1e1e1e;color:#eee;padding:18px 22px;' +
                'border-radius:8px;font-family:sans-serif;font-size:14px;';
            let label = document.createElement('div');
            label.textContent = 'HALMET admin password (firmware update):';
            label.style.marginBottom = '10px';
            let input = document.createElement('input');
            input.type = 'password';
            input.style.cssText = 'width:220px;padding:6px;margin-right:8px;';
            let okBtn = document.createElement('button');
            okBtn.textContent = 'OK';
            let cancelBtn = document.createElement('button');
            cancelBtn.textContent = 'Cancel';
            cancelBtn.style.marginLeft = '8px';
            function finish(val) {
                document.removeEventListener('keydown', onKey, true);
                if (overlay.parentNode) overlay.parentNode.removeChild(overlay);
                resolve(val);
            }
            function onKey(e) {
                if (e.key === 'Enter') finish(input.value);
                else if (e.key === 'Escape') finish(null);
            }
            okBtn.addEventListener('click', function () { finish(input.value); });
            cancelBtn.addEventListener('click', function () { finish(null); });
            document.addEventListener('keydown', onKey, true);
            let row = document.createElement('div');
            row.appendChild(input);
            row.appendChild(okBtn);
            row.appendChild(cancelBtn);
            box.appendChild(label);
            box.appendChild(row);
            overlay.appendChild(box);
            document.body.appendChild(overlay);
            input.focus();
        });
    }

    function getPassword() {
        // core's saveAdminPass stores the plaintext password in localStorage
        let stored = null;
        try { stored = window.localStorage.getItem('adminPass'); } catch (e) { }
        if (stored) return Promise.resolve(stored);
        let prompter = passwordPrompter || defaultPasswordPrompter;
        return Promise.resolve(prompter()).then(function (val) {
            if (val === null || val === undefined) {
                throw new Error('password prompt cancelled');
            }
            return val;
        });
    }

    // fast-mode burst size in chunks. The board's NimBLE rx pool holds ~50
    // packets and its flash-write rate (~1.5-2 ms/chunk) is comparable to the
    // client's no-response send rate - bursts much beyond ~16 chunks overflow
    // the pool and drop the tail (observed: stall at 51 chunks).
    const BURST_CHUNKS = 16;

    // Blind pacing per burst instead of feedback polling. The board sustains
    // ~50+ KiB/s (it kept up with Chrome's no-response firehose), so a 65 ms
    // pause per 2.9 KB burst (~45 KiB/s) keeps its rx pool from ever filling
    // - drops become a non-event and the imgHash gate stays the backstop.
    // Mid-stream polling is counterproductive: notifications get lost while
    // the link is busy with WNR traffic (the API characteristic's INDICATE
    // replies are ATT-acked and never time out - CTRL's NOTIFY replies are
    // not), so every lost reply costs a 10 s timeout. Verification happens
    // once at the end, on a quiet link, where replies are reliable.
    const BURST_PAUSE_MS = 65;

    async function sha256Hex(bytes) {
        if (!window.crypto || !window.crypto.subtle) return null;
        let digest = await window.crypto.subtle.digest('SHA-256', bytes);
        return Array.from(new Uint8Array(digest))
            .map(function (b) { return b.toString(16).padStart(2, '0'); })
            .join('');
    }

    // slow path: write-with-response per chunk (the ATT ack is the flow
    // control) - works with firmware predating the fast mode
    async function streamSlow(whole, chunk, onProgress) {
        for (let off = 0; off < whole.length; off += chunk) {
            await window.halmetBle.otaWriteChunk(whole.slice(off, off + chunk));
            if (onProgress) onProgress(Math.min(off + chunk, whole.length), whole.length);
        }
    }

    // fast path: write-without-response bursts paced by otaStatus polls.
    // The CTRL write serialises against queued DATA writes on the board, so
    // each poll is an accurate checkpoint; a stall means dropped chunks ->
    // throw so the caller can abort and restart the upload. The imgHash
    // check on the board is the final safety net before the boot switch.
    async function streamFast(whole, chunk, onProgress) {
        let sent = 0;
        const burst = chunk * BURST_CHUNKS;
        let resumes = 0;
        let burstCount = 0;
        console.log('HALMET OTA: fast stream start: ' + whole.length + ' bytes, chunk ' +
            chunk + ', burst ' + burst + ', pause ' + BURST_PAUSE_MS + ' ms');
        while (sent < whole.length) {
            // --- one stretch: blind-paced no-response writes, no polling ---
            while (sent < whole.length) {
                let end = Math.min(sent + burst, whole.length);
                let burstStart = Date.now();
                for (let off = sent; off < end; off += chunk) {
                    try {
                        await withTimeout(
                            window.halmetBle.otaWriteChunkFast(whole.slice(off, off + chunk)),
                            10000, 'firmware write');
                    } catch (e) {
                        // a hanging/failed no-response write means this
                        // platform's WNR path is unusable - fall back to slow
                        e.otaFastProblem = true;
                        throw e;
                    }
                }
                let burstMs = Date.now() - burstStart;
                sent = end;
                burstCount++;
                if (burstCount === 1 || burstCount % 25 === 0 || sent >= whole.length) {
                    console.log('HALMET OTA: burst ' + burstCount + ' @ ' + sent + '/' +
                        whole.length + ' (' + burstMs + ' ms)');
                }
                // a burst that takes ages means the no-response path is
                // crawling - bail out so the caller can fall back to slow
                if (burstMs > 15000) {
                    let err = new Error('firmware writes too slow (' + burstMs + ' ms/burst)');
                    err.otaFastProblem = true;
                    throw err;
                }
                if (onProgress) onProgress(sent, whole.length);
                await sleep(BURST_PAUSE_MS);
            }
            // --- quiet link: verify the board received the whole stretch ---
            let env = await pollOtaStatus();
            let waited = 0;
            let lastWritten = -1;
            let stuckPolls = 0;
            while (env && env.written < sent && waited < 8000) {
                // stuck detection: a draining backlog shows progress between
                // polls; frozen written means dropped chunks -> resume now
                if (env.written === lastWritten) {
                    stuckPolls++;
                    if (stuckPolls >= 3) break;
                } else {
                    stuckPolls = 0;
                    lastWritten = env.written;
                }
                await sleep(50);
                env = await pollOtaStatus();
                waited += 50;
            }
            if (!env || env.error) {
                throw new Error('otaStatus: ' + JSON.stringify(env));
            }
            if (env.written < sent) {
                // tail drops (rx-pool overflow): the board's written offset
                // is intact - rewind and re-stream the dropped tail (bounded;
                // a mid-stream hole would show a non-chunk-aligned offset and
                // is rejected -> the caller restarts the session)
                if (resumes >= 10 || env.written % chunk !== 0 || env.written > sent) {
                    throw new Error('board stalled at ' + env.written + '/' + sent + ' bytes');
                }
                resumes++;
                console.warn('HALMET OTA: tail drop detected - resuming from ' +
                    env.written + '/' + sent);
                sent = env.written;
            } else {
                console.log('HALMET OTA: stream verified: ' + sent + ' bytes on the board');
            }
        }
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
        if (!window.halmetBle.isOtaReady() && window.halmetBle.reattachOta) {
            // the board may have attached its OTA characteristics after we
            // connected (init order) - retry the attachment once
            try { await window.halmetBle.reattachOta(); } catch (e) { }
        }
        if (!window.halmetBle.isOtaReady()) {
            throw new Error('board does not offer BLE OTA (old firmware?)');
        }

        // 1. resolve the firmware source (whole image in memory - it is at
        // most ~1.3 MB and both streaming modes + the hash work off the buffer)
        let whole;
        if (opts.file) {
            whole = new Uint8Array(await opts.file.arrayBuffer());
        } else if (opts.bytes) {
            whole = opts.bytes;
        } else if (opts.url) {
            whole = await fetchFirmwareBytes(opts.url, opts.onStatus);
        } else {
            throw new Error('upload needs opts.file, opts.bytes or opts.url');
        }
        let total = whole.length;
        if (!total) throw new Error('empty firmware image');

        // 2. password FIRST - the prompt can take a while, and the board's
        // checkPass salt window is only ~32 s wide, so the status fetch
        // (which carries the salt) must stay close to otaBegin
        let password = (opts.password !== undefined) ? opts.password : await getPassword();

        // 3. status + capabilities: version, fast-mode support
        let status = await getStatus();
        let current = status.version || '?';
        if (opts.expectedVersion && opts.expectedVersion === current) {
            if (!window.confirm('Board already runs ' + current + ' - upload anyway?')) {
                throw new Error('cancelled (same version)');
            }
        }
        let fastMode = false;
        try {
            let caps = await window.halmetBle.request('capabilities');
            caps = (caps && typeof caps === 'object') ? caps : {};
            fastMode = caps.bleOtaFast === 'true';
        } catch (e) { /* board without capabilities - slow mode */ }
        // the image hash gates the board's boot-partition switch (fast mode);
        // WebCrypto requires a secure context (https or localhost)
        let imgHash = null;
        if (fastMode) {
            imgHash = await sha256Hex(whole);
            if (!imgHash) {
                fastMode = false;
                console.warn('HALMET OTA: WebCrypto unavailable - using slow mode');
            }
        }
        console.log('HALMET OTA: mode = ' +
            (fastMode ? 'fast (burst+poll+hash)' : 'slow (write-with-response)'));
        // same algorithm as the core UI's verifyPass: MD5(salt + password);
        // the salt is fetched as late as possible (its window is ~32 s)
        let salt = status.salt || '';
        let hash = salt ? md5(salt + password) : '';

        // 4. otaBegin (board auths the hash and starts the free OTA partition)
        console.log('HALMET OTA: otaBegin (' + total + ' bytes) ...');
        let env = await window.halmetBle.otaCommand('otaBegin', { size: total, _hash: hash }, 15000);
        if (!env || !env.ok) {
            throw new Error('otaBegin rejected: ' + ((env && env.error) || 'no response'));
        }
        console.log('HALMET OTA: otaBegin accepted');

        // 5. stream the image. Fast mode resumes from the board's written
        // offset after tail drops (WNR queue overflow); a session that cannot
        // recover aborts and restarts with a FRESH auth hash (the salt window
        // expires while users sit on prompts). The live navlink stream is
        // paused meanwhile - notification traffic competes with the OTA
        // stream for BLE bandwidth and the board's host task.
        let chunk = Math.max(20, Math.min((status.mtu || 185) - 3, 512));
        let t0 = Date.now();
        let streamed = false;
        // NOTE: no stream pause during the upload - the unawaited CCC write
        // was a suspect for the Chrome GATT stalls (and a bench with no N2K
        // traffic has nothing to contend with). ble-transport keeps
        // pauseStream/resumeStream for a future awaited + paced use.
        for (let attempt = 1; attempt <= 3 && !streamed; attempt++) {
            try {
                if (fastMode) await streamFast(whole, chunk, opts.onProgress);
                else await streamSlow(whole, chunk, opts.onProgress);
                streamed = true;
            } catch (e) {
                if (attempt === 3) throw e;
                console.warn('HALMET OTA: stream attempt ' + attempt + ' failed (' +
                    (e && e.message ? e.message : e) + ') - restarting');
                if (fastMode && e.otaFastProblem) {
                    fastMode = false;
                    console.warn('HALMET OTA: fast mode unusable on this platform - ' +
                        'falling back to slow mode');
                }
                await window.halmetBle.otaCommand('otaAbort', undefined, 15000);
                // refresh the salt: the checkPass window (~32 s) expired
                let retryStatus = await getStatus();
                let retrySalt = retryStatus.salt || '';
                let retryHash = retrySalt ? md5(retrySalt + password) : '';
                let retryEnv = await window.halmetBle.otaCommand('otaBegin',
                    { size: total, _hash: retryHash }, 15000);
                if (!retryEnv || !retryEnv.ok) {
                    throw new Error('otaBegin rejected on retry: ' +
                        ((retryEnv && retryEnv.error) || '?'));
                }
            }
        }
        let el = (Date.now() - t0) / 1000;
        let rate = el > 0.05 ? (total / 1024 / el).toFixed(1) : '?';
        console.log('HALMET OTA: streamed ' + total + ' bytes in ' + el.toFixed(1) +
            's (' + rate + ' KiB/s)');

        // 5. sanity check the received state on the board
        env = await pollOtaStatus();
        if (!env || env.written !== total || !env.active || env.error) {
            throw new Error('upload state mismatch: ' + JSON.stringify(env));
        }

        // 6. otaEnd: the board verifies the image, switches the boot partition
        // and reboots ~800ms later. A disconnect around it is EXPECTED.
        let rebooting = false;
        try {
            let endArgs = imgHash ? { imgHash: imgHash } : undefined;
            env = await window.halmetBle.otaCommand('otaEnd', endArgs, 120000);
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
                // right after a reboot the platform may serve a stale GATT
                // view (or the board is still attaching services) - retry
                // with OTA reattachment instead of failing on the first try
                for (let attempt = 1; attempt <= 4; attempt++) {
                    try {
                        let result = await verifyNow();
                        window.alert('Update complete.\nNow running: ' + result.versionAfter +
                            (result.otaFresh ? '' : '\n(warning: OTA state not fresh)'));
                        return;
                    } catch (e) {
                        if (attempt === 4) {
                            window.alert('Could not verify after update: ' +
                                (e && e.message ? e.message : e));
                            pendingOta = info;   // keep the flag for a later attempt
                            return;
                        }
                        console.warn('HALMET OTA: verification attempt ' + attempt +
                            ' failed (' + (e && e.message ? e.message : e) + ') - retrying');
                        await sleep(3000);
                        if (window.halmetBle.reattachOta) {
                            try { await window.halmetBle.reattachOta(); } catch (e2) { }
                        }
                    }
                }
            })();
        });
    }

    // --- hosted firmware update (static site / GitHub Pages / Cloudflare Pages) ---
    // firmware.json lives next to the page (same origin, no CORS):
    //   {"version":"dev20261222","url":"halmet-ble-dev20261222-update.bin","fwtype":"halmet-ble"}
    // The page can be hosted on the internet; at the boat the user connects to the
    // ESP32 over WebBluetooth and installs the downloaded image via BLE OTA.
    function getCurrentVersion() {
        let el = document.querySelector('.status-version');
        let v = el ? (el.textContent || '').trim() : '';
        return (v && v !== '---') ? v : null;
    }

    async function fetchFirmwareMeta(metaUrl) {
        let resp = await fetch(metaUrl || META_URL, { cache: 'no-store' });
        if (!resp.ok) throw new Error('firmware metadata not found: HTTP ' + resp.status);
        let meta = await resp.json();
        if (!meta || !meta.url) throw new Error('firmware.json has no "url"');
        return meta;
    }

    async function fetchFirmwareBytes(url, onStatus) {
        if (onStatus) onStatus('Downloading firmware...');
        let resp = await fetch(url, { cache: 'no-store' });
        if (!resp.ok) throw new Error('download failed: HTTP ' + resp.status);
        const total = parseInt((resp.headers && resp.headers.get && resp.headers.get('content-length')) || '0', 10) || 0;
        if (!resp.body || !resp.body.getReader) {
            let buf = new Uint8Array(await resp.arrayBuffer());
            if (onStatus) onStatus('Downloaded ' + buf.length + ' bytes');
            return buf;
        }
        const reader = resp.body.getReader();
        const chunks = [];
        let received = 0;
        while (true) {
            const part = await reader.read();
            if (part.done) break;
            chunks.push(part.value);
            received += part.value.length;
            if (onStatus) {
                if (total) onStatus('Downloading firmware: ' + (100 * received / total).toFixed(1) + '%');
                else onStatus('Downloading firmware: ' + received + ' bytes');
            }
        }
        let out = new Uint8Array(received);
        let off = 0;
        for (let i = 0; i < chunks.length; i++) { out.set(chunks[i], off); off += chunks[i].length; }
        if (onStatus) onStatus('Downloaded ' + received + ' bytes');
        return out;
    }

    let otaBusy = false;   // suppresses the comparison auto-refresh during/after an install

    function renderHostedUpdate(meta, err) {
        let box = document.getElementById('hostedUpdateBox');
        if (!box) return;
        let latestEl = document.getElementById('hostedLatestVersion');
        let statusEl = document.getElementById('hostedUpdateStatus');
        let btn = document.getElementById('hostedUpdateBtn');
        let current = getCurrentVersion();
        if (err) {
            if (latestEl) latestEl.textContent = '(unavailable)';
            if (statusEl) statusEl.textContent = 'Web firmware unavailable - no update offered.';
            if (btn) btn.disabled = true;
            console.warn('HALMET OTA: firmware metadata error:', err);
            return;
        }
        let latest = (meta && meta.version) ? String(meta.version) : '?';
        if (latestEl) latestEl.textContent = latest;
        let cmp = '';
        if (!current) cmp = 'Connect to board to compare versions.';
        else if (latest === '?' ) cmp = 'Latest version unknown.';
        else if (current === latest) cmp = 'Board is up to date (' + current + ').';
        else cmp = 'Update available: ' + current + ' → ' + latest;
        if (meta && meta.fwtype) cmp += '  [' + meta.fwtype + ']';
        if (statusEl) statusEl.textContent = cmp;
        if (btn) btn.disabled = !(meta && meta.url);
        box._meta = meta || null;
    }

    async function checkHostedUpdate() {
        let statusEl = document.getElementById('hostedUpdateStatus');
        if (statusEl) statusEl.textContent = 'Checking for update...';
        try {
            let meta = await fetchFirmwareMeta();
            renderHostedUpdate(meta, null);
            return meta;
        } catch (e) {
            let msg = (e && e.message) ? e.message : String(e);
            renderHostedUpdate(null, msg);
            return null;
        }
    }

    async function installHostedUpdate() {
        let btn = document.getElementById('hostedUpdateBtn');
        let statusEl = document.getElementById('hostedUpdateStatus');
        let progressEl = document.getElementById('uploadDone');
        if (btn) btn.disabled = true;
        otaBusy = true;   // keep the comparison auto-refresh from clobbering the install status
        try {
            let meta = await fetchFirmwareMeta();
            renderHostedUpdate(meta, null);
            if (!window.halmetBle || !window.halmetBle.isConnected()) {
                throw new Error('Connect to the board over BLE first');
            }
            if (statusEl) statusEl.textContent = 'Downloading ' + (meta.version || 'firmware') + '...';
            let result = await upload({
                url: meta.url,
                expectedVersion: meta.version,
                onStatus: function (msg) { if (statusEl) statusEl.textContent = msg; },
                onProgress: function (done, total) {
                    if (progressEl) progressEl.style.width = (100 * done / total).toFixed(1) + '%';
                    if (statusEl) statusEl.textContent = 'Uploading to board: ' + (100 * done / total).toFixed(1) + '%';
                }
            });
            if (progressEl) progressEl.style.width = '100%';
            if (statusEl) statusEl.textContent = 'Upload accepted. Board rebooting - reconnect to verify.';
            if (result && result.needsReconnect) {
                window.alert('Firmware uploaded and accepted by the board.\nThe board is rebooting - click Connect to reconnect and see the new version.');
            }
        } catch (e) {
            let msg = (e && e.message) ? e.message : String(e);
            if (statusEl) statusEl.textContent = 'Update failed: ' + msg;
            if (!/cancelled/.test(msg)) window.alert('Update failed: ' + msg);
        } finally {
            if (btn) btn.disabled = false;
        }
    }

    function wireHostedUpdateUi() {
        let page = document.getElementById('updatePage');
        if (!page || document.getElementById('hostedUpdateBox')) return;

        // One clean update flow: the hosted "Install from web" path replaces
        // the core's local-file upload chrome (the intercept in wireUpdateTab
        // simply goes dormant). The shared progress bar (#uploadDone) stays.
        // Remove these hides to bring the file picker back.
        function hideRow(el, scope) {
            let row = (el && el.closest) ? (el.closest(scope || '.row') || el) : el;
            if (row) row.style.display = 'none';
        }
        hideRow(document.getElementById('uploadFile'));
        hideRow(document.getElementById('imageProperties'));
        hideRow(document.getElementById('uploadBin'), '.buttons');

        let box = document.createElement('div');
        box.id = 'hostedUpdateBox';
        box.style.cssText = 'margin-top:14px;padding-top:10px;border-top:1px solid #444;';

        function row(label, valueId, valueText) {
            let r = document.createElement('div');
            r.className = 'row';
            let l = document.createElement('span');
            l.className = 'label';
            l.textContent = label;
            let v = document.createElement('span');
            v.className = 'value';
            if (valueId) v.id = valueId;
            v.textContent = valueText;
            r.appendChild(l);
            r.appendChild(v);
            return r;
        }
        box.appendChild(row('web version', 'hostedLatestVersion', '(not checked)'));

        let status = document.createElement('div');
        status.id = 'hostedUpdateStatus';
        status.style.cssText = 'margin:6px 0;opacity:0.9;';
        status.textContent = 'Checking for update...';
        box.appendChild(status);

        let buttons = document.createElement('div');
        buttons.className = 'buttons';
        let checkBtn = document.createElement('button');
        checkBtn.id = 'hostedCheckBtn';
        checkBtn.textContent = 'Check for update';
        checkBtn.addEventListener('click', function (ev) {
            ev.preventDefault();
            otaBusy = false;
            checkHostedUpdate();
        });
        let installBtn = document.createElement('button');
        installBtn.id = 'hostedUpdateBtn';
        installBtn.textContent = 'Install from web';
        installBtn.addEventListener('click', function (ev) { ev.preventDefault(); installHostedUpdate(); });
        buttons.appendChild(checkBtn);
        buttons.appendChild(installBtn);
        box.appendChild(buttons);

        page.appendChild(box);

        // Auto-check when metadata is present (static-hosted mode), but don't be noisy on device.
        checkHostedUpdate().catch(function () { });
        // Re-render comparison when status updates (version becomes known after BLE connect).
        window.setInterval(function () {
            let meta = box._meta;
            if (meta && !otaBusy) renderHostedUpdate(meta, null);
        }, 2000);

        // After an OTA the board reboots and the user reconnects - resume the
        // comparison refresh and show the (new) version once they do.
        if (window.halmetBle && window.halmetBle.addConnectListener) {
            window.halmetBle.addConnectListener(function (connected) {
                if (connected && otaBusy) {
                    otaBusy = false;
                    let meta = box._meta;
                    if (meta) renderHostedUpdate(meta, null);
                }
            });
        }
    }

    window.halmetOta = {
        upload: upload,
        uploadFromHost: uploadFromHost,
        verifyNow: verifyNow,
        hasPendingOta: function () { return !!pendingOta; },
        setPasswordPrompter: function (fn) { passwordPrompter = fn; }
    };

    function init() {
        wireUpdateTab();
        wirePostRebootVerification();
        wireHostedUpdateUi();
    }
    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', init);
    } else {
        init();
    }
}());