/**
 * Halmet OLED Status Display Task
 *
 * Drives a small SSD1306 128x64 (or 128x32) I2C OLED to show a periodic
 * snapshot of gateway status. Reuses the shared Halmet I2C bus via
 * getHalmetI2cBus() so it does not have to manage its own Wire instance.
 *
 * The display is refreshed each microtask tick (~5 s). All I2C work runs
 * on the main halmet task; we never touch the bus from an ISR.
 *
 * Build with:  -D OLED_ENABLED
 * Optional:    -D OLED_I2C_ADDR=0x3C
 *              -D OLED_WIDTH=128
 *              -D OLED_HEIGHT=64
 *              -D OLED_BUS_ID=1
 */

#ifdef BOARD_HALMET
#ifdef OLED_ENABLED

#include "GwHalmetOLEDTask.h"
#include "GwHalmetTask.h"
#include "GwIicTask.h"
#include "GwApi.h"
#include "GwLog.h"

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Cross-task data accessors for the status screens. Forward-declared here
// (no cross-library includes needed); the guards mirror the defining
// tasks' compile conditions - the non-BLE 'halmet' env builds this task
// without them.
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)
void halmetBleBatteryGetStats(float &voltage, uint8_t &soc, int8_t &rssi,
                              uint32_t &lastAdvMs, uint32_t &matchCount);
int halmetBleApiGetConnCount();
void halmetBleBatterySetEnabled(bool enabled);
#define OLED_HAS_BLE_DATA 1
#endif

#ifdef HALMET_RESTART_COUNTER_ENABLED
void halmetRestartGetInfo(uint32_t &total, const char *&reason);
#endif

// ADC task accessor (compiled in both envs - ADC_TANK_ENABLED is a base flag)
bool halmetADCTankRegistered(int tankNum);

// main.cpp: schedules ESP.restart() after a short delay (800 ms) so logs
// and the response path flush first. Used by the OLED reboot menu item.
extern bool delayedRestart();

#ifndef OLED_I2C_ADDR
#define OLED_I2C_ADDR 0x3C
#endif
#ifndef OLED_WIDTH
#define OLED_WIDTH 128
#endif
#ifndef OLED_HEIGHT
#define OLED_HEIGHT 32
#endif
#ifndef OLED_BUS_ID
#define OLED_BUS_ID 1
#endif

static GwLog *g_logger = nullptr;
static Adafruit_SSD1306 *g_display = nullptr;
static bool g_ready = false;

// transient message overlay (e.g. the BLE pairing PIN) - takes precedence
// over the status summary until the deadline passes
static char g_message[64] = "";
static unsigned long g_messageUntil = 0;

// full-screen pairing PIN - takes precedence over everything until the
// deadline passes or a caller hides it
static volatile bool g_pinActive = false;
static volatile uint32_t g_pin = 0;
static unsigned long g_pinUntil = 0;

//-----------------------------------------------------------------------------
// Message overlay API (callable from other tasks - e.g. to show the BLE
// pairing PIN while a connection attempt is pending)
//-----------------------------------------------------------------------------

void halmetOledShowMessage(const char *msg, unsigned long durationMs) {
    snprintf(g_message, sizeof(g_message), "%s", msg ? msg : "");
    g_messageUntil = millis() + durationMs;
}

void halmetOledClearMessage() {
    g_message[0] = 0;
    g_messageUntil = 0;
}

void halmetOledShowPairingPin(uint32_t pin, unsigned long durationMs) {
    g_pin = pin;
    g_pinUntil = millis() + durationMs;
    g_pinActive = true;   // flag last: render only ever sees a set pin
}

void halmetOledHidePairingPin() {
    g_pinActive = false;
    g_pinUntil = 0;
}

//-----------------------------------------------------------------------------
// Rendering
//-----------------------------------------------------------------------------

