#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

// BLE scan/discovery diagnostic task: runs as a NimBLE central alongside the
// API task's peripheral server. Scans continuously, logs advertisers, and
// auto-connects to the discovery target ("Battery Monitor") to dump its GATT
// tree and stream characteristic values/notifications to the serial console.
// See GwHalmetBleScanTask.cpp for the serial command set.
void halmetBleScanInit(GwApi *api);

DECLARE_INITFUNCTION_ORDER(halmetBleScanInit, 206);

#endif
#endif