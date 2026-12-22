#pragma once
#ifdef BOARD_HALMET
#ifdef NAVLINK_BLE_ENABLED

#include "GwApi.h"

void navlinkBLEInit(GwApi *api);
// Pause/resume NAVLink BLE streaming during OTA to reduce radio/CPU pressure.
void halmetNavlinkBleSetOtaActive(bool active);

// Init after StreamChannel (100) and after the BLE API server (205) in the
// HALMET_BLE_ONLY profile, where this task attaches to that server instead
// of creating its own.
DECLARE_INITFUNCTION_ORDER(navlinkBLEInit, 206);

#endif // NAVLINK_BLE_ENABLED
#endif // BOARD_HALMET