static void formatUptime(unsigned long secs, char *out, size_t outLen) {
    unsigned long h = secs / 3600;
    unsigned long m = (secs % 3600) / 60;
    unsigned long s = secs % 60;
    if (h > 0) {
        snprintf(out, outLen, "%luh%02lum", h, m);
    } else {
        snprintf(out, outLen, "%02lu:%02lu", m, s);
    }
}

// Six digits at text size 3: ~21 px advance each (~123 px total), 24 px
// tall - the largest 6-digit layout that fits a 128x32 panel, with a small
// PAIRING label underneath. Centers itself on taller panels too.
static void renderPairingPin(uint32_t pin) {
    char digits[8];
    snprintf(digits, sizeof(digits), "%06lu", (unsigned long)pin);

    g_display->clearDisplay();
    g_display->setTextColor(SSD1306_WHITE);

    const int16_t contentH = 24 + 8;   // digits (size 3) + label (size 1)
    const int16_t y0 = (OLED_HEIGHT > contentH)
                     ? (int16_t)((OLED_HEIGHT - contentH) / 2) : 0;

    int16_t x1, y1;
    uint16_t w, h;
    g_display->setTextSize(3);
    g_display->getTextBounds(digits, 0, 0, &x1, &y1, &w, &h);
    g_display->setCursor((int16_t)((OLED_WIDTH - (int16_t)w) / 2 - x1), (int16_t)(y0 - y1));
    g_display->print(digits);

    static const char label[] = "PAIRING";
    g_display->setTextSize(1);
    g_display->getTextBounds(label, 0, 0, &x1, &y1, &w, &h);
    g_display->setCursor((int16_t)((OLED_WIDTH - (int16_t)w) / 2 - x1), (int16_t)(y0 + 24 - y1));
    g_display->print(label);

    g_display->display();
}

//-----------------------------------------------------------------------------
// 1-button UI: screen navigation + status screens
//
// Short press cycles screens; long press is reserved for the (future)
// settings menu. The core button task keeps its own 10ms polling and the
// 12s factory-reset safety - this UI only reacts to short/long presses
// well below that. Detection runs on the halmet task's fast lane (~25ms),
// so all I2C work stays on the main task.
//-----------------------------------------------------------------------------

#define UI_FAST_TICK_MS   25      // button poll rate
#define UI_DATA_TICK_MS   2000    // status refresh rate
#define BTN_LONG_MS       1200    // hold >= this => long press
#define BTN_DEBOUNCE_N    2       // consecutive samples to accept a level

#ifndef GWBUTTON_ACTIVE
#define BTN_ACTIVE_LEVEL  0       // active LOW (matches the core default)
#else
#define BTN_ACTIVE_LEVEL  GWBUTTON_ACTIVE
#endif

enum { SCREEN_GATEWAY = 0, SCREEN_POWER = 1, SCREEN_SETTINGS = 2, SCREEN_ABOUT = 3,
       SCREEN_COUNT = 4 };

static int g_screen = SCREEN_GATEWAY;
static bool g_uiDirty = true;
static unsigned long g_lastRenderMs = 0;
// settings-screen state
static int g_settingsSel = 0;
static GwApi *g_uiApi = nullptr;
static unsigned long g_toggleAtMs = 0;   // re-render window after a toggle
// Set when a menu toggle cannot apply live (e.g. enabling a tank that was
// off at boot - its sensor only registers at init). Shown as a small
// corner block on every screen; the reboot itself clears it (RAM state).
static bool g_rebootNeeded = false;

//-----------------------------------------------------------------------------
// Settings screen: feature toggles + actions. Long press toggles the
// selected item (or performs an action item's action, e.g. Reboot);
// short press moves the selection (after the last item it advances to the
// next screen). Config writes go through the message queue - the same path
// the web UI uses - so config changes stay single-threaded. The BM2 task
// applies its flag live via halmetBleBatterySetEnabled; the tank sensors
// re-check their enable item on every publish.
//-----------------------------------------------------------------------------

