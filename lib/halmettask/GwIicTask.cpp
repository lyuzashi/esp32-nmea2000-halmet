/**
 * Minimal I2C Micro-Task for Halmet
 * 
 * Simply:
 * - Initializes I2C bus with configured pins (deferred to first micro-task call)
 * - Polls registered sensors at their intervals via GwIntervalRunner
 * - Sensors handle their own N2K message sending
 * 
 * Runs as a micro-task (called every ~5s by halmetTask) rather than a 
 * dedicated FreeRTOS task, saving ~3KB of stack memory.
 */
#include "GwIicTask.h"
#include "GwHardware.h"  // Defines _GWIIC when GWIIC_SCL is set

#ifdef BOARD_HALMET
#ifdef HALMET_IIC_ENABLED
#ifdef _GWIIC

#include "GwHalmetSensor.h"
#include "GwTimer.h"
#include "GwApi.h"
#include "GwHalmetTask.h"
#include <Wire.h>


// I2C pins - set via build_flags: -D GWIIC_SDA=21 -D GWIIC_SCL=22
#ifndef GWIIC_SDA
    #define GWIIC_SDA -1
#endif
#ifndef GWIIC_SCL
    #define GWIIC_SCL -1
#endif
#ifndef GWIIC_SDA2
    #define GWIIC_SDA2 -1
#endif
#ifndef GWIIC_SCL2
    #define GWIIC_SCL2 -1
#endif

// Static state (NO api storage - passed to micro-task)
static TwoWire *g_bus1 = nullptr;
static TwoWire *g_bus2 = nullptr;
static GwIntervalRunner *g_timers = nullptr;
static int g_counterId = -1;
static GwApi *g_currentApi = nullptr;  // Only valid during micro-task execution
static HalmetSensorList g_sensors;     // Copy of sensors for micro-task use

struct IicBusRuntime {
    TwoWire *wire = nullptr;
    int num = 0;
    int sda = -1;
    int scl = -1;
    int consecutiveProbeFailures = 0;
    unsigned long lastRecoverMs = 0;
    int recoverBackoffExp = 0;
};

static IicBusRuntime g_busRt1;
static IicBusRuntime g_busRt2;

static const int IIC_MAX_PROBE_FAILS_BEFORE_RECOVER = 3;
static const unsigned long IIC_RECOVER_BASE_COOLDOWN_MS = 5000;
static const unsigned long IIC_RECOVER_MAX_COOLDOWN_MS = 60000;

static unsigned long currentRecoverCooldownMs(const IicBusRuntime &busRt) {
    unsigned long cooldown = IIC_RECOVER_BASE_COOLDOWN_MS << busRt.recoverBackoffExp;
    if (cooldown > IIC_RECOVER_MAX_COOLDOWN_MS) cooldown = IIC_RECOVER_MAX_COOLDOWN_MS;
    return cooldown;
}

static void configureBus(TwoWire &wire) {
    // Keep bus conservative for reliability under load.
    wire.setClock(100000);
    wire.setTimeOut(50);
}

static bool probeSensorAddress(TwoWire *wire, int addr) {
    if (!wire || addr <= 0) return true;
    wire->beginTransmission((uint8_t)addr);
    uint8_t err = wire->endTransmission(true);
    return err == 0;
}

static IicBusRuntime* getBusRuntime(int busId) {
    if (busId == 2) return &g_busRt2;
    return &g_busRt1;
}

static bool recoverBusAndReinitSensors(GwApi *api, IicBusRuntime &busRt) {
    if (!busRt.wire || busRt.sda < 0 || busRt.scl < 0) return false;

    unsigned long now = millis();
    if ((now - busRt.lastRecoverMs) < currentRecoverCooldownMs(busRt)) {
        return false;
    }
    busRt.lastRecoverMs = now;

    busRt.wire->end();
    delay(2);
    if (!busRt.wire->begin(busRt.sda, busRt.scl)) {
        if (busRt.recoverBackoffExp < 8) busRt.recoverBackoffExp++;
        return false;
    }
    configureBus(*busRt.wire);

    bool allReinitOk = true;
    for (auto &sensor : g_sensors) {
        if (!sensor || sensor->busId != busRt.num) continue;
        if (!sensor->init(api, busRt.wire)) {
            allReinitOk = false;
        }
    }
    busRt.consecutiveProbeFailures = 0;
    if (allReinitOk) {
        busRt.recoverBackoffExp = 0;
    } else if (busRt.recoverBackoffExp < 8) {
        busRt.recoverBackoffExp++;
    }
    return true;
}

static bool checkBusHealthOrRecover(GwApi *api, HalmetSensorPtr sensor, TwoWire *wire) {
    if (!api || !sensor) return false;
    IicBusRuntime *busRt = getBusRuntime(sensor->busId);
    if (!busRt || !wire) return false;

    if (probeSensorAddress(wire, sensor->addr)) {
        busRt->consecutiveProbeFailures = 0;
        if (busRt->recoverBackoffExp > 0) busRt->recoverBackoffExp--;
        return true;
    }

    busRt->consecutiveProbeFailures++;

    if (busRt->consecutiveProbeFailures >= IIC_MAX_PROBE_FAILS_BEFORE_RECOVER) {
        recoverBusAndReinitSensors(api, *busRt);
    }
    return false;
}

