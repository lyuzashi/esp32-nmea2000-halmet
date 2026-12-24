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

/**
 * Copy the latest decoded battery stats for UI consumers (e.g. the OLED
 * task). lastAdvMs==0 means no advertisement has been decoded yet.
 */
void halmetBleBatteryGetStats(float &voltage, uint8_t &soc, int8_t &rssi,
                              uint32_t &lastAdvMs, uint32_t &matchCount);

/**
 * Live enable/disable (OLED settings menu / web config). The scan loop
 * applies changes within ~500ms - no restart needed. Persisted via the
 * battMonitorEn config item by the caller.
 */
void halmetBleBatterySetEnabled(bool enabled);
bool halmetBleBatteryIsEnabled();

DECLARE_INITFUNCTION_ORDER(halmetBleBatteryInit, 206);

#endif
#endif