struct SettingsItem {
    const char *configName;   // nullptr for action items
    const char *label;
    bool def;                 // default when the config item is absent
    bool isAction;            // true: long press performs an action instead
};

static const SettingsItem g_settingsItems[] = {
    {"battMonitorEn", "BM2 mon",      true,  false},
    {"tank1Enable",   "Tank 1",       false, false},
    {"tank2Enable",   "Tank 2",       false, false},
    {nullptr,         "Reboot board", false, true}
};
static const int g_settingsCount = sizeof(g_settingsItems) / sizeof(g_settingsItems[0]);

class OledConfigToggle : public GwMessage {
    GwApi *api;
    String name;
    String value;
public:
    OledConfigToggle(GwApi *a, const String &n, const String &v)
        : GwMessage(F("oled toggle")), api(a), name(n), value(v) {}
protected:
    virtual void processImpl() {
        api->getConfig()->updateValue(name, value);
        // updateValue() writes NVS only - the in-memory values that every
        // getBool/getInt consumer reads stay stale until reboot. loadConfig()
        // re-reads NVS into memory, making the toggle live for the menu, the
        // tank publish checks and the web /api/config. Runs on the core-loop
        // task (same context as the write); the read/write window is
        // microseconds and toggles are rare.
        api->getConfig()->loadConfig();
#if defined(OLED_HAS_BLE_DATA)
        // The BM2 task caches the enable flag; tell it directly (the config
        // write above covers persistence + the web UI).
        if (name == "battMonitorEn") {
            halmetBleBatterySetEnabled(value == "true");
        }
#endif
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG, "OLED: toggled %s -> %s",
                               name.c_str(), value.c_str());
        }
    }
};

#ifdef GWBUTTON_PIN
// button detection state (raw pin sampling with simple debounce)
static int g_btnLastRaw = 1;
static int g_btnRawCount = 0;
static int g_btnStable = 9;   // unknown until the first debounced sample
static unsigned long g_btnDownMs = 0;
static bool g_btnLongFired = false;

static void onUiShortPress() {
    if (g_screen == SCREEN_SETTINGS && g_settingsSel < g_settingsCount - 1) {
        // move the selection within the settings list
        g_settingsSel++;
        g_uiDirty = true;
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG, "OLED: settings item %d", g_settingsSel);
        }
        return;
    }
    g_settingsSel = 0;
    g_screen = (g_screen + 1) % SCREEN_COUNT;
    g_uiDirty = true;
    if (g_logger) {
        g_logger->logDebug(GwLog::LOG, "OLED: short press -> screen %d", g_screen);
    }
}

static void onUiLongPress() {
    if (g_logger) {
        // Diagnostic: distinguishes "event never fired" from "write failed"
        // in serial logs if a toggle ever seems unresponsive again.
        g_logger->logDebug(GwLog::LOG, "OLED: long press (screen %d, item %d)",
                           g_screen, g_settingsSel);
    }
    if (g_screen != SCREEN_SETTINGS || !g_uiApi) return;
    const SettingsItem &item = g_settingsItems[g_settingsSel];
    if (item.isAction) {
        // Reboot: show the message, then hand over to the core's delayed
        // restart (800 ms -> ESP.restart). deliberate long-press only -
        // the core's 12 s factory-reset safety is untouched.
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG, "OLED: reboot requested");
        }
        if (g_ready && g_display) {
            g_display->clearDisplay();
            g_display->setTextSize(1);
            g_display->setTextColor(SSD1306_WHITE);
            g_display->setCursor(0, 0);
            g_display->print(F("Rebooting..."));
            g_display->display();
        }
        delayedRestart();
        return;
    }
    bool on = g_uiApi->getConfig()->getBool(String(item.configName), item.def);
    // A tank that was OFF at boot has no sensor registered - enabling it
    // from the menu can't take effect until a reboot. Flag it (corner
    // indicator on every screen) instead of pretending the toggle worked.
    if (!on) {
        int tankNum = 0;
        if (strcmp(item.configName, "tank1Enable") == 0) tankNum = 1;
        if (strcmp(item.configName, "tank2Enable") == 0) tankNum = 2;
        if (tankNum > 0 && !halmetADCTankRegistered(tankNum)) {
            g_rebootNeeded = true;
            if (g_logger) {
                g_logger->logDebug(GwLog::LOG,
                    "OLED: reboot needed - tank %d was off at boot (sensor not registered)",
                    tankNum);
            }
        }
    }
    GwMessage *m = new OledConfigToggle(g_uiApi, String(item.configName),
                                        on ? String("false") : String("true"));
    g_uiApi->getQueue()->sendAndForget(m);
    m->unref();
    g_toggleAtMs = millis();   // re-render until the new value shows
    g_uiDirty = true;
}

