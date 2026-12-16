#pragma once
#include "GwApi.h"

#ifdef BOARD_HALMET

class AsyncWebServer;
class AsyncWebSocket;

/**
 * Register an AsyncWebServer (and optionally its WebSocket handler) for
 * health monitoring. The watchdog checks the LWIP listener state every
 * ~5s and escalates recovery when the listener is no longer in LISTEN.
 *
 * Recovery tiers (per registered server):
 *   1. server->end() + server->begin()  - rebind listener with same handlers
 *   2. WiFi.disconnect()/reconnect()     - flush LWIP PCBs, then tier 1
 *   3. ESP.restart()                     - reboot after 3 tier-2's in 10 min
 *
 * Safe to call from a task's init function; the watchdog itself runs on
 * the halmet main loop microtask scheduler.
 *
 * @param server  AsyncWebServer pointer (required)
 * @param ws      Optional WebSocket handler that will be closeAll()'d
 *                during tier-1 recovery (may be nullptr)
 * @param name    Short label used in log messages
 */
void halmetWatchdogRegisterServer(AsyncWebServer *server,
                                  AsyncWebSocket *ws,
                                  const char *name);

void halmetWatchdogInit(GwApi *api);

// Run after WS Stream (200) and TCP Actisense (210), before user code.
DECLARE_INITFUNCTION_ORDER(halmetWatchdogInit, 220);

#endif  // BOARD_HALMET
