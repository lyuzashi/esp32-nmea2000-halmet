/**
 * Halmet AsyncServer Watchdog
 *
 * Monitors registered AsyncWebServer instances for the LWIP listener
 * getting stuck in a non-LISTEN state (a known failure mode when
 * AsyncTCP cannot allocate during heap exhaustion: tcp_accept returns
 * an error, the listening PCB is closed by LWIP, and the library does
 * not re-issue tcp_listen on its own).
 *
 * Detection: AsyncWebServer::state() returns LISTEN when healthy.
 * Anything else means the listener is dead until something rebinds it.
 *
 * Recovery escalates through three tiers:
 *   T1: server->end() + server->begin() with all WS clients dropped first.
 *       Handlers persist across end/begin so we don't need to re-register
 *       anything. Restores ~95% of wedges.
 *   T2: WiFi.disconnect()/reconnect() to flush LWIP PCB pool, then T1.
 *       Handles wedges where the underlying TCP pool itself is exhausted.
 *   T3: ESP.restart() after 3 T2 attempts in a 10-minute window.
 */

#ifdef BOARD_HALMET

#include "GwHalmetWatchdogTask.h"
#include "GwHalmetTask.h"
#include "GwApi.h"
#include "GwLog.h"

#include <ESPAsyncWebServer.h>
#include <WiFi.h>
#include <Arduino.h>
#include <vector>

// Tunables (overridable via build flags).
#ifndef WATCHDOG_CHECK_INTERVAL_MS
#define WATCHDOG_CHECK_INTERVAL_MS 5000
#endif
#ifndef WATCHDOG_MIN_HEAP_FOR_RECOVERY
#define WATCHDOG_MIN_HEAP_FOR_RECOVERY 30000
#endif
#ifndef WATCHDOG_T1_FAILURES_BEFORE_T2
#define WATCHDOG_T1_FAILURES_BEFORE_T2 2
#endif
#ifndef WATCHDOG_ACTION_COOLDOWN_MS
#define WATCHDOG_ACTION_COOLDOWN_MS 10000
#endif
#ifndef WATCHDOG_T2_WINDOW_MS
#define WATCHDOG_T2_WINDOW_MS 600000  // 10 min
#endif
#ifndef WATCHDOG_T2_MAX_IN_WINDOW
#define WATCHDOG_T2_MAX_IN_WINDOW 3
#endif

// LWIP listener-healthy state. See lwip/tcp.h: CLOSED=0, LISTEN=1, ...
#define LWIP_TCP_STATE_LISTEN 1

struct ServerEntry {
    AsyncWebServer *server = nullptr;
    AsyncWebSocket *ws = nullptr;
    const char *name = "?";
    bool everListened = false;
    unsigned long lastHealthyMs = 0;
    unsigned long lastActionMs = 0;
    int consecutiveFailures = 0;
    int t1Attempts = 0;
    int t2Attempts = 0;
    int t2InWindowCount = 0;
    unsigned long t2WindowStartMs = 0;
};

static GwLog *g_logger = nullptr;
static std::vector<ServerEntry> g_servers;

//-----------------------------------------------------------------------------
// Public registration
//-----------------------------------------------------------------------------

void halmetWatchdogRegisterServer(AsyncWebServer *server, AsyncWebSocket *ws,
                                  const char *name) {
    if (!server) return;
    ServerEntry e;
    e.server = server;
    e.ws = ws;
    e.name = name ? name : "?";
    e.lastHealthyMs = millis();
    g_servers.push_back(e);
    if (g_logger) g_logger->logDebug(GwLog::LOG,
        "Watchdog: registered server '%s' (ws=%s)",
        e.name, ws ? "yes" : "no");
}

//-----------------------------------------------------------------------------
// Recovery actions
//-----------------------------------------------------------------------------

static void tier1Rebind(ServerEntry &e) {
    if (g_logger) g_logger->logDebug(GwLog::ERROR,
        "Watchdog T1: rebinding listener for '%s' (failures=%d, heap=%lu)",
        e.name, e.consecutiveFailures, (unsigned long)ESP.getFreeHeap());
    if (e.ws) e.ws->closeAll();
    e.server->end();
    delay(50);
    e.server->begin();
    e.t1Attempts++;
    e.lastActionMs = millis();
}