static void uiButtonPoll() {
    int raw = digitalRead(GWBUTTON_PIN);
    if (raw == g_btnLastRaw) {
        g_btnRawCount++;
    } else {
        g_btnLastRaw = raw;
        g_btnRawCount = 1;
    }
    if (g_btnRawCount < BTN_DEBOUNCE_N || raw == g_btnStable) return;
    // accepted level transition
    g_btnStable = raw;
    unsigned long now = millis();
    if (raw == BTN_ACTIVE_LEVEL) {
        g_btnDownMs = now;          // press started
        g_btnLongFired = false;
    } else if (g_btnDownMs != 0 && !g_btnLongFired) {
        onUiShortPress();           // released before the long threshold
        g_btnDownMs = 0;
    }
}

static void uiButtonLongCheck() {
    if (g_btnStable == BTN_ACTIVE_LEVEL && !g_btnLongFired &&
        g_btnDownMs != 0 && millis() - g_btnDownMs >= BTN_LONG_MS) {
        g_btnLongFired = true;
        onUiLongPress();
    }
}
#else  // !GWBUTTON_PIN
static void uiButtonPoll() {}
static void uiButtonLongCheck() {}
#endif // GWBUTTON_PIN

static void drawLine(int16_t y, const char *text) {
    g_display->setCursor(0, y);
    g_display->print(text);
}

// Screen 1: gateway health - BLE, N2K bus state + aggregate rate, heap,
// uptime. Deliberately NO per-message data: is the gateway healthy and
// passing traffic, not what the traffic is.
static void renderGateway(GwApi *api) {
    GwApi::Status st;
    api->getStatus(st);

    char l0[22], l1[22], l2[22], l3[22];
    snprintf(l0, sizeof(l0), "%.21s", st.systemName.c_str());

#ifdef OLED_HAS_BLE_DATA
    int clients = halmetBleApiGetConnCount();
    if (clients > 0) {
        snprintf(l1, sizeof(l1), "BLE: %d client%s", clients, clients > 1 ? "s" : "");
    } else {
        snprintf(l1, sizeof(l1), "BLE: advertising");
    }
#else
    snprintf(l1, sizeof(l1), "BLE: n/a");
#endif

    {
        static unsigned long lastRx = 0;
        static unsigned long lastRxMs = 0;
        unsigned long now = millis();
        unsigned long rate = 0;
        if (lastRxMs != 0 && now > lastRxMs) {
            rate = (st.n2kRx - lastRx) * 1000UL / (now - lastRxMs);
        }
        lastRx = st.n2kRx;
        lastRxMs = now;
        if (halmetIsTwaiRunning()) {
            snprintf(l2, sizeof(l2), "N2K: up %lu/s", rate);
        } else {
            snprintf(l2, sizeof(l2), "N2K: %s", halmetGetTwaiState());
        }
    }

    char up[12];
    formatUptime(millis() / 1000UL, up, sizeof(up));
    snprintf(l3, sizeof(l3), "%luk  up %s",
             (unsigned long)(ESP.getFreeHeap() / 1024UL), up);

    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    drawLine(0, l0);
    drawLine(8, l1);
    drawLine(16, l2);
    drawLine(24, l3);
    g_display->display();
}

