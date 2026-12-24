/*
 * HALMET BLE transport (halmet-owned - lib/halmetWeb).
 *
 * Pure BLE plumbing for the built-in web UI: device connection, the 3-byte
 * request/response framing used by halmetBleApitask, a serialised request
 * queue and envelope decoding. Exposed as window.halmetBle for
 * ble-adapter.js (fetch interception) and reusable by the standalone hosted
 * frontend later.
 *
 * Framing (matches lib/halmetBleApitask/GwHalmetBleApiTask.cpp):
 *   request : [flag=0][len lo][len hi][JSON payload]   (max 4096 bytes)
 *   response: [flag=0][len lo][len hi][JSON envelope]  chunked over notifications
 *   envelope: {"ok":true,"cmd":"...","id":"...","data":<payload>} or
 *             {"ok":false,"cmd":"...","error":"...","id":"..."}
 */
(function () {
    'use strict';

    const SERVICE_UUID = "f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801";
    const CHARACTERISTIC_UUID = "f1b7c6d1-4e77-4d32-9a5d-6de7a1b4c801";
    // NAVLink Blue stream service - navlinkBLE app compatible. The 16-bit
    // UUIDs 0xABF0/0xABF2 must be passed as canonical 128-bit UUIDs
    // (lowercase): this environment rejected both the bare hex form ('ABF0')
    // and the uppercase alias form ('0xABF0') as "Invalid Service name".
    // The canonical form is what the API service above already uses.
    const NAVLINK_SERVICE_UUID = "0000abf0-0000-1000-8000-00805f9b34fb";
    const NAVLINK_CHAR_UUID = "0000abf2-0000-1000-8000-00805f9b34fb";
    // OTA characteristics (halmetBleOtatask) live under the advertised API
    // service - no separate service, so no advertisement space or
    // optionalServices grant is needed. CTRL = JSON commands (write+notify),
    // DATA = raw firmware chunks (write + write-without-response).
    const OTA_CTRL_UUID = "f1b7c6d3-4e77-4d32-9a5d-6de7a1b4c801";
    const OTA_DATA_UUID = "f1b7c6d4-4e77-4d32-9a5d-6de7a1b4c801";
    const MAX_REQUEST_SIZE = 4096;
    const REQUEST_TIMEOUT_MS = 25000;

    let bleDevice = null;
    let bleCharacteristic = null;
    let bleRxBuffer = new Uint8Array(0);
    let bleExpectedLength = 0;
    let bleHeaderReceived = false;
    let bleWriteChunkSize = 20;
    let bleRequestId = 0;
    let bleRequestQueue = Promise.resolve();
    const blePending = new Map();
    const connectListeners = [];
    // Request progress (UI feedback): the config chain can take seconds over
    // BLE, so the transport reports lifecycle events and the adapter draws a
    // progress bar from them.
    const progressListeners = [];
    let bleCurrentCommand = '';   // command of the in-flight request (queue is serialised)
    let bleCurrentId = '';        // id of the in-flight request (progress correlation)
    let bleQueued = 0;            // requests enqueued but not settled (bar denominator)

    // Decrement the queue depth and build the 'done' progress event. Every
    // settle path (response, timeout, write error, oversize reject) must go
    // through here so the depth never drifts.
    function finishProgress(command, id) {
        bleQueued = Math.max(0, bleQueued - 1);
        return { phase: 'done', command: command, id: id, queued: bleQueued };
    }
    // NAVLink stream state (PDGY text lines over ABF2 notifications)
    let streamCharacteristic = null;
    let streamLineBuffer = '';
    const streamListeners = [];
    // OTA state (firmware update over the halmetBleOtatask service)
    let otaCtrlCharacteristic = null;
    let otaDataCharacteristic = null;
    let otaPending = null;   // in-flight CTRL command {resolve, reject, timer}
    let apiService = null;   // held for reattachOta()

    function removeConnectListener(fn) {
        for (let i = connectListeners.length - 1; i >= 0; i--) {
            if (connectListeners[i].fn === fn) connectListeners.splice(i, 1);
        }
    }

    function addConnectListener(fn, once) {
        connectListeners.push({ fn: fn, once: !!once });
    }

    function fireConnectListeners(connected) {
        connectListeners.slice().forEach(function (entry) {
            if (entry.once) removeConnectListener(entry.fn);
            try { entry.fn(connected); } catch (e) { console.error(e); }
        });
    }

    function addProgressListener(fn) {
        if (typeof fn === 'function') progressListeners.push(fn);
    }

    function fireProgress(evt) {
        progressListeners.slice().forEach(function (entry) {
            try { entry(evt); } catch (e) { /* UI feedback must never break transport */ }
        });
    }

    function decodeEnvelope(command, envelope) {
        if (!envelope || !envelope.ok) {
            throw new Error(envelope && envelope.error ? envelope.error : 'BLE API request failed');
        }
        if (command === 'status') {
            if (Number.isInteger(envelope.mtu) && envelope.mtu > 3) {
                bleWriteChunkSize = Math.max(20, envelope.mtu - 3);
            }
            // Status response is wrapped in envelope.data as a JSON string
            let statusData = envelope.data;
            if (typeof statusData === 'string') {
                try { statusData = JSON.parse(statusData); } catch (e) { }
            }
            if (statusData && typeof statusData === 'object') {
                if (Number.isInteger(statusData.mtu) && statusData.mtu > 3) {
                    bleWriteChunkSize = Math.max(20, statusData.mtu - 3);
                }
                return statusData;
            }
            // Fallback: try envelope directly (legacy format)
            let status = Object.assign({}, envelope);
            delete status.ok;
            delete status.cmd;
            delete status.id;
            return status;
        }
        let value = envelope.data;
        if (typeof value === 'string') {
            try { value = JSON.parse(value); } catch (e) { }
        }
        return value;
    }

    function receiveBleNotification(event) {
        let chunk = new Uint8Array(
            event.target.value.buffer,
            event.target.value.byteOffset,
            event.target.value.byteLength
        );
        let joined = new Uint8Array(bleRxBuffer.length + chunk.length);
        joined.set(bleRxBuffer);
        joined.set(chunk, bleRxBuffer.length);
        bleRxBuffer = joined;
        if (bleHeaderReceived && bleExpectedLength > 0) {
            fireProgress({ phase: 'data', command: bleCurrentCommand, id: bleCurrentId,
                           received: bleRxBuffer.length, total: bleExpectedLength,
                           queued: bleQueued });
        }

        while (true) {
            if (!bleHeaderReceived) {
                if (bleRxBuffer.length < 3) break;
                let type = bleRxBuffer[0];
                bleExpectedLength = bleRxBuffer[1] | (bleRxBuffer[2] << 8);
                bleRxBuffer = bleRxBuffer.slice(3);
                bleHeaderReceived = true;
                if (type !== 0) {
                    bleRxBuffer = new Uint8Array(0);
                    bleHeaderReceived = false;
                    return;
                }
                fireProgress({ phase: 'data', command: bleCurrentCommand, id: bleCurrentId,
                               received: bleRxBuffer.length, total: bleExpectedLength,
                               queued: bleQueued });
            }
            if (bleRxBuffer.length < bleExpectedLength) break;
            let payload = bleRxBuffer.slice(0, bleExpectedLength);
            bleRxBuffer = bleRxBuffer.slice(bleExpectedLength);
            bleHeaderReceived = false;
            bleExpectedLength = 0;
            try {
                let envelope = JSON.parse(new TextDecoder().decode(payload));
                let pending = blePending.get(envelope.id);
                if (pending) {
                    blePending.delete(envelope.id);
                    window.clearTimeout(pending.timer);
                    try {
                        pending.resolve(decodeEnvelope(pending.command, envelope));
                    } catch (error) {
                        pending.reject(error);
                    }
                    bleCurrentCommand = '';
                    bleCurrentId = '';
                    fireProgress(finishProgress(pending.command, envelope.id));
                }
            } catch (error) {
                console.error('Invalid BLE API response', error);
            }
        }
    }

    // --- NAVLink stream (raw PDGY text lines, not framed) ---
    let streamFirstLineLogged = false;
    function receiveStreamNotification(event) {
        let chunk = new Uint8Array(
            event.target.value.buffer,
            event.target.value.byteOffset,
            event.target.value.byteLength
        );
        streamLineBuffer += new TextDecoder().decode(chunk);
        // PDGY lines are CRLF-terminated; notifications can fragment them
        let idx;
        while ((idx = streamLineBuffer.indexOf('\r\n')) >= 0) {
            let line = streamLineBuffer.slice(0, idx);
            streamLineBuffer = streamLineBuffer.slice(idx + 2);
            if (line.length > 0) {
                if (!streamFirstLineLogged) {
                    streamFirstLineLogged = true;
                    console.log('HALMET BLE: first stream line received:', line.slice(0, 40));
                }
                streamListeners.slice().forEach(function (fn) {
                    try { fn(line); } catch (e) { console.error('stream listener', e); }
                });
            }
        }
        // Resync guard: never buffer an unbounded partial line
        if (streamLineBuffer.length > 2048) streamLineBuffer = '';
    }

    function writeStream(text) {
        if (!streamCharacteristic) {
            return Promise.reject(new Error('stream not available'));
        }
        return streamCharacteristic.writeValueWithResponse(new TextEncoder().encode(text));
    }

    // --- OTA (firmware update over halmetBleOtatask) ---
    function receiveOtaCtrlNotification(event) {
        let view = event.target.value;
        let env;
        try {
            // TextDecoder.decode takes (input, options) - wrap the DataView
            // in a Uint8Array view first (same pattern as the stream handler)
            env = JSON.parse(new TextDecoder().decode(
                new Uint8Array(view.buffer, view.byteOffset, view.byteLength)));
        } catch (e) {
            console.error('Invalid OTA CTRL response', e);
            return;
        }
        if (otaPending) {
            let pending = otaPending;
            otaPending = null;
            window.clearTimeout(pending.timer);
            pending.resolve(env);
        }
    }

    function otaCommand(command, args, timeoutMs) {
        return new Promise(function (resolve, reject) {
            if (!otaCtrlCharacteristic) {
                reject(new Error('OTA is not available'));
                return;
            }
            if (otaPending) {
                reject(new Error('OTA command already in flight'));
                return;
            }
            let payload = new TextEncoder().encode(
                JSON.stringify(Object.assign({ cmd: command }, args || {})));
            let timer = window.setTimeout(function () {
                otaPending = null;
                reject(new Error('OTA command timed out: ' + command));
            }, timeoutMs || 90000);
            otaPending = { resolve: resolve, reject: reject, timer: timer };
            otaCtrlCharacteristic.writeValueWithResponse(payload).catch(function (error) {
                if (otaPending && otaPending.timer === timer) {
                    window.clearTimeout(timer);
                    otaPending = null;
                    reject(error);
                }
            });
        });
    }

    function otaWriteChunk(bytes) {
        if (!otaDataCharacteristic) {
            return Promise.reject(new Error('OTA is not available'));
        }
        return otaDataCharacteristic.writeValueWithResponse(bytes);
    }

    // fast mode: no per-chunk ack - paced by otaStatus polls and gated by
    // the imgHash check on the board (see ble-ota.js)
    function otaWriteChunkFast(bytes) {
        if (!otaDataCharacteristic) {
            return Promise.reject(new Error('OTA is not available'));
        }
        return otaDataCharacteristic.writeValueWithoutResponse(bytes);
    }

    // Pause/resume the NAVLink stream - ble-ota.js pauses it during uploads
    // (notification traffic competes for BLE bandwidth and the board's host
    // task with the OTA stream).
    function pauseStream() {
        if (!streamCharacteristic || !streamCharacteristic.stopNotifications) return;
        return streamCharacteristic.stopNotifications().catch(function () { });
    }

    function resumeStream() {
        if (!streamCharacteristic || !streamCharacteristic.startNotifications) return;
        return streamCharacteristic.startNotifications().catch(function () { });
    }

    // Re-fetch the OTA characteristics from the (already connected) API
    // service - used when attachment failed at connect time (the board may
    // still have been attaching its OTA characteristics, or the platform
    // served a stale GATT view right after a reboot).
    function reattachOta() {
        if (!apiService) {
            return Promise.reject(new Error('not connected'));
        }
        otaCtrlCharacteristic = null;
        otaDataCharacteristic = null;
        return apiService.getCharacteristic(OTA_CTRL_UUID)
            .then(function (ctrl) {
                otaCtrlCharacteristic = ctrl;
                return ctrl.startNotifications().then(function () { return ctrl; });
            })
            .then(function (ctrl) {
                ctrl.addEventListener('characteristicvaluechanged', receiveOtaCtrlNotification);
                return apiService.getCharacteristic(OTA_DATA_UUID);
            })
            .then(function (data) {
                otaDataCharacteristic = data;
                console.log('HALMET BLE: OTA characteristics reattached');
            });
    }

    function request(command, args) {
        // Enqueue first: the depth is known before the request runs, so the
        // UI can show the full backlog ("N more behind this one") instead of
        // a bar that restarts from 0 for every request.
        bleQueued++;
        fireProgress({ phase: 'queued', command: command, queued: bleQueued });
        let execute = function () {
            return new Promise(function (resolve, reject) {
                if (!bleCharacteristic) {
                    fireProgress(finishProgress(command, null));
                    reject(new Error('BLE is not connected'));
                    return;
                }
                // Start each request from a clean reassembly state. A previous
                // request that timed out or was abandoned can leave partial
                // bytes buffered, and the board drops its in-flight response
                // when a new request arrives - stale bytes would otherwise
                // desync parsing and corrupt this response (the "one hiccup
                // poisons every later load" spiral).
                bleRxBuffer = new Uint8Array(0);
                bleExpectedLength = 0;
                bleHeaderReceived = false;
                let id = String(Date.now()) + '-' + (++bleRequestId);
                let request = Object.assign({ cmd: command, id: id }, args || {});
                let payload = new TextEncoder().encode(JSON.stringify(request));
                if (payload.length > MAX_REQUEST_SIZE) {
                    fireProgress(finishProgress(command, null));
                    reject(new Error('BLE request exceeds ' + MAX_REQUEST_SIZE + ' bytes'));
                    return;
                }
                let frame = new Uint8Array(payload.length + 3);
                frame[0] = 0;
                frame[1] = payload.length & 0xff;
                frame[2] = (payload.length >> 8) & 0xff;
                frame.set(payload, 3);
                let timer = window.setTimeout(function () {
                    blePending.delete(id);
                    fireProgress(finishProgress(command, id));
                    reject(new Error('BLE request timed out: ' + command));
                }, REQUEST_TIMEOUT_MS);
                blePending.set(id, {
                    command: command, resolve: resolve, reject: reject, timer: timer
                });
                bleCurrentCommand = command;
                bleCurrentId = id;
                fireProgress({ phase: 'start', command: command, id: id, queued: bleQueued });
                (async function () {
                    for (let offset = 0; offset < frame.length; offset += bleWriteChunkSize) {
                        await bleCharacteristic.writeValueWithResponse(
                            frame.slice(offset, offset + bleWriteChunkSize)
                        );
                    }
                })().catch(function (error) {
                    window.clearTimeout(timer);
                    blePending.delete(id);
                    fireProgress(finishProgress(command, id));
                    reject(error);
                });
            });
        };
        let result = bleRequestQueue.then(execute, execute);
        bleRequestQueue = result.catch(function () { });
        return result;
    }

    function resetState() {
        bleCharacteristic = null;
        streamCharacteristic = null;
        streamLineBuffer = '';
        otaCtrlCharacteristic = null;
        otaDataCharacteristic = null;
        apiService = null;
        if (otaPending) {
            window.clearTimeout(otaPending.timer);
            otaPending.reject(new Error('BLE disconnected'));
            otaPending = null;
        }
        bleDevice = null;
        bleRxBuffer = new Uint8Array(0);
        bleExpectedLength = 0;
        bleHeaderReceived = false;
        bleCurrentCommand = '';
        bleCurrentId = '';
        blePending.forEach(function (pending) {
            window.clearTimeout(pending.timer);
            pending.reject(new Error('BLE disconnected'));
        });
        blePending.clear();
        // Pending requests were rejected above without going through
        // finishProgress - drop the whole backlog with them.
        bleQueued = 0;
        fireConnectListeners(false);
    }

    async function connect() {
        let device = await navigator.bluetooth.requestDevice({
            // Two filter entries (OR semantics) so the device is discoverable
            // whether or not it advertises the stream service; both services
            // must also be in optionalServices to be accessible after connect.
            filters: [
                { services: [SERVICE_UUID] },
                { services: [NAVLINK_SERVICE_UUID] }
            ],
            optionalServices: [SERVICE_UUID, NAVLINK_SERVICE_UUID]
        });
        bleDevice = device;
        device.addEventListener('gattserverdisconnected', resetState);
        let server = await device.gatt.connect();
        let service = await server.getPrimaryService(SERVICE_UUID);
        apiService = service;
        bleCharacteristic = await service.getCharacteristic(CHARACTERISTIC_UUID);
        await bleCharacteristic.startNotifications();
        bleCharacteristic.addEventListener('characteristicvaluechanged', receiveBleNotification);
        // Attach the NAVLink stream characteristic when the board offers it
        // (in the BLE-only profile the API server carries both services)
        streamCharacteristic = null;
        streamLineBuffer = '';
        try {
            let navService = await server.getPrimaryService(NAVLINK_SERVICE_UUID);
            streamCharacteristic = await navService.getCharacteristic(NAVLINK_CHAR_UUID);
            await streamCharacteristic.startNotifications();
            streamCharacteristic.addEventListener('characteristicvaluechanged', receiveStreamNotification);
            console.log('HALMET BLE: NAVLink stream attached (ABF2 notifications on)');
        } catch (e) {
            streamCharacteristic = null; // board without the navlink service - API only
            console.warn('HALMET BLE: NAVLink stream NOT available:', e.message || e);
        }
        // OTA characteristics live under the advertised API service (no
        // separate service -> no advertisement/optionalServices dependency)
        otaCtrlCharacteristic = null;
        otaDataCharacteristic = null;
        try {
            otaCtrlCharacteristic = await service.getCharacteristic(OTA_CTRL_UUID);
            await otaCtrlCharacteristic.startNotifications();
            otaCtrlCharacteristic.addEventListener('characteristicvaluechanged', receiveOtaCtrlNotification);
            otaDataCharacteristic = await service.getCharacteristic(OTA_DATA_UUID);
            console.log('HALMET BLE: OTA characteristics attached (CTRL+DATA on API service)');
        } catch (e) {
            otaCtrlCharacteristic = null;
            otaDataCharacteristic = null;
            console.warn('HALMET BLE: OTA characteristics NOT available:', e.message || e);
        }
        fireConnectListeners(true);
        return device;
    }

    function disconnect() {
        if (bleDevice && bleDevice.gatt.connected) {
            bleDevice.gatt.disconnect(); // gattserverdisconnected triggers resetState
        }
        else {
            resetState();
        }
    }

    window.halmetBle = {
        connect: connect,
        disconnect: disconnect,
        request: request,
        isConnected: function () { return !!bleCharacteristic; },
        getWriteChunkSize: function () { return bleWriteChunkSize; },
        addConnectListener: addConnectListener,
        removeConnectListener: removeConnectListener,
        addProgressListener: addProgressListener,
        onStreamLine: function (fn) { if (fn) streamListeners.push(fn); },
        writeStream: writeStream,
        isStreamReady: function () { return !!streamCharacteristic; },
        isOtaReady: function () { return !!otaDataCharacteristic; },
        otaCommand: otaCommand,
        otaWriteChunk: otaWriteChunk,
        otaWriteChunkFast: otaWriteChunkFast,
        pauseStream: pauseStream,
        resumeStream: resumeStream,
        reattachOta: reattachOta,
        SERVICE_UUID: SERVICE_UUID,
        CHARACTERISTIC_UUID: CHARACTERISTIC_UUID,
        NAVLINK_SERVICE_UUID: NAVLINK_SERVICE_UUID,
        NAVLINK_CHAR_UUID: NAVLINK_CHAR_UUID,
        OTA_CTRL_UUID: OTA_CTRL_UUID,
        OTA_DATA_UUID: OTA_DATA_UUID
    };
}());