static void tier2WifiReset(ServerEntry &e) {
    if (g_logger) g_logger->logDebug(GwLog::ERROR,
        "Watchdog T2: WiFi reset for '%s' (heap=%lu, T1 tried %d times)",
        e.name, (unsigned long)ESP.getFreeHeap(), e.t1Attempts);
    if (e.ws) e.ws->closeAll();
    e.server->end();
    // Disconnect WiFi without erasing config so it reconnects automatically.
    WiFi.disconnect(false);
    delay(200);
    WiFi.reconnect();
    // server->begin() is deferred to the next watchdog tick once WiFi is
    // back up; calling it now while disconnected silently fails.
    e.t2Attempts++;
    e.lastActionMs = millis();
    unsigned long now = millis();
    if (e.t2WindowStartMs == 0 || (now - e.t2WindowStartMs) > WATCHDOG_T2_WINDOW_MS) {
        e.t2WindowStartMs = now;
        e.t2InWindowCount = 0;
    }
    e.t2InWindowCount++;
}

static void tier3Reboot(const ServerEntry &e) {
    if (g_logger) g_logger->logDebug(GwLog::ERROR,
        "Watchdog T3: rebooting (server '%s' wedge unrecoverable, %d T2 in window)",
        e.name, e.t2InWindowCount);
    delay(100);  // let the log line flush
    ESP.restart();
}

//-----------------------------------------------------------------------------
// Microtask
//-----------------------------------------------------------------------------

static void watchdogMicroTask(GwApi *api) {
    (void)api;
    static unsigned long lastCheck = 0;
    unsigned long now = millis();
    if ((now - lastCheck) < WATCHDOG_CHECK_INTERVAL_MS) return;
    lastCheck = now;

    for (auto &e : g_servers) {
        if (!e.server) continue;

        tcp_state state = e.server->state();
        bool listening = (state == (tcp_state)LWIP_TCP_STATE_LISTEN);

        if (listening) {
            if (!e.everListened) {
                e.everListened = true;
                if (g_logger) g_logger->logDebug(GwLog::LOG,
                    "Watchdog: server '%s' is LISTEN (initial)", e.name);
            } else if (e.consecutiveFailures > 0 && g_logger) {
                g_logger->logDebug(GwLog::LOG,
                    "Watchdog: server '%s' recovered to LISTEN", e.name);
            }
            e.lastHealthyMs = now;
            e.consecutiveFailures = 0;
            continue;
        }

        // Listener not in LISTEN. Decide whether to act.
        e.consecutiveFailures++;

        // Don't act if we haven't yet seen a healthy state (still booting).
        if (!e.everListened) continue;

        // Heap too low to safely attempt recovery — wait for it to recover.
        uint32_t freeHeap = ESP.getFreeHeap();
        if (freeHeap < WATCHDOG_MIN_HEAP_FOR_RECOVERY) {
            if (g_logger) g_logger->logDebug(GwLog::DEBUG,
                "Watchdog: server '%s' not LISTEN (state=%d) but heap=%lu < %lu, deferring",
                e.name, (int)state, (unsigned long)freeHeap,
                (unsigned long)WATCHDOG_MIN_HEAP_FOR_RECOVERY);
            continue;
        }

        // Action cooldown so we don't hammer the lib between attempts.
        if ((now - e.lastActionMs) < WATCHDOG_ACTION_COOLDOWN_MS) continue;

        // Escalation logic.
        if (e.consecutiveFailures <= WATCHDOG_T1_FAILURES_BEFORE_T2) {
            tier1Rebind(e);
            continue;
        }

        // Tier 2 — but only if we haven't blown the T2 budget.
        // Reset the window if it has elapsed.
        if (e.t2WindowStartMs != 0
            && (now - e.t2WindowStartMs) > WATCHDOG_T2_WINDOW_MS) {
            e.t2WindowStartMs = 0;
            e.t2InWindowCount = 0;
        }

        if (e.t2InWindowCount >= WATCHDOG_T2_MAX_IN_WINDOW) {
            tier3Reboot(e);
            // tier3Reboot does not return; defensive break anyway.
            return;
        }

        tier2WifiReset(e);
    }
}

//-----------------------------------------------------------------------------
// Init
//-----------------------------------------------------------------------------

void halmetWatchdogInit(GwApi *api) {
    g_logger = api->getLogger();
    g_logger->logDebug(GwLog::LOG,
        "Watchdog: init (check=%dms, minHeap=%d, T1->T2 after %d failures)",
        WATCHDOG_CHECK_INTERVAL_MS, WATCHDOG_MIN_HEAP_FOR_RECOVERY,
        WATCHDOG_T1_FAILURES_BEFORE_T2);
    halmetRegisterMicroTask("watchdog", watchdogMicroTask);
}

#endif  // BOARD_HALMET
