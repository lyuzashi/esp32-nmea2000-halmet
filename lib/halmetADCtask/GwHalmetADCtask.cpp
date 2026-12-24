/**
 * ADC Tank Input Sensor for Halmet
 * 
 * Reads ADS1115 ADC via I2C and sends Tank Level PGN 127505.
 * Architecture:
 * - Registers as IIC sensors - one logical sensor per tank
 * - Both tank sensors share one ADS1115 device instance
 * - Uses sample/publish pipeline to smooth noise and reduce outliers
 * - Sends N2K PGN 127505 frequently for stateless display compatibility
 * 
 * Uses I2C bus managed by GwIicTask (no separate Wire.begin())
 */
#include "GwHalmetADCtask.h"
#include "GwHardware.h"

#ifdef BOARD_HALMET
#ifdef ADC_TANK_ENABLED
#ifdef _GWIIC  // Requires I2C support

#include "GwApi.h"
#include "GwLog.h"
#include "GwHalmetSensor.h"
#include "N2kMessages.h"
#include <Adafruit_ADS1X15.h>

// ADS1115 I2C address on HALMET
#define ADS1115_ADDR 0x4B

// HALMET input scaling: 20k/2.2k divider -> (20+2.2)/2.2 = 10.09x
// (Hat Labs HALMET: 0-33 V measurement range, inputs rated -32..+32 V;
// confirmed against the hatlabs docs and the HALMET example-firmware
// ecosystem, which use the same multiplier).
// ADS1115 GAIN_ONE (±4.096 V): 33 V maps to 3.27 V at the converter -
// headroom to ~41 V, but the inputs are only rated to 33 V.
static const float VOLTAGE_DIVIDER_SCALE = (20.0f + 2.2f) / 2.2f;

// Tank configuration
struct TankConfig {
    bool enabled = false;
    uint8_t tankIndex = 0;        // 0 for tank1, 1 for tank2
    int channel = 0;              // ADC channel (0-3)
    tN2kFluidType fluidType = N2kft_Fuel;
    uint8_t instance = 0;         // N2K tank instance
    double capacity = 100.0;      // Liters
    float emptyVoltage = 0.0f;    // Voltage at 0%
    float fullVoltage = 10.0f;    // Voltage at 100%
};

/**
 * Shared ADS1115 hardware access.
 */
class ADS1115Shared {
private:
    Adafruit_ADS1115 adc;
    bool initialized = false;

public:
    bool init(GwApi* api, TwoWire* wire) {
        if (initialized) return true;
        adc.setGain(GAIN_ONE);  // ±4.096V range
        if (!adc.begin(ADS1115_ADDR, wire)) {
            api->getLogger()->logDebug(GwLog::ERROR, "ADS1115: init failed at 0x%02X", ADS1115_ADDR);
            return false;
        }
        initialized = true;
        api->getLogger()->logDebug(GwLog::LOG, "ADS1115: ready at 0x%02X", ADS1115_ADDR);
        return true;
    }

    float readVoltage(int channel) {
        if (!initialized || channel < 0 || channel > 3) return 0.0f;
        int16_t rawAdc = adc.readADC_SingleEnded(channel);
        float adcVolts = adc.computeVolts(rawAdc);
        return adcVolts * VOLTAGE_DIVIDER_SCALE;
    }
};

static ADS1115Shared g_ads;

/**
 * One logical tank sensor. Two instances can share one ADS1115.
 */
class ADS1115TankSensor : public HalmetSensor {
private:
    TankConfig cfg;
    static constexpr int MAX_SAMPLES = 8;
    float samples[MAX_SAMPLES] = {0};
    int sampleCount = 0;
    int samplePos = 0;

    static const char* fluidName(tN2kFluidType fluidType) {
        switch (fluidType) {
            case N2kft_Fuel: return "fuel";
            case N2kft_Water: return "water";
            case N2kft_GrayWater: return "gray";
            case N2kft_LiveWell: return "livewell";
            case N2kft_Oil: return "oil";
            case N2kft_BlackWater: return "black";
            default: return "unknown";
        }
    }

