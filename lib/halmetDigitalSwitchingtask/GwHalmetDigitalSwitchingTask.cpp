/**
 * Halmet Digital Switching Task
 *
 * Single switch bank (instance 0), positions 1..4:
 *   - PGN 127502 in  -> drive MCP23017 A0..A3 relays
 *   - PGN 127501 out -> reports the GPIO indicator state for inputs 1..4
 *                       (DIGITAL_INPUT_1..4); broadcast every 10s and on edges
 *
 * The reported state is ALWAYS the physical GPIO read. The relay command and
 * the indicator are at the same switch position; they will align iff the
 * downstream circuit actually energises, which is the whole point.
 */

#ifdef BOARD_HALMET
#ifdef DIGITAL_SWITCHING_ENABLED

#include "GwHalmetTask.h"
#include "GwHalmetMessagetask.h"
#include "GwIicTask.h"
#include "GwApi.h"
#include "GwLog.h"
#include "hardware.h"
#include "N2kMessages.h"
#include <Wire.h>
#include <Adafruit_MCP23X17.h>
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#include <atomic>

#define BANK_INSTANCE       0
#define NUM_CHANNELS        4          // sw/indicator positions 1..4
#define STATUS_BROADCAST_MS 10000
#define INPUT_DEBOUNCE_MS   20
#define MCP23017_I2C_ADDR   0x20

static const uint8_t kMcpOutputPins[NUM_CHANNELS] = {0, 1, 2, 3};   // A0..A3
static const int     kGpioInputPins[NUM_CHANNELS] = {
    DIGITAL_INPUT_1, DIGITAL_INPUT_2, DIGITAL_INPUT_3, DIGITAL_INPUT_4
};

static GwLog* g_logger = nullptr;
static GwApi* g_api = nullptr;

static Adafruit_MCP23X17 g_mcp;
static bool g_mcpReady = false;

static tN2kBinaryStatus g_indicatorStatus;          // mirrors GPIO reads
static bool g_lastInputState[NUM_CHANNELS] = {false, false, false, false};
static unsigned long g_lastBroadcast = 0;

static std::atomic<bool> g_inputDirty{false};
static TimerHandle_t g_debounceTimer = nullptr;

//=============================================================================
// Helpers
//=============================================================================

static void sampleAndBuildIndicatorStatus(tN2kBinaryStatus &out, bool *latest) {
    N2kResetBinaryStatus(out);
    for (int i = 0; i < NUM_CHANNELS; i++) {
        bool active = (digitalRead(kGpioInputPins[i]) == HIGH);
        latest[i] = active;
        N2kSetStatusBinaryOnStatus(out,
                                   active ? N2kOnOff_On : N2kOnOff_Off,
                                   (uint8_t)(i + 1));
    }
}

static void broadcastIndicators() {
    if (!g_api) return;
    tN2kMsg msg;
    SetN2kBinaryStatus(msg, BANK_INSTANCE, g_indicatorStatus);
    g_api->sendN2kMessage(msg);
}

//=============================================================================
// Input ISR + debounce
//=============================================================================

static void IRAM_ATTR inputIsr() {
    if (!g_debounceTimer) return;
    BaseType_t hpw = pdFALSE;
    g_inputDirty.store(true, std::memory_order_relaxed);
    xTimerResetFromISR(g_debounceTimer, &hpw);
    if (hpw == pdTRUE) portYIELD_FROM_ISR();
}

static void debounceTimerCb(TimerHandle_t /*xTimer*/) {
    if (!g_inputDirty.exchange(false)) return;
    halmetDefer([]() {
        bool changed = false;
        for (int i = 0; i < NUM_CHANNELS; i++) {
            bool active = (digitalRead(kGpioInputPins[i]) == HIGH);
            if (active != g_lastInputState[i]) {
                g_lastInputState[i] = active;
                N2kSetStatusBinaryOnStatus(g_indicatorStatus,
                                           active ? N2kOnOff_On : N2kOnOff_Off,
                                           (uint8_t)(i + 1));
                changed = true;
                if (g_logger) {
                    g_logger->logDebug(GwLog::DEBUG,
                        "DigSwitch: indicator %d -> %s",
                        i + 1, active ? "ON" : "OFF");
                }
            }
        }
        if (changed) broadcastIndicators();
    });
}

