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
#include <Preferences.h>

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
    int sensorType = 0;           // 0 = voltage sender, 1 = resistance sender (CCS jumper)
    tN2kFluidType fluidType = N2kft_Fuel;
    uint8_t instance = 0;         // N2K tank instance
    double capacity = 100.0;      // Liters
    float emptyVoltage = 0.0f;    // at 0%, in config units (volts x10 or ohms)
    float fullVoltage = 10.0f;    // at 100%, in config units (volts x10 or ohms)
};

//-----------------------------------------------------------------------------
// Tank calibration points: (sensor value in config units, liters added since
// empty). Persisted in NVS namespace "tankcal" (keys t1/t2) as
// "v1,l1;v2,l2;...". With >= 2 points the tank uses the piecewise-linear
// curve instead of the linear empty/full mapping. Config units: volts x10
// (voltage senders) or ohms (resistance senders) - the same units as the
// tank%dEmptyV/FullV items, so everything the calibration UI shows matches
// what the config form holds.
//-----------------------------------------------------------------------------
#define TANK_CAL_NS "tankcal"
#define TANK_CAL_MAX_POINTS 16

struct TankCal {
    int count = 0;
    float v[TANK_CAL_MAX_POINTS];
    float l[TANK_CAL_MAX_POINTS];
};

static TankCal g_tankCal[2];
// Latest filtered raw reading per tank, in config units (for the calibration UI)
static float g_tankRaw[2] = {0.0f, 0.0f};
// Was the sensor registered at init? Enabling a tank that was OFF at boot
// needs a reboot (the sensor only registers at init) - the OLED menu flags
// this with its reboot-needed indicator.
static bool g_tankRegistered[2] = {false, false};

// Parse "v1,l1;v2,l2;..." into cal, sorted by v. Returns the point count
// (0 on failure). Tolerates trailing separators; ignores garbage after the
// last valid point.
static int tankCalParse(const char *text, TankCal &cal) {
    cal.count = 0;
    if (!text || !*text) return 0;
    const char *p = text;
    while (*p && cal.count < TANK_CAL_MAX_POINTS) {
        char *endv = nullptr;
        char *endl = nullptr;
        float v = strtof(p, &endv);
        if (endv == p) break;
        p = endv;
        if (*p != ',') break;
        p++;
        float l = strtof(p, &endl);
        if (endl == p) break;
        p = endl;
        cal.v[cal.count] = v;
        cal.l[cal.count] = l;
        cal.count++;
        if (*p == ';') p++;
        else if (*p != 0) break;
    }
    // insertion sort by sensor value (n <= 16)
    for (int i = 1; i < cal.count; i++) {
        float vv = cal.v[i], ll = cal.l[i];
        int j = i - 1;
        while (j >= 0 && cal.v[j] > vv) {
            cal.v[j + 1] = cal.v[j];
            cal.l[j + 1] = cal.l[j];
            j--;
        }
        cal.v[j + 1] = vv;
        cal.l[j + 1] = ll;
    }
    return cal.count;
}

static String tankCalSerialize(const TankCal &cal) {
    String s;
    for (int i = 0; i < cal.count; i++) {
        if (i) s += ';';
        // 3 decimals: calibration points keep full ADC resolution (1 LSB is
        // ~0.013 in x0.1V units); the UI displays a rounded view of these
        s += String(cal.v[i], 3);
        s += ',';
        s += String(cal.l[i], 2);
    }
    return s;
}

static void tankCalLoadAll() {
    Preferences prefs;
    if (!prefs.begin(TANK_CAL_NS, true)) return;
    for (int i = 0; i < 2; i++) {
        char key[4];
        snprintf(key, sizeof(key), "t%d", i + 1);
        String s = prefs.getString(key, "");
        tankCalParse(s.c_str(), g_tankCal[i]);
    }
    prefs.end();
}

bool halmetADCTankCalSave(int tankNum, const char *points) {
    if (tankNum < 1 || tankNum > 2) return false;
    TankCal cal;
    if (tankCalParse(points, cal) < 1) return false;
    Preferences prefs;
    if (!prefs.begin(TANK_CAL_NS, false)) return false;
    char key[4];
    snprintf(key, sizeof(key), "t%d", tankNum);
    prefs.putString(key, tankCalSerialize(cal));
    prefs.end();
    // live: the sensor reads g_tankCal on every publish - no reboot needed
    g_tankCal[tankNum - 1] = cal;
    return true;
}

void halmetADCTankCalGet(int tankNum, char *buf, size_t len) {
    if (!buf || len == 0) return;
    buf[0] = 0;
    if (tankNum < 1 || tankNum > 2) return;
    String s = tankCalSerialize(g_tankCal[tankNum - 1]);
    snprintf(buf, len, "%s", s.c_str());
}

float halmetADCTankRaw(int tankNum) {
    if (tankNum < 1 || tankNum > 2) return 0.0f;
    return g_tankRaw[tankNum - 1];
}