    float voltageToLevel(float voltage) const {
        if (cfg.fullVoltage <= cfg.emptyVoltage) return 0.0f;
        float level = (voltage - cfg.emptyVoltage) / (cfg.fullVoltage - cfg.emptyVoltage);
        if (level < 0.0f) level = 0.0f;
        if (level > 1.0f) level = 1.0f;
        return level * 100.0f;
    }

    float filteredAverage() const {
        if (sampleCount <= 0) return 0.0f;
        float minV = samples[0];
        float maxV = samples[0];
        float sum = 0.0f;
        for (int i = 0; i < sampleCount; i++) {
            float v = samples[i];
            sum += v;
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
        // Trim one min/max when enough samples; keeps outlier resistance cheap.
        if (sampleCount >= 5) {
            sum -= (minV + maxV);
            return sum / (sampleCount - 2);
        }
        return sum / sampleCount;
    }

public:
    ADS1115TankSensor(const TankConfig& tankCfg)
        : HalmetSensor(String("ADS1115-Tank") + String((int)tankCfg.tankIndex + 1)), cfg(tankCfg) {
        addr = ADS1115_ADDR;
        // Publish every 10s; sample faster for smoothing.
        intervalMs = 10000;
        sampleIntervalMs = 100;
    }

    bool useSamplePipeline() const override {
        return true;
    }

    bool init(GwApi* api, TwoWire* wire) override {
        return g_ads.init(api, wire);
    }

    void sample(GwApi* api, TwoWire* wire) override {
        (void)api;
        (void)wire;
        float voltage = g_ads.readVoltage(cfg.channel);
        samples[samplePos] = voltage;
        samplePos = (samplePos + 1) % MAX_SAMPLES;
        if (sampleCount < MAX_SAMPLES) sampleCount++;
    }

    void publish(GwApi* api, int counterId) override {
        if (sampleCount <= 0) return;
        // Live enable check: the OLED settings menu toggles tank%dEnable in
        // config without re-registering the sensor - honour it here so a
        // disable takes effect on the next publish (~10 s) without a reboot.
        char nameBuf[24];
        snprintf(nameBuf, sizeof(nameBuf), "tank%dEnable", cfg.tankIndex + 1);
        if (!api->getConfig()->getBool(String(nameBuf), false)) return;
        GwLog* logger = api->getLogger();

        float voltage = filteredAverage();
        float level = voltageToLevel(voltage);

        tN2kMsg msg;
        SetN2kFluidLevel(msg, cfg.instance, cfg.fluidType, level, cfg.capacity);
        api->sendN2kMessage(msg);

        if (counterId >= 0) {
            api->increment(counterId, fluidName(cfg.fluidType));
        }

        LOG_DEBUG(GwLog::DEBUG, "%s: %.2fV -> %.1f%% (type=%d)",
                  name.c_str(), voltage, level, cfg.fluidType);
    }

    // Backward compatible path when pipeline is disabled.
    void measure(GwApi* api, TwoWire* wire, int counterId) override {
        sample(api, wire);
        publish(api, counterId);
    }
};

/**
 * Power monitor sensor: bus voltage or current sense on an ADS1115 channel.
 * Published as PGN 127508 (DC battery status) on dedicated instances:
 *   instance 5 = bus voltage (current NA) - e.g. the 12V NMEA rail
 *   instance 6 = current (voltage NA)     - e.g. network total via a hall
 *                                           sense module (ACS712-style)
 * 127508 is the common N2K PGN carrying DC voltage/current, so battery
 * displays/MFDs show these. (VE.Direct MPPTs own instances 1-3, the BM2
 * battery monitor owns instance 4.)
 */
class ADS1115PowerSensor : public HalmetSensor {
public:
    enum Kind { KIND_BUS_VOLT, KIND_CURRENT };
private:
    Kind kind;
    int channel;
    int instance;
    float zeroVoltage;   // current only: input voltage at 0 A
    float fullVoltage;   // current only: input voltage at maxA
    float maxAmps;       // current only: full-scale amps
    static constexpr int MAX_SAMPLES = 8;
    float samples[MAX_SAMPLES] = {0};
    int sampleCount = 0;
    int samplePos = 0;

