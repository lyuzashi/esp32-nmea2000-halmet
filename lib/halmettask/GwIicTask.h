/**
 * Minimal I2C Task Runner for Halmet
 * 
 * This provides the I2C bus infrastructure (init, polling loop) without
 * any built-in sensors. Custom sensors register via api->addSensor() from
 * their own init functions.
 * 
 * This replaces iictask for halmet builds - keeps the architecture but
 * strips the sensor bloat.
 */
#ifndef _GWIICTASK_H
#define _GWIICTASK_H
#ifdef HALMET_IIC_ENABLED

#include "GwApi.h"
class TwoWire;

void initIicTask(GwApi *api);

/**
 * Get the shared I2C bus. Lazily initialises the bus if not already running.
 * Safe to call from any halmet microtask / init callback (main task only).
 *
 * @param busId  1 (GWIIC_SDA/SCL) or 2 (GWIIC_SDA2/SCL2). Default 1.
 * @return TwoWire pointer (Wire / Wire1) or nullptr if pins not configured.
 */
TwoWire *getHalmetI2cBus(int busId = 1);

// Declare as init function with late ordering (sensors need config ready first)
DECLARE_INITFUNCTION_ORDER(initIicTask, GWLATEORDER);

#endif  // HALMET_IIC_ENABLED
#endif
