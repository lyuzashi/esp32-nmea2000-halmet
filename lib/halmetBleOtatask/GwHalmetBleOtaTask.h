#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

void halmetBleOtaInit(GwApi *api);

DECLARE_INITFUNCTION_ORDER(halmetBleOtaInit, 207);

#endif
#endif