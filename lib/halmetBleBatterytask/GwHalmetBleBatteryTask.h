#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

// BM2 BLE battery monitor task: passively scans for the Leagend/Konnwei BM2
// ("Battery Monitor" app device) and decodes its enhanced manufacturer
// advertisements (AES-128, key published by the community reverse engineering
// of the BM2 app). Readings go on the N2K bus as:
//   PGN 127508 (Battery Status):      voltage
//   PGN 127506 (DC Detailed Status):  state of charge
// The monitor is never connected to, so the phone app stays free to pair.
void halmetBleBatteryInit(GwApi *api);

DECLARE_INITFUNCTION_ORDER(halmetBleBatteryInit, 206);

#endif
#endif