bool halmetADCTankRegistered(int tankNum) {
    if (tankNum < 1 || tankNum > 2) return false;
    return g_tankRegistered[tankNum - 1];
}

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
        // Reading in config units: volts x10 (voltage sender) or ohms
        // (resistance sender via the 10 mA CCS: R = V * 100). The Empty/
        // Full items hold the same units, so everything lines up.
        float reading = (cfg.sensorType == 1) ? voltage * 100.0f : voltage * 10.0f;
        // Calibration points win over the linear empty/full mapping when
        // >= 2 points are stored: piecewise-linear sensor value -> liters
        // -> % of capacity. Outside the recorded range the end values hold.
        const TankCal &cal = g_tankCal[cfg.tankIndex];
        if (cal.count >= 2 && cfg.capacity > 0.0) {
            float liters;
            if (reading <= cal.v[0]) {
                liters = cal.l[0];
            } else if (reading >= cal.v[cal.count - 1]) {
                liters = cal.l[cal.count - 1];
            } else {
                liters = cal.l[cal.count - 1];
                for (int i = 1; i < cal.count; i++) {
                    if (reading <= cal.v[i]) {
                        float span = cal.v[i] - cal.v[i - 1];
                        float f = (span > 0.0f) ? (reading - cal.v[i - 1]) / span : 0.0f;
                        liters = cal.l[i - 1] + f * (cal.l[i] - cal.l[i - 1]);
                        break;
                    }
                }
            }
            float pct = liters / (float)cfg.capacity * 100.0f;
            if (pct < 0.0f) pct = 0.0f;
            if (pct > 100.0f) pct = 100.0f;
            return pct;
        }
        // Linear fallback: empty/full in config units. An inverted sender
        // (full below empty) works too - the negative denominator flips
        // the direction; only equal values are invalid.
        float lo = cfg.emptyVoltage;
        float hi = cfg.fullVoltage;
        if (hi == lo) return 0.0f;
        float level = (reading - lo) / (hi - lo);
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

    // Fast (cal-UI) average: the TWO most recent samples (~200 ms at the
    // 100 ms sample rate). Responsive enough to watch a value settle while
    // recording points, but not single-sample noisy. The 8-sample trimmed
    // mean above stays reserved for the N2K publish, which wants a stable
    // bus value - the two paths deliberately use different filtering.
    float fastAverage() const {
        if (sampleCount <= 0) return 0.0f;
        int i1 = (samplePos + MAX_SAMPLES - 1) % MAX_SAMPLES;
        if (sampleCount == 1) return samples[i1];
        int i2 = (samplePos + MAX_SAMPLES - 2) % MAX_SAMPLES;
        return (samples[i1] + samples[i2]) * 0.5f;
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
        // Cal-UI raw value: FAST 2-sample average (~200 ms window) at the
        // 100 ms sample rate - the 8-sample trimmed mean (filteredAverage)
        // lags ~800 ms behind changes and is reserved for the stable N2K
        // publish. Config units: volts x10 or ohms.
        float fast = fastAverage();
        g_tankRaw[cfg.tankIndex] = (cfg.sensorType == 1) ? fast * 100.0f
                                                         : fast * 10.0f;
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
        // (g_tankRaw is maintained by sample() at the sample rate - the
        // calibration UI must not wait for the 10 s publish cycle)

        tN2kMsg msg;
        SetN2kFluidLevel(msg, cfg.instance, cfg.fluidType, level, cfg.capacity);
        api->sendN2kMessage(msg);

        if (counterId >= 0) {
            api->increment(counterId, fluidName(cfg.fluidType));
        }

        LOG_DEBUG(GwLog::DEBUG, "%s: %.2fV -> %.1f%% (fluid=%d%s)",
                  name.c_str(), voltage, level, cfg.fluidType,
                  cfg.sensorType == 1 ? ",R" : "");
    }

    // Backward compatible path when pipeline is disabled.
    void measure(GwApi* api, TwoWire* wire, int counterId) override {
        sample(api, wire);
        publish(api, counterId);
    }
};

/**
 * Power monitor: bus voltage +/- current sense on the HALMET analog inputs.
 * Both values go out in ONE PGN 127508 (DC battery status) message on a
 * single instance (5) - voltage and current are fields of the same PGN,
 * and on this box they describe the same power bus, so one instance
 * carries both. Either channel can be omitted (pass -1); the missing
 * field is sent as NA. (VE.Direct MPPTs own instances 1-3, the BM2
 * battery monitor owns instance 4.)
 */
class ADS1115PowerSensor : public HalmetSensor {
private:
    int voltChan;          // -1 = voltage not configured
    int curChan;           // -1 = current not configured
    int instance;
    float zeroVoltage;     // current: input voltage at 0 A
    float fullVoltage;     // current: input voltage at maxA
    float maxAmps;         // current: full-scale amps
    static constexpr int MAX_SAMPLES = 8;
    struct Ring {
        float samples[MAX_SAMPLES] = {0};
        int count = 0;
        int pos = 0;
        void add(float v) {
            samples[pos] = v;
            pos = (pos + 1) % MAX_SAMPLES;
            if (count < MAX_SAMPLES) count++;
        }
    };
    Ring volt, cur;

