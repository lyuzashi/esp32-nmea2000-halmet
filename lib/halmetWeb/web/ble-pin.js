/*
 * HALMET BLE PIN (halmet-owned - lib/halmetWeb).
 *
 * Turns the built-in Config -> System -> "adminPassword" field into a 6-digit
 * numeric PIN field, and (via ble-adapter.js) enforces that format when the
 * change is saved. That is the whole feature:
 *
 *  - The PIN *is* the admin password. Core already syncs adminPassword ->
 *    localStorage['adminPass'] on save (web/index.js saveAdminPass), and both
 *    authorization paths read that key: the config flow (core pre-fills its
 *    prompt from localStorage['adminPass']) and OTA (ble-ota.js getPassword).
 *    So setting this field to a 6-digit PIN gates config + OTA everywhere.
 *  - The firmware needs no change: GwConfigHandler::checkPass() is
 *    MD5(salt + pass) with no length/format rule, and /api/config masks the
 *    secret (toJson returns "" for isSecret items), so the field loads empty
 *    and leaving it blank preserves the current password.
 *  - Core's checkAdminPass enforces "min 8 characters" and is private (core
 *    IIFE); web/ must stay pristine. So we drop the field's data-check (core's
 *    getAllConfigs() then skips it) and constrain the input to 6 numeric
 *    digits. ble-adapter.js re-validates adminPassword == 6 digits at
 *    setConfig time - the hard gate that rejects a too-short/long PIN.
 *
 * Why a MutationObserver (not a core event): the adminPassword input is
 * created asynchronously by core's createConfigDefinitions() once capabilities
 * AND config.json/xdrconfig.json have loaded. Verified against the live board,
 * core's events do NOT fire reliably after that point - EVENTS.tab (panel
 * activated) fires before the field exists when the Config tab is opened
 * early, and EVENTS.config depends on the /api/config fetch resolving, which
 * can lag or be missed. Watching the DOM directly is the only trigger that
 * fires exactly when the field is inserted, whenever that happens. constrain()
 * is idempotent (marked), so the observer's re-scans are cheap.
 *
 * Exposes window.halmetPin = { LEN, validate(v), constrain(el), constrainField() }
 * for ble-adapter.js (save-time enforcement) and the smoke tests.
 */
(function () {
    'use strict';

    var PIN_LEN = 6;
    var PIN_RE = new RegExp('^\\d{' + PIN_LEN + '}$');
    var DONE = 'data-halmet-pin';
    var FIELD = 'input[name="adminPassword"]';

    // True iff v is exactly PIN_LEN digits. Used by ble-adapter to reject a
    // malformed PIN before it is pushed to the board.
    function validate(v) {
        return PIN_RE.test(v === undefined || v === null ? '' : String(v));
    }

    // Convert one adminPassword input into a 6-digit numeric PIN field.
    // Idempotent (marked with DONE so a re-scan is a no-op).
    function constrain(el) {
        if (!el || !el.setAttribute || el.getAttribute(DONE)) return false;
        el.setAttribute(DONE, '1');
        // Bypass core's private checkAdminPass (min 8) for this field only;
        // getAllConfigs() reads data-check and skips the field when absent.
        el.removeAttribute('data-check');
        el.setAttribute('maxlength', String(PIN_LEN));
        el.setAttribute('inputmode', 'numeric');
        el.setAttribute('autocomplete', 'off');
        el.setAttribute('title', 'BLE PIN: exactly ' + PIN_LEN + ' digits');
        // Digits only, hard-capped at PIN_LEN (works for type=password too).
        el.addEventListener('input', function () {
            var v = el.value.replace(/\D+/g, '').slice(0, PIN_LEN);
            if (v !== el.value) el.value = v;
        });
        return true;
    }

    // Find the adminPassword input and constrain it. Returns true if a new
    // field was constrained (false if absent or already done).
    function constrainField() {
        var scope = document.getElementById('configPage') || document;
        var el = scope.querySelector ? scope.querySelector(FIELD) : null;
        return el ? constrain(el) : false;
    }

    // Constrain any adminPassword input at/under a node (used by the observer).
    function scan(root) {
        if (!root) return;
        if (root.nodeType === 1 && root.matches && root.matches(FIELD)) constrain(root);
        var list = root.querySelectorAll ? root.querySelectorAll(FIELD) : [];
        for (var i = 0; i < list.length; i++) constrain(list[i]);
    }

    function start() {
        var page = document.getElementById('configPage') || document.body;
        if (!page) return;
        scan(page); // catch an already-built form
        // Watch for the field being inserted whenever core builds the form.
        var obs = new MutationObserver(function (muts) {
            for (var i = 0; i < muts.length; i++) {
                var added = muts[i].addedNodes;
                for (var j = 0; j < added.length; j++) {
                    if (added[j].nodeType === 1) scan(added[j]);
                }
            }
        });
        obs.observe(page, { childList: true, subtree: true });
    }

    window.halmetPin = {
        LEN: PIN_LEN, validate: validate, constrain: constrain, constrainField: constrainField
    };

    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', start);
    } else {
        start();
    }
})();