//=============================================================================
// PGN 127502 -> MCP23017 relays
//=============================================================================

static void onSwitchControl(const tN2kMsg& msg) {
    unsigned char targetBank;
    tN2kBinaryStatus controlStatus;

    if (!ParseN2kSwitchbankControl(msg, targetBank, controlStatus)) return;
    if (targetBank != BANK_INSTANCE) return;

    if (g_logger) {
        g_logger->logDebug(GwLog::DEBUG,
            "DigSwitch: PGN127502 bank %d", targetBank);
    }
    if (!g_mcpReady) return;

    halmetDefer([controlStatus]() {
        for (uint8_t sw = 1; sw <= NUM_CHANNELS; sw++) {
            tN2kOnOff cmd = N2kGetStatusOnBinaryStatus(controlStatus, sw);
            if (cmd == N2kOnOff_On || cmd == N2kOnOff_Off) {
                g_mcp.digitalWrite(kMcpOutputPins[sw - 1],
                                   cmd == N2kOnOff_On ? HIGH : LOW);
                if (g_logger) {
                    g_logger->logDebug(GwLog::DEBUG,
                        "DigSwitch: relay %d -> %s",
                        sw, cmd == N2kOnOff_On ? "ON" : "OFF");
                }
            }
        }
    });
}

//=============================================================================
// Periodic 10s heartbeat
//=============================================================================

static void digitalSwitchingTask(GwApi* /*api*/) {
    unsigned long now = millis();
    if (now - g_lastBroadcast < STATUS_BROADCAST_MS) return;
    g_lastBroadcast = now;
    sampleAndBuildIndicatorStatus(g_indicatorStatus, g_lastInputState);
    broadcastIndicators();
}

//=============================================================================
// Init
//=============================================================================

static bool digitalSwitchingInit(GwApi* api) {
    g_logger = api->getLogger();
    g_api = api;

    g_logger->logDebug(GwLog::LOG, "DigSwitch: init (bank %d, %d channels)",
                       BANK_INSTANCE, NUM_CHANNELS);

    N2kResetBinaryStatus(g_indicatorStatus);

    g_debounceTimer = xTimerCreate("digSwDeb",
                                   pdMS_TO_TICKS(INPUT_DEBOUNCE_MS),
                                   pdFALSE, nullptr, debounceTimerCb);
    if (!g_debounceTimer) {
        g_logger->logDebug(GwLog::ERROR,
            "DigSwitch: debounce timer create failed - inputs disabled");
    }

    for (int i = 0; i < NUM_CHANNELS; i++) {
        pinMode(kGpioInputPins[i], INPUT);
    }
    sampleAndBuildIndicatorStatus(g_indicatorStatus, g_lastInputState);
    for (int i = 0; i < NUM_CHANNELS; i++) {
        if (g_debounceTimer) {
            attachInterrupt(digitalPinToInterrupt(kGpioInputPins[i]),
                            inputIsr, CHANGE);
        }
    }

    TwoWire *bus = getHalmetI2cBus(1);
    if (!bus) {
        g_logger->logDebug(GwLog::ERROR,
            "DigSwitch: I2C bus 1 unavailable - relays disabled");
    } else if (!g_mcp.begin_I2C(MCP23017_I2C_ADDR, bus)) {
        g_logger->logDebug(GwLog::ERROR,
            "DigSwitch: MCP23017 not found at 0x%02X - relays disabled",
            MCP23017_I2C_ADDR);
    } else {
        g_mcpReady = true;
        for (int i = 0; i < NUM_CHANNELS; i++) {
            g_mcp.pinMode(kMcpOutputPins[i], OUTPUT);
            g_mcp.digitalWrite(kMcpOutputPins[i], LOW);
        }
        g_logger->logDebug(GwLog::LOG,
            "DigSwitch: MCP23017 ready at 0x%02X", MCP23017_I2C_ADDR);
    }

    halmetRegisterPgnCallback(127502, onSwitchControl);
    g_logger->logDebug(GwLog::LOG, "DigSwitch: PGN 127502 callback registered");
    return true;
}

void halmetDigitalSwitchingInit(GwApi* api) {
    halmetRegisterMicroTask("digitalSwitching", digitalSwitchingTask, digitalSwitchingInit);
}

#endif  // DIGITAL_SWITCHING_ENABLED
#endif  // BOARD_HALMET
