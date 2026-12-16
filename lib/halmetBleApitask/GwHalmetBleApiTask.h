#pragma once

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"

void halmetBleApiInit(GwApi *api);

DECLARE_INITFUNCTION_ORDER(halmetBleApiInit, 205);

#endif
#endif