// Screen 2: battery monitor health (slow-changing stats, no live data).
static void renderPower() {
    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    drawLine(0, "BATTERY MONITOR");
#ifdef OLED_HAS_BLE_DATA
    float voltage = 0;
    uint8_t soc = 0;
    int8_t rssi = 0;
    uint32_t lastAdv = 0, matches = 0;
    halmetBleBatteryGetStats(voltage, soc, rssi, lastAdv, matches);
    if (lastAdv == 0) {
        drawLine(8, "no BM2 data yet");
    } else {
        char l1[22], l2[22];
        snprintf(l1, sizeof(l1), "%.2f V   %u %%", (double)voltage, (unsigned)soc);
        snprintf(l2, sizeof(l2), "rssi %d   %lus ago", (int)rssi,
                 (unsigned long)((millis() - lastAdv) / 1000UL));
        drawLine(8, l1);
        drawLine(16, l2);
    }
#else
    drawLine(8, "not available");
#endif
    g_display->display();
}

// Screen 3: settings - feature toggles + the reboot action (long press on
// the selected item; short press moves the selection, then leaves the
// screen). Four items fill the 32px panel exactly - the button hint lives
// on the ABOUT screen.
static void renderSettings(GwApi *api) {
    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    char line[22];
    for (int i = 0; i < g_settingsCount; i++) {
        const SettingsItem &item = g_settingsItems[i];
        if (item.isAction) {
            // Action item: no ON/OFF state
            snprintf(line, sizeof(line), "%s %s",
                     i == g_settingsSel ? ">" : " ", item.label);
        } else {
            bool on = api->getConfig()->getBool(String(item.configName), item.def);
            snprintf(line, sizeof(line), "%s %s: %s",
                     i == g_settingsSel ? ">" : " ", item.label, on ? "ON" : "OFF");
        }
        drawLine((int16_t)(i * 8), line);
    }
    g_display->display();
}

// Screen 4: identity + restart info + the button hint.
static void renderAbout(GwApi *api) {
    GwApi::Status st;
    api->getStatus(st);
    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    char l0[22];
    snprintf(l0, sizeof(l0), "%.21s", st.systemName.c_str());
    drawLine(0, l0);
#ifdef HALMET_RESTART_COUNTER_ENABLED
    uint32_t total = 0;
    const char *reason = "?";
    halmetRestartGetInfo(total, reason);
    char l1[22];
    snprintf(l1, sizeof(l1), "rst %lu  %s", (unsigned long)total, reason);
    drawLine(8, l1);
#endif
    drawLine(16, "short=next screen");
    g_display->display();
}

static void render(GwApi *api) {
    if (!g_ready || !g_display) return;

    // full-screen pairing PIN takes precedence over everything
    if (g_pinActive) {
        if ((long)(millis() - g_pinUntil) >= 0) {
            g_pinActive = false;   // expired (pairing abandoned / timed out)
        } else {
            renderPairingPin((uint32_t)g_pin);
            return;
        }
    }

    // transient message overlay takes precedence over the status summary
    if (g_message[0] && (long)(millis() - g_messageUntil) < 0) {
        g_display->clearDisplay();
        g_display->setTextSize(1);
        g_display->setTextColor(SSD1306_WHITE);
        g_display->setCursor(0, 0);
        g_display->println(F("HALMET"));
        g_display->println(g_message);
        g_display->display();
        return;
    }

    // normal mode: the button-selected status screen. (The old WiFi-era
    // summary printed five 8px lines on a 32px panel and wrapped; the
    // screens below are exactly four lines.)
    switch (g_screen) {
        case SCREEN_POWER:
            renderPower();
            break;
        case SCREEN_SETTINGS:
            renderSettings(api);
            break;
        case SCREEN_ABOUT:
            renderAbout(api);
            break;
        case SCREEN_GATEWAY:
        default:
            renderGateway(api);
            break;
    }

    // "Reboot needed" corner indicator (set when a menu toggle cannot
    // apply live - e.g. enabling a tank that was off at boot).
    if (g_rebootNeeded) {
        g_display->fillRect(OLED_WIDTH - 6, 0, 6, 6, SSD1306_WHITE);
        g_display->display();
    }
}

