/*
 * HALMET host switch (halmet-owned - lib/halmetWeb).
 *
 * Dev-workflow convenience: a small floating toggle that jumps between the
 * deployed GitHub Pages host and the dev/proxy host without typing URLs, so
 * web changes can be tested against the live-edit host before pushing and
 * cutting a release. The host pair lives in localStorage (halmet.hosts); the
 * Pages origin is seeded automatically, the dev host is entered once via
 * prompt and remembered. Tap = open the other host. Storage is per-origin,
 * so each host seeds itself independently. Purely a convenience - no
 * behavior depends on it.
 */
(function () {
    'use strict';

    if (typeof window === 'undefined' || typeof localStorage === 'undefined') return;
    if (window.__halmetHostSwitchInstalled) return;
    window.__halmetHostSwitchInstalled = true;

    var KEY = 'halmet.hosts';
    var PAGES = 'https://lyuzashi.github.io/esp32-nmea2000-halmet/';

    function loadHosts() {
        var list = [];
        try {
            var raw = localStorage.getItem(KEY);
            if (raw) {
                var parsed = JSON.parse(raw);
                if (Array.isArray(parsed)) list = parsed;
            }
        } catch (e) { /* corrupted storage: start fresh */ }
        if (list.indexOf(PAGES) < 0) list.unshift(PAGES);
        return list;
    }

    function saveHosts(list) {
        try { localStorage.setItem(KEY, JSON.stringify(list)); } catch (e) { }
    }

    function otherHost(list) {
        var here = window.location.origin;
        for (var i = 0; i < list.length; i++) {
            try {
                if (new URL(list[i]).origin !== here) return list[i];
            } catch (e) { /* skip malformed entries */ }
        }
        return null;
    }

    function targetHost() {
        var list = loadHosts();
        var other = otherHost(list);
        if (other) return other;
        var entered = window.prompt(
            'URL of the other HALMET host (e.g. your dev proxy):', '');
        if (!entered) return null;
        entered = entered.trim();
        if (!entered) return null;
        if (!/^https?:\/\//i.test(entered)) entered = 'https://' + entered;
        list.push(entered);
        saveHosts(list);
        return entered;
    }

    function install() {
        var btn = document.createElement('button');
        btn.id = 'halmetHostSwitch';
        btn.textContent = '\u21C4';   // ⇄
        btn.title = 'Open the other HALMET host (dev/proxy \u2194 GitHub Pages)';
        btn.setAttribute('aria-label', btn.title);
        btn.style.cssText =
            'position:fixed;right:10px;bottom:10px;z-index:9999;' +
            'width:34px;height:34px;border-radius:17px;' +
            'border:1px solid rgba(128,128,128,0.5);' +
            'background:rgba(30,30,30,0.55);color:#fff;' +
            'font-size:16px;line-height:1;cursor:pointer;opacity:0.75;' +
            'backdrop-filter:blur(4px);-webkit-backdrop-filter:blur(4px);';
        btn.addEventListener('click', function () {
            var target = targetHost();
            if (target) window.location.href = target;
        });
        document.body.appendChild(btn);
    }

    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', install);
    } else {
        install();
    }
})();