// Initialize an I2C bus
static bool initBus(TwoWire &wire, int sda, int scl) {
    if (sda < 0 || scl < 0) {
        return false;
    }
    if (!wire.begin(sda, scl)) {
        return false;
    }
    configureBus(wire);
    return true;
}

// Bring up bus N if pins are configured and runtime is not yet wired up.
// Safe to call repeatedly; second call is a no-op.
static void ensureBusReady(int busId) {
    if (busId == 1 && !g_bus1) {
        if (initBus(Wire, GWIIC_SDA, GWIIC_SCL)) {
            g_bus1 = &Wire;
            g_busRt1.wire = g_bus1;
            g_busRt1.num = 1;
            g_busRt1.sda = GWIIC_SDA;
            g_busRt1.scl = GWIIC_SCL;
            g_busRt1.consecutiveProbeFailures = 0;
            g_busRt1.lastRecoverMs = 0;
            g_busRt1.recoverBackoffExp = 0;
        }
    } else if (busId == 2 && !g_bus2) {
        if (initBus(Wire1, GWIIC_SDA2, GWIIC_SCL2)) {
            g_bus2 = &Wire1;
            g_busRt2.wire = g_bus2;
            g_busRt2.num = 2;
            g_busRt2.sda = GWIIC_SDA2;
            g_busRt2.scl = GWIIC_SCL2;
            g_busRt2.consecutiveProbeFailures = 0;
            g_busRt2.lastRecoverMs = 0;
            g_busRt2.recoverBackoffExp = 0;
        }
    }
}

TwoWire *getHalmetI2cBus(int busId) {
    ensureBusReady(busId);
    return (busId == 2) ? g_bus2 : g_bus1;
}

/**
 * Deferred hardware initialization - called on first micro-task run.
 */
static bool initHardware(GwApi *api) {
    // Get sensors
    int res = -1;
    auto sensorData = api->taskInterfaces()->get<ConfiguredHalmetSensors>(res);
    g_sensors = sensorData.sensors;
    
    // Initialize buses (idempotent: also covers callers that pre-init via getHalmetI2cBus)
    ensureBusReady(1);
    ensureBusReady(2);
    
    // Create timer runner
    g_timers = new GwIntervalRunner();
    g_counterId = api->addCounter("sensors");
    int activeCount = 0;
    
    for (auto &sensor : g_sensors) {
        TwoWire *wire = (sensor->busId == 2) ? g_bus2 : g_bus1;
        
        if (!wire) {
            continue;
        }
        
        if (!sensor->init(api, wire)) {
            continue;
        }
        
        // Capture sensor and wire for lambda - api comes from g_currentApi during loop()
        HalmetSensorPtr s = sensor;
        if (sensor->useSamplePipeline()) {
            long sampleMs = sensor->sampleIntervalMs > 0 ? sensor->sampleIntervalMs : 1000;
            long publishMs = sensor->intervalMs > 0 ? sensor->intervalMs : 10000;

            g_timers->addAction(sampleMs, [wire, s]() {
                if (g_currentApi) {
                    if (!checkBusHealthOrRecover(g_currentApi, s, wire)) return;
                    s->sample(g_currentApi, wire);
                }
            });
            g_timers->addAction(publishMs, [s]() {
                if (g_currentApi) {
                    s->publish(g_currentApi, g_counterId);
                }
            });
        } else {
            g_timers->addAction(sensor->intervalMs, [wire, s]() {
                if (g_currentApi) {
                    if (!checkBusHealthOrRecover(g_currentApi, s, wire)) return;
                    s->measure(g_currentApi, wire, g_counterId);
                }
            });
        }
        activeCount++;
    }
    
    if (activeCount == 0) {
        delete g_timers;
        g_timers = nullptr;
        return false;
    }
    
    return true;
}

void initIicTask(GwApi *api) {
    // Check for registered sensors before registering micro-task
    int res = -1;
    auto sensorData = api->taskInterfaces()->get<ConfiguredHalmetSensors>(res);
    
    if (sensorData.sensors.empty()) {
        return;
    }
    
    // Register micro-task with init callback
    halmetRegisterMicroTask("IIC", 
        // Periodic task
        [](GwApi* api) {
            if (!g_timers) return;
            
            // Set current api for timer callbacks, run timers, clear api
            g_currentApi = api;
            g_timers->loop();
            g_currentApi = nullptr;
        },
        // One-time init callback
        initHardware
    );
}

#else  // _GWIIC not defined

void initIicTask(GwApi *api) {
    (void)api;
}

TwoWire *getHalmetI2cBus(int busId) {
    (void)busId;
    return nullptr;
}

#endif  // _GWIIC
#endif  // HALMET_IIC_ENABLED
#endif  // BOARD_HALMET
