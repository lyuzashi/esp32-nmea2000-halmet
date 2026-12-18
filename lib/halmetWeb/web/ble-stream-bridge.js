/*
 * HALMET BLE stream bridge (halmet-owned - lib/halmetWeb).
 *
 * PDGY-native stream hub: delivers the raw NAVLink lines from the ABF2
 * characteristic to the dashboard handlers and forwards outgoing PDGY lines
 * (switch control) to the board. There is no format translation: canboatjs
 * parses PDGY natively (FromPgn.parseString understands !PDGY lines) and
 * serializes control messages via toPgn, so the panels work with the wire
 * format directly.
 *
 * dashboard-core wires this via hdConnectStream/hdSendMessage.
 */
(function () {
    'use strict';

    if (!window.halmetBle) return;
    const halmetBle = window.halmetBle;

    let messageHandlers = [];
    let statusHandlers = [];

    function dispatchMessage(data) {
        messageHandlers.forEach(function (handler) {
            try { handler(data); } catch (e) { console.error('stream message handler', e); }
        });
    }

    function dispatchStatus(status) {
        statusHandlers.forEach(function (handler) {
            try { handler(status); } catch (e) { console.error('stream status handler', e); }
        });
    }

    halmetBle.onStreamLine(function (line) {
        dispatchMessage(line);
    });

    halmetBle.addConnectListener(function (connected) {
        dispatchStatus(connected ? 'connected' : 'disconnected');
    });

    window.halmetStreamBridge = {
        // Handler arrays are held by reference (dashboard-core pushes more
        // handlers later); single functions are wrapped for convenience.
        bind: function (mHandlers, sHandlers) {
            messageHandlers = Array.isArray(mHandlers) ? mHandlers : [mHandlers];
            statusHandlers = Array.isArray(sHandlers) ? sHandlers : [sHandlers];
            dispatchStatus(halmetBle.isConnected() ? 'connected' : 'disconnected');
        },
        // data is a complete PDGY line (including the trailing CRLF).
        send: function (data) {
            if (!halmetBle.isConnected() || !halmetBle.isStreamReady() || !data) return false;
            halmetBle.writeStream(data).catch(function (e) {
                console.error('stream write failed', e);
            });
            return true;
        }
    };
}());