    static float trimmedAverage(const Ring &r) {
        if (r.count <= 0) return 0.0f;
        float minV = r.samples[0];
        float maxV = r.samples[0];
        float sum = 0.0f;
        for (int i = 0; i < r.count; i++) {
            float v = r.samples[i];
            sum += v;
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
        // Trim one min/max when enough samples; keeps outlier resistance cheap.
        if (r.count >= 5) {
            sum -= (minV + maxV);
            return sum / (r.count - 2);
        }
        return sum / r.count;
    }

public:
    ADS1115PowerSensor(int vc, int cc, int inst,
                       float zero = 0.0f, float full = 10.0f, float maxA = 20.0f)
        : HalmetSensor(String("ADS1115-Power")),
          voltChan(vc), curChan(cc), instance(inst),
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
        if (voltChan >= 0) volt.add(g_ads.readVoltage(voltChan));
        if (curChan >= 0) cur.add(g_ads.readVoltage(curChan));
    }

    void publish(GwApi* api, int counterId) override {
        bool haveV = (voltChan >= 0 && volt.count > 0);
        bool haveC = (curChan >= 0 && cur.count > 0);
        if (!haveV && !haveC) return;
        GwLog* logger = api->getLogger();

        double volts = N2kDoubleNA;
        if (haveV) volts = (double)trimmedAverage(volt);

        double amps = N2kDoubleNA;
        if (haveC) {
            float a = 0.0f;
            if (fullVoltage > zeroVoltage && maxAmps > 0.0f) {
                a = (trimmedAverage(cur) - zeroVoltage) /
                    (fullVoltage - zeroVoltage) * maxAmps;
                if (a < 0.0f) a = 0.0f;
                if (a > maxAmps) a = maxAmps;
            }
            amps = (double)a;
        }

        tN2kMsg msg;
        SetN2kDCBatStatus(msg, instance, volts, amps);
        api->sendN2kMessage(msg);
        if (counterId >= 0) {
            api->increment(counterId, "power");
        }
        if (haveV && haveC) {
            LOG_DEBUG(GwLog::DEBUG, "Power: %.2fV %.1fA -> PGN 127508 inst %d",
                      volts, amps, instance);
        } else if (haveV) {
            LOG_DEBUG(GwLog::DEBUG, "Power: %.2fV -> PGN 127508 inst %d",
                      volts, instance);
        } else {
            LOG_DEBUG(GwLog::DEBUG, "Power: %.1fA -> PGN 127508 inst %d",
                      amps, instance);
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

    // Sensor type: 0 = voltage sender, 1 = resistance sender (CCS jumper)
    snprintf(nameBuf, sizeof(nameBuf), "tank%dType", tankNum);
    tank.sensorType = config->getInt(String(nameBuf), 0);
    
    // Fluid type (config stores numeric ID matching tN2kFluidType enum)
    snprintf(nameBuf, sizeof(nameBuf), "tank%dFluidType", tankNum);
    int fluidId = config->getInt(String(nameBuf), 0);  // Default to Fuel (0)
    tank.fluidType = static_cast<tN2kFluidType>(fluidId);
    
    // Capacity in liters
    snprintf(nameBuf, sizeof(nameBuf), "tank%dCapacity", tankNum);
    tank.capacity = config->getInt(String(nameBuf), 100);
    
    // Calibration values are taken AS-IS: the items already hold config
    // units (volts x10 for voltage senders, ohms for resistance senders -
    // the same units as the calibration points and the raw readings the
    // calibration UI shows). Do not rescale here or the level math mixes
    // units.
    snprintf(nameBuf, sizeof(nameBuf), "tank%dEmptyV", tankNum);
    tank.emptyVoltage = config->getInt(String(nameBuf), 0);
    
    snprintf(nameBuf, sizeof(nameBuf), "tank%dFullV", tankNum);
    tank.fullVoltage = config->getInt(String(nameBuf), 100);
    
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

    tankCalLoadAll();
    TankConfig tank1 = loadTankConfig(api, 1);
    TankConfig tank2 = loadTankConfig(api, 2);
    g_tankRegistered[0] = tank1.enabled;
    g_tankRegistered[1] = tank2.enabled;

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
        if (busVoltEn || curEn) {
            // One merged sensor: PGN 127508 instance 5 carries voltage
            // and/or current in a single message (NA where not configured).
            // VE.Direct owns instances 1-3, BM2 owns 4.
            list->sensors.push_back(std::make_shared<ADS1115PowerSensor>(
                busVoltEn ? busVoltChan : -1,
                curEn ? curChan : -1,
                5, curZero, curFull, curMaxA));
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
