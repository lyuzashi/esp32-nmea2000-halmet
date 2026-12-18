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

/**
 * Push a transient message (e.g. the BLE pairing PIN) - shown in place of
 * the status summary until durationMs elapse (default 10 s), then normal
 * rendering resumes. Callable from any task context; a concurrent render
 * tick may show a momentarily garbled message (self-correcting next tick).
 */
void halmetOledShowMessage(const char *msg, unsigned long durationMs = 10000);
void halmetOledClearMessage();

DECLARE_INITFUNCTION(halmetOledInit);

#endif  // OLED_ENABLED
#endif  // BOARD_HALMET
