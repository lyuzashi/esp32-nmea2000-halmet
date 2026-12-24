#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

class NimBLEServer;
class NimBLEService;

void halmetBleApiInit(GwApi *api);

// --- attachment API for other halmet tasks (e.g. the navlink stream) ---
// On this profile the BLE API task owns the single NimBLE server. Other
// tasks can attach their GATT services to it and listen for connection
// events instead of creating their own server.
typedef void (*HalmetBleConnListener)(bool connected, int count);
NimBLEServer *halmetBleApiGetServer();
// The API service itself - tasks can add characteristics to it (the OTA
// task does, so its characteristics live under an advertised service and
// need no optionalServices/advertisement of their own).
NimBLEService *halmetBleApiGetService();
void halmetBleApiAddConnListener(HalmetBleConnListener fn);
// Number of currently connected BLE centrals (0 = advertising only).
int halmetBleApiGetConnCount();

DECLARE_INITFUNCTION_ORDER(halmetBleApiInit, 205);

#endif
#endif
