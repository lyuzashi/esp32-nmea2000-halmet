#pragma once
#include "GwApi.h"

#ifdef BOARD_HALMET
#ifdef OLED_ENABLED

/**
 * Initialize the SSD1306 OLED status display as a halmet microtask.
 *
 * Shares the existing Halmet I2C bus via getHalmetI2cBus(). The display
 * periodically renders a short status summary (WiFi, IP, heap, uptime).
 */
void halmetOledInit(GwApi *api);

DECLARE_INITFUNCTION(halmetOledInit);

#endif  // OLED_ENABLED
#endif  // BOARD_HALMET