//-----------------------------------------------------------------------------
// Fast-lane UI task: button polling + render on change / data tick
//-----------------------------------------------------------------------------

static void oledUiTask(GwApi *api) {
    if (!g_ready) return;
    g_uiApi = api;
    uiButtonPoll();
    uiButtonLongCheck();
    unsigned long now = millis();
    // After a toggle the config write is async (via the message queue) -
    // re-render throttled for a short window so the new value shows up
    // promptly instead of waiting for the next 2s data tick.
    bool postToggle = g_toggleAtMs != 0 && now - g_toggleAtMs < 1500 &&
                      now - g_lastRenderMs >= 100;
    if (g_uiDirty || now - g_lastRenderMs >= UI_DATA_TICK_MS || postToggle) {
        g_uiDirty = false;
        g_lastRenderMs = now;
        render(api);
    }
}

//-----------------------------------------------------------------------------
// Microtask + init
//-----------------------------------------------------------------------------

static void oledTask(GwApi *api) {
    if (!g_ready) return;
    render(api);
}

static bool oledInitMicrotask(GwApi *api) {
    g_logger = api->getLogger();
    g_logger->logDebug(GwLog::LOG, "OLED: init (%dx%d @ 0x%02X, bus %d)",
                       OLED_WIDTH, OLED_HEIGHT, OLED_I2C_ADDR, OLED_BUS_ID);

    TwoWire *bus = getHalmetI2cBus(OLED_BUS_ID);
    if (!bus) {
        g_logger->logDebug(GwLog::ERROR,
            "OLED: I2C bus %d unavailable - display disabled", OLED_BUS_ID);
        return false;
    }

    // periphBegin = false: Wire is already brought up by GwIicTask with the
    // correct pins; don't let Adafruit_SSD1306 re-init it.
    g_display = new Adafruit_SSD1306(OLED_WIDTH, OLED_HEIGHT, bus, -1);
    if (!g_display->begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR,
                          /*reset=*/true, /*periphBegin=*/false)) {
        g_logger->logDebug(GwLog::ERROR,
            "OLED: SSD1306 not found at 0x%02X - display disabled",
            OLED_I2C_ADDR);
        delete g_display;
        g_display = nullptr;
        return false;
    }

    g_ready = true;
    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    g_display->setCursor(0, 0);
    g_display->println(F("ESP32-NMEA2000"));
    g_display->println(F("starting..."));
    g_display->display();

    g_logger->logDebug(GwLog::LOG, "OLED: ready");

#ifdef GWBUTTON_PIN
    // Ensure the button pin has a defined level before the first poll -
    // mirrors what the core button task does (idempotent, same mode).
    pinMode(GWBUTTON_PIN, BTN_ACTIVE_LEVEL == 0 ? INPUT_PULLUP : INPUT_PULLDOWN);
#endif
    // Interactive UI on the fast lane: ~25ms button polling, render on
    // change + a 2s data tick. Everything stays on the halmet task, so
    // I2C access remains single-threaded.
    halmetRegisterFastTask("oledUi", oledUiTask, UI_FAST_TICK_MS);

    return true;
}

void halmetOledInit(GwApi *api) {
    halmetRegisterMicroTask("oledDisplay", oledTask, oledInitMicrotask);
}

#endif  // OLED_ENABLED
#endif  // BOARD_HALMET
