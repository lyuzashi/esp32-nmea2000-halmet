#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

class NimBLEServer;

void halmetBleApiInit(GwApi *api);

// --- attachment API for other halmet tasks (e.g. the navlink stream) ---
// On this profile the BLE API task owns the single NimBLE server. Other
// tasks can attach their GATT services to it and listen for connection
// events instead of creating their own server.
typedef void (*HalmetBleConnListener)(bool connected, int count);
NimBLEServer *halmetBleApiGetServer();
void halmetBleApiAddConnListener(HalmetBleConnListener fn);

DECLARE_INITFUNCTION_ORDER(halmetBleApiInit, 205);

#endif
#endif
