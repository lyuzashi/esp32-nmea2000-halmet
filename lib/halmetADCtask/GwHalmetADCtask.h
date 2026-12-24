/**
 * ADC sensor task for the Hat Labs HALMET analog inputs
 *
 * Reads the 4 analog inputs via the on-board ADS1115 (I2C 0x4B):
 * - up to 2 tank level sensors (configurable input, PGN 127505)
 * - optional bus voltage monitor (e.g. the 12V NMEA rail,
 *   PGN 127508 instance 5)
 * - optional current monitor (e.g. ACS712 hall module,
 *   PGN 127508 instance 6)
 * Registers with IIC task for polling - no separate microtask.
 *
 * Hardware: HALMET inputs are rated -32..+32 V with a 0-33 V measurement
 * range via the 20k/2.2k divider (10.09x); silkscreen A1-A4 = ADS ch0-3.
 * Inputs are galvanically isolated; optional 10 mA CCS jumpers enable
 * active resistance measurement for resistive senders (max ~300 ohm).
 */
#ifndef _GWHALMET_ADC_TASK_H
#define _GWHALMET_ADC_TASK_H
#ifdef BOARD_HALMET
#ifdef ADC_TANK_ENABLED

#include "GwApi.h"

void halmetADCInit(GwApi *api);

// Config items defined in config.json (channel lists use the board
// silkscreen A1-A4 = ADS channels 0-3):
// - tank1Enable / tank1Channel (default A3) / tank1FluidType /
//   tank1Capacity / tank1EmptyV / tank1FullV (0.1V units)
// - tank2Enable / tank2Channel (default A4) / tank2... same
// - busVoltEnable / busVoltChannel (default A1): bus voltage monitor,
//   PGN 127508 instance 5
// - curSenseEnable / curSenseChannel (default A2) / curSenseZeroV /
//   curSenseFullV (0.1V units) / curSenseMaxA: current monitor,
//   PGN 127508 instance 6

// Init order: before IIC task so sensor is registered before IIC runs
DECLARE_INITFUNCTION_ORDER(halmetADCInit, 50);

#endif
#endif
#endif