    float filteredAverage() const {
        if (sampleCount <= 0) return 0.0f;
        float minV = samples[0];
        float maxV = samples[0];
        float sum = 0.0f;
        for (int i = 0; i < sampleCount; i++) {
            float v = samples[i];
            sum += v;
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
        // Trim one min/max when enough samples; keeps outlier resistance cheap.
        if (sampleCount >= 5) {
            sum -= (minV + maxV);
            return sum / (sampleCount - 2);
        }
        return sum / sampleCount;
    }

public:
    ADS1115PowerSensor(Kind k, int chan, int inst,
                       float zero = 0.0f, float full = 10.0f, float maxA = 20.0f)
        : HalmetSensor(String(k == KIND_BUS_VOLT ? "ADS1115-BusVolt" : "ADS1115-Current")),
          kind(k), channel(chan), instance(inst),
          zeroVoltage(zero), fullVoltage(full), maxAmps(maxA) {
        addr = ADS1115_ADDR;
        intervalMs = 10000;
        // Power is slow-moving; sample sparser than the tank sender
        sampleIntervalMs = 500;
    }

    bool useSamplePipeline() const override {
        return true;
    }

    bool init(GwApi* api, TwoWire* wire) override {
        return g_ads.init(api, wire);
    }

    void sample(GwApi* api, TwoWire* wire) override {
        (void)api;
        (void)wire;
        float voltage = g_ads.readVoltage(channel);
        samples[samplePos] = voltage;
        samplePos = (samplePos + 1) % MAX_SAMPLES;
        if (sampleCount < MAX_SAMPLES) sampleCount++;
    }

    void publish(GwApi* api, int counterId) override {
        if (sampleCount <= 0) return;
        GwLog* logger = api->getLogger();
        // Live enable check (same pattern as the tank sensor)
        const char *enName = (kind == KIND_BUS_VOLT) ? "busVoltEnable" : "curSenseEnable";
        if (!api->getConfig()->getBool(String(enName), false)) return;

        float voltage = filteredAverage();
        tN2kMsg msg;
        if (kind == KIND_BUS_VOLT) {
            SetN2kDCBatStatus(msg, instance, (double)voltage, N2kDoubleNA);
            api->sendN2kMessage(msg);
            if (counterId >= 0) {
                api->increment(counterId, "busvolt");
            }
            LOG_DEBUG(GwLog::DEBUG, "BusVolt: %.2fV -> PGN 127508 inst %d",
                      voltage, instance);
        } else {
            float amps = 0.0f;
            if (fullVoltage > zeroVoltage && maxAmps > 0.0f) {
                amps = (voltage - zeroVoltage) / (fullVoltage - zeroVoltage) * maxAmps;
                if (amps < 0.0f) amps = 0.0f;
                if (amps > maxAmps) amps = maxAmps;
            }
            SetN2kDCBatStatus(msg, instance, N2kDoubleNA, (double)amps);
            api->sendN2kMessage(msg);
            if (counterId >= 0) {
                api->increment(counterId, "current");
            }
            LOG_DEBUG(GwLog::DEBUG, "Current: %.1fA (%.2fV) -> PGN 127508 inst %d",
                      amps, voltage, instance);
        }
    }

    // Backward compatible path when pipeline is disabled.
    void measure(GwApi* api, TwoWire* wire, int counterId) override {
        sample(api, wire);
        publish(api, counterId);
    }
};

/**
 * Load tank configuration from config.
 * Numeric fluid type IDs in config map directly to tN2kFluidType enum values.
 */
static TankConfig loadTankConfig(GwApi* api, int tankNum) {
    GwLog* logger = api->getLogger();
    GwConfigHandler* config = api->getConfig();
    TankConfig tank;
    char nameBuf[32];
    
    // Tank enable
    snprintf(nameBuf, sizeof(nameBuf), "tank%dEnable", tankNum);
    tank.enabled = config->getBool(String(nameBuf), false);
    
    if (!tank.enabled) return tank;
    
    tank.tankIndex = tankNum - 1;
    tank.instance = tankNum - 1;
    // ADC channel is configurable (hardware-wiring dependent); the defaults
    // are the two spare inputs (A2/A3) per the current hardware plan
    snprintf(nameBuf, sizeof(nameBuf), "tank%dChannel", tankNum);
    int chan = config->getInt(String(nameBuf), tankNum == 1 ? 2 : 3);
    tank.channel = (chan >= 0 && chan <= 3) ? chan : (tankNum == 1 ? 2 : 3);
    
    // Fluid type (config stores numeric ID matching tN2kFluidType enum)
    snprintf(nameBuf, sizeof(nameBuf), "tank%dFluidType", tankNum);
    int fluidId = config->getInt(String(nameBuf), 0);  // Default to Fuel (0)
    tank.fluidType = static_cast<tN2kFluidType>(fluidId);
    
    // Capacity in liters
    snprintf(nameBuf, sizeof(nameBuf), "tank%dCapacity", tankNum);
    tank.capacity = config->getInt(String(nameBuf), 100);
    
    // Voltage calibration (stored as 0.1V units in config)
    snprintf(nameBuf, sizeof(nameBuf), "tank%dEmptyV", tankNum);
    tank.emptyVoltage = config->getInt(String(nameBuf), 0) / 10.0f;
    
    snprintf(nameBuf, sizeof(nameBuf), "tank%dFullV", tankNum);
    tank.fullVoltage = config->getInt(String(nameBuf), 100) / 10.0f;
    
    LOG_DEBUG(GwLog::LOG, "Tank%d: ch=A%d, type=%d, capacity=%.0fL, empty=%.1fV, full=%.1fV",
              tankNum, tank.channel, tank.fluidType, tank.capacity, 
              tank.emptyVoltage, tank.fullVoltage);
    
    return tank;
}

/**
 * Register ADC sensor with IIC task.
 */
void halmetADCInit(GwApi* api) {
    GwLog* logger = api->getLogger();
    LOG_DEBUG(GwLog::LOG, "ADC: registering");

    TankConfig tank1 = loadTankConfig(api, 1);
    TankConfig tank2 = loadTankConfig(api, 2);

    // Power monitors: bus voltage / current sense (config-gated)
    GwConfigHandler* config = api->getConfig();
    bool busVoltEn = config->getBool(config->busVoltEnable, false);
    int busVoltChan = config->getInt(config->busVoltChannel, 0);
    bool curEn = config->getBool(config->curSenseEnable, false);
    int curChan = config->getInt(config->curSenseChannel, 1);
    float curZero = config->getInt(config->curSenseZeroV, 25) / 10.0f;
    float curFull = config->getInt(config->curSenseFullV, 45) / 10.0f;
    float curMaxA = (float)config->getInt(config->curSenseMaxA, 20);
    if (busVoltChan < 0 || busVoltChan > 3) busVoltChan = 0;
    if (curChan < 0 || curChan > 3) curChan = 1;
    LOG_DEBUG(GwLog::LOG, "Power: busVolt=%d(ch%d) current=%d(ch%d zero=%.1fV full=%.1fV max=%.0fA)",
              busVoltEn, busVoltChan, curEn, curChan, curZero, curFull, curMaxA);

    // Register one logical sensor per tank (shared ADS1115 hardware),
    // plus the enabled power monitors.
    api->taskInterfaces()->update<ConfiguredHalmetSensors>(
        [tank1, tank2, busVoltEn, busVoltChan, curEn, curChan, curZero, curFull, curMaxA](ConfiguredHalmetSensors* list) {
        if (tank1.enabled) {
            list->sensors.push_back(std::make_shared<ADS1115TankSensor>(tank1));
        }
        if (tank2.enabled) {
            list->sensors.push_back(std::make_shared<ADS1115TankSensor>(tank2));
        }
        if (busVoltEn) {
            // Instance 5: bus voltage (VE.Direct owns 1-3, BM2 owns 4)
            list->sensors.push_back(std::make_shared<ADS1115PowerSensor>(
                ADS1115PowerSensor::KIND_BUS_VOLT, busVoltChan, 5));
        }
        if (curEn) {
            // Instance 6: current
            list->sensors.push_back(std::make_shared<ADS1115PowerSensor>(
                ADS1115PowerSensor::KIND_CURRENT, curChan, 6,
                curZero, curFull, curMaxA));
        }
        return true;
    });

    LOG_DEBUG(GwLog::LOG, "ADC: registered with IIC task");
}

#else  // _GWIIC not defined

void halmetADCInit(GwApi* api) {
    api->getLogger()->logDebug(GwLog::DEBUG, "ADC: disabled (no I2C)");
}

#endif  // _GWIIC
#endif  // ADC_TANK_ENABLED
#endif  // BOARD_HALMET
