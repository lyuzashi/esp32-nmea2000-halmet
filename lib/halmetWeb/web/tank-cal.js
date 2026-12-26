/*
 * HALMET tank calibration panel (halmet-owned - lib/halmetWeb).
 *
 * Adds a "Tank Cal" tab: for each tank, the live raw sensor reading (in
 * config units: x0.1V for voltage senders, ohms for resistance senders)
 * against the water added since empty. Record points (reading + cumulative
 * liters), watch the calibration curve (sensor value -> liters) draw as you
 * go, and save to the board. Points persist in NVS and take effect
 * immediately: with >= 2 points the board computes the PGN 127505 level
 * piecewise-linearly from the curve instead of the linear empty/full
 * calibration.
 *
 * Data path: /api/tankCal -> ble-adapter -> BLE 'tankCal' command -> ADC
 * task accessors (read: state + raw + points; save: NVS, live).
 */
(function () {
    'use strict';

    const api = window.esp32nmea2k;
    if (!api) return;

    // 1 s: the firmware's cal raw value updates every 100 ms through a fast
    // 2-sample average, so the screen can track a settling value closely
    // without flooding the BLE link.
    const POLL_MS = 1000;
    let built = false;
    let pollPage = null;

    const state = {
        1: { raw: 0, unit: 'x0.1V', type: 0, enabled: false, registered: false,
             saved: [], draft: [], dirty: false, loaded: false, dom: null },
        2: { raw: 0, unit: 'x0.1V', type: 0, enabled: false, registered: false,
             saved: [], draft: [], dirty: false, loaded: false, dom: null }
    };

    // --- helpers -----------------------------------------------------------

    function parsePoints(str) {
        const out = [];
        if (!str) return out;
        String(str).split(';').forEach(function (pair) {
            const parts = pair.split(',');
            const v = parseFloat(parts[0]);
            const l = parseFloat(parts[1]);
            if (isFinite(v) && isFinite(l)) out.push({ v: v, l: l });
        });
        out.sort(function (a, b) { return a.v - b.v; });
        return out;
    }

    function serializePoints(pts) {
        return pts.map(function (p) { return p.v + ',' + p.l; }).join(';');
    }

    function fmt(v, d) {
        if (!isFinite(v)) v = 0;
        return v.toFixed(d);
    }

    function esc(s) {
        return String(s).replace(/[&<>"]/g, function (c) {
            return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c];
        });
    }

    // --- plot --------------------------------------------------------------

    function plotSvg(t) {
        const W = 340, H = 150, L = 42, R = 10, T = 10, B = 26;
        const pts = t.draft;
        let vmin = 0, vmax = 10, lmax = 10;
        if (pts.length >= 1) {
            vmin = pts[0].v;
            vmax = pts[pts.length - 1].v;
            if (vmax - vmin < 1) vmax = vmin + 1;
            const padV = (vmax - vmin) * 0.12;
            vmin -= padV;
            vmax += padV;
            lmax = Math.max(pts[pts.length - 1].l * 1.15, 1);
        }
        const X = function (v) { return L + (v - vmin) / (vmax - vmin) * (W - L - R); };
        const Y = function (l) { return H - B - (l / lmax) * (H - T - B); };

        let s = '<svg width="' + W + '" height="' + H + '" viewBox="0 0 ' + W + ' ' + H +
            '" style="max-width:100%;background:rgba(128,128,128,0.06);border-radius:6px">';
        // grid + tick labels
        for (let i = 0; i <= 4; i++) {
            const gx = L + i / 4 * (W - L - R);
            const gy = T + i / 4 * (H - T - B);
            s += '<line x1="' + gx + '" y1="' + T + '" x2="' + gx + '" y2="' + (H - B) +
                '" stroke="rgba(128,128,128,0.25)" stroke-width="1"/>';
            s += '<line x1="' + L + '" y1="' + gy + '" x2="' + (W - R) + '" y2="' + gy +
                '" stroke="rgba(128,128,128,0.25)" stroke-width="1"/>';
            const xv = vmin + i / 4 * (vmax - vmin);
            s += '<text x="' + gx + '" y="' + (H - 8) + '" font-size="9" text-anchor="middle" ' +
                'fill="currentColor" opacity="0.7">' + fmt(xv, 0) + '</text>';
            const lv = (1 - i / 4) * lmax;
            s += '<text x="' + (L - 4) + '" y="' + (gy + 3) + '" font-size="9" text-anchor="end" ' +
                'fill="currentColor" opacity="0.7">' + fmt(lv, 0) + '</text>';
        }
        // axes
        s += '<line x1="' + L + '" y1="' + T + '" x2="' + L + '" y2="' + (H - B) +
            '" stroke="currentColor" stroke-width="1.5"/>';
        s += '<line x1="' + L + '" y1="' + (H - B) + '" x2="' + (W - R) + '" y2="' + (H - B) +
            '" stroke="currentColor" stroke-width="1.5"/>';
        // curve + points
        if (pts.length >= 2) {
            const path = pts.map(function (p, i) {
                return (i ? 'L' : 'M') + X(p.v).toFixed(1) + ',' + Y(p.l).toFixed(1);
            }).join('');
            s += '<path d="' + path + '" fill="none" stroke="#1f6feb" stroke-width="2"/>';
        }
        pts.forEach(function (p) {
            s += '<circle cx="' + X(p.v).toFixed(1) + '" cy="' + Y(p.l).toFixed(1) +
                '" r="3.5" fill="#1f6feb"/>';
        });
        // axis titles
        s += '<text x="' + (W - R) + '" y="' + (T + 9) + '" font-size="9" text-anchor="end" ' +
            'fill="currentColor" opacity="0.7">' + esc(t.unit) + '</text>';
        s += '<text x="' + (L + 4) + '" y="' + (T + 9) + '" font-size="9" ' +
            'fill="currentColor" opacity="0.7">liters</text>';
        s += '</svg>';
        return s;
    }

    // --- panel -------------------------------------------------------------

    function buildTankPanel(page, id) {
        const sec = document.createElement('div');
        sec.style.cssText = 'border:1px solid rgba(128,128,128,0.3);border-radius:8px;' +
            'padding:10px;margin:8px 0;';
        sec.innerHTML =
            '<div style="display:flex;align-items:center;gap:8px;flex-wrap:wrap">' +
            '  <b>Tank ' + id + '</b>' +
            '  <span class="value" data-role="type"></span>' +
            '  <span class="value" data-role="status"></span>' +
            '  <span class="value" data-role="dirty" style="color:#d29922"></span>' +
            '</div>' +
            '<div style="margin:6px 0;font-size:1.5em">' +
            '  <span data-role="raw">--</span> <span data-role="unit" style="font-size:0.6em"></span>' +
            '  <span style="opacity:0.55;font-size:0.55em"> live reading</span>' +
            '</div>' +
            '<div data-role="plot"></div>' +
            '<div style="display:flex;gap:6px;align-items:center;margin:8px 0;flex-wrap:wrap">' +
            '  <input data-role="liters" type="number" step="0.5" min="0" ' +
            '         placeholder="liters added (cumulative)" style="width:13em">' +
            '  <button data-role="record">Record point</button>' +
            '  <button data-role="save">Save to board</button>' +
            '  <button data-role="reload">Reload</button>' +
            '</div>' +
            '<table data-role="points" style="width:100%;border-collapse:collapse"></table>' +
            '<div style="opacity:0.6;font-size:0.85em;margin-top:6px">' +
            '  Workflow: note the reading at empty, add a known amount of water, wait for the ' +
            'reading to settle, then record. With 2+ points saved the board uses this curve ' +
            'instead of the linear empty/full calibration.</div>';
        page.appendChild(sec);

        state[id].dom = {
            type: sec.querySelector('[data-role=type]'),
            status: sec.querySelector('[data-role=status]'),
            dirty: sec.querySelector('[data-role=dirty]'),
            raw: sec.querySelector('[data-role=raw]'),
            unit: sec.querySelector('[data-role=unit]'),
            plot: sec.querySelector('[data-role=plot]'),
            liters: sec.querySelector('[data-role=liters]'),
            points: sec.querySelector('[data-role=points]')
        };
        sec.querySelector('[data-role=record]').addEventListener('click', function () { recordPoint(id); });
        sec.querySelector('[data-role=save]').addEventListener('click', function () { savePoints(id); });
        sec.querySelector('[data-role=reload]').addEventListener('click', function () { reloadPoints(id); });
    }

    function renderTank(id) {
        const t = state[id];
        if (!t.dom) return;
        // x0.1V: 2 decimals = 10 mV steps (the ADS1115 + divider resolve
        // ~1.3 mV, so this is honest precision, not noise); ohms: 0.1 ohm
        const digits = (t.unit === 'ohm') ? 1 : 2;
        t.dom.type.textContent = (t.type === 1 ? 'Resistance sender (CCS)' : 'Voltage sender') +
            ' \u00b7 ' + t.unit;
        let status = t.enabled ? 'enabled' : 'disabled';
        if (!t.registered) status += ' \u00b7 NOT REGISTERED AT BOOT - reboot to enable';
        t.dom.status.textContent = status;
        t.dom.dirty.textContent = t.dirty ? '* unsaved' : '';
        t.dom.raw.textContent = fmt(t.raw, digits);
        t.dom.unit.textContent = t.unit;
        t.dom.plot.innerHTML = plotSvg(t);

        let rows = '';
        if (t.draft.length === 0) {
            rows = '<tr><td style="opacity:0.6;padding:2px 0">No points - the board is using ' +
                'the linear empty/full calibration.</td></tr>';
        }
        t.draft.forEach(function (p, i) {
            rows += '<tr><td style="padding:2px 10px 2px 0;font-variant-numeric:tabular-nums">' +
                fmt(p.v, digits) + '</td>' +
                '<td style="padding:2px 10px">' + fmt(p.l, 2) + ' L</td>' +
                '<td><button data-del="' + i + '" title="remove point">\u2715</button></td></tr>';
        });
        t.dom.points.innerHTML = rows;
        t.dom.points.querySelectorAll('[data-del]').forEach(function (btn) {
            btn.addEventListener('click', function () {
                t.draft.splice(parseInt(btn.getAttribute('data-del'), 10), 1);
                t.dirty = true;
                renderTank(id);
            });
        });
    }

    // --- actions -----------------------------------------------------------

    function recordPoint(id) {
        const t = state[id];
        const l = parseFloat(t.dom.liters.value);
        if (!isFinite(l) || l < 0) {
            alert('Enter the cumulative liters added since empty (e.g. 10)');
            return;
        }
        t.draft.push({ v: t.raw, l: l });
        t.draft.sort(function (a, b) { return a.v - b.v; });
        t.dirty = true;
        renderTank(id);
    }

    function savePoints(id) {
        const t = state[id];
        const body = JSON.stringify({ tank: id, points: serializePoints(t.draft) });
        fetch('/api/tankCal', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: body
        }).then(function () {
            // The transport rejects when the board answers ok:false, so a
            // resolve here means the points are persisted (and live).
            t.saved = t.draft.map(function (p) { return { v: p.v, l: p.l }; });
            t.dirty = false;
            renderTank(id);
        }).catch(function (e) {
            alert('Save failed: ' + ((e && e.message) || e));
        });
    }

    function reloadPoints(id) {
        const t = state[id];
        if (t.dirty && !confirm('Discard unsaved changes?')) return;
        // Re-fetch the points from the board (not the local copy) so the
        // button really means "reload from board".
        fetchTankCal('load').then(function (data) {
            if (!data || !data.tanks) return;
            data.tanks.forEach(function (tk) {
                if (tk.id !== id) return;
                t.saved = parsePoints(tk.points);
                t.draft = t.saved.map(function (p) { return { v: p.v, l: p.l }; });
                t.dirty = false;
            });
            renderTank(id);
        }).catch(function () { /* not connected - ignore */ });
    }

    // --- data fetching -------------------------------------------------------
    //
    // Two actions on /api/tankCal (both only fetched while this tab is
    // visible - see refresh()):
    //   'read' - live raw readings + status only; the 1 s poll. Calibration
    //            points are deliberately excluded to keep the poll payload
    //            small.
    //   'load' - calibration points; fetched once per tab open and on
    //            explicit reload, never per poll.

    function fetchTankCal(action) {
        return fetch('/api/tankCal?action=' + action).then(function (r) {
            if (!r || !r.ok) return null;
            return r.json();
        });
    }

    // Live readings + status badges - polled while the tab is visible.
    function refresh() {
        // Skip the fetch while the tab is hidden - no pointless BLE traffic.
        if (pollPage && pollPage.classList.contains('hidden')) return;
        fetchTankCal('read').then(function (data) {
            if (!data || !data.tanks) return;
            data.tanks.forEach(function (tk) {
                const t = state[tk.id];
                if (!t) return;
                t.raw = tk.raw || 0;
                t.unit = tk.unit || 'x0.1V';
                t.type = tk.type || 0;
                t.enabled = !!tk.enabled;
                t.registered = !!tk.registered;
                renderTank(tk.id);
            });
        }).catch(function () { /* not connected yet - ignore */ });
    }

    // Calibration points - once per tab open (seeds the draft) and on reload.
    function loadPoints() {
        return fetchTankCal('load').then(function (data) {
            if (!data || !data.tanks) return;
            data.tanks.forEach(function (tk) {
                const t = state[tk.id];
                if (!t) return;
                t.saved = parsePoints(tk.points);
                if (!t.loaded) {
                    t.draft = t.saved.map(function (p) { return { v: p.v, l: p.l }; });
                    t.loaded = true;
                }
            });
            renderTank(1);
            renderTank(2);
        }).catch(function () { /* not connected yet - ignore */ });
    }

    // --- init --------------------------------------------------------------

    function init() {
        if (built) return;
        built = true;
        pollPage = api.addTabPage('tankCalPage', 'Tank Cal');
        if (!pollPage) {
            console.error('Tank Cal: addTabPage failed');
            return;
        }
        const intro = document.createElement('div');
        intro.style.cssText = 'opacity:0.75;font-size:0.9em;padding:4px 0;';
        intro.textContent = 'Record sensor readings against the water added to draw each ' +
            'tank\u2019s level curve. Saved points take effect immediately (no reboot).';
        pollPage.appendChild(intro);
        [1, 2].forEach(function (id) { buildTankPanel(pollPage, id); });
        loadPoints();   // points once per tab open
        refresh();
        window.setInterval(refresh, POLL_MS);
    }

    api.registerListener(function () { init(); }, api.EVENTS.init);
}());
