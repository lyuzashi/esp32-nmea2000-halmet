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

static void render(GwApi *api) {
    if (!g_ready || !g_display) return;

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

    GwApi::Status st;
    api->getStatus(st);

    const uint32_t heapKb = ESP.getFreeHeap() / 1024;
    char uptimeBuf[16];
    formatUptime(millis() / 1000UL, uptimeBuf, sizeof(uptimeBuf));

    g_display->clearDisplay();
    g_display->setTextSize(1);
    g_display->setTextColor(SSD1306_WHITE);
    g_display->setCursor(0, 0);

    // Line 1: title
    g_display->println(F("ESP32-NMEA2000"));

    // Line 2: WiFi state
    if (st.wifiClientConnected) {
        g_display->print(F("STA "));
        g_display->println(st.wifiClientIp);
    } else if (st.wifiApOn) {
        g_display->print(F("AP  "));
        g_display->println(st.wifiApIp);
    } else {
        g_display->println(F("WiFi: down"));
    }

    // Line 3: SSID (truncated) or AP SSID
    if (st.wifiClientConnected && st.wifiClientSSID.length() > 0) {
        g_display->print(F("SSID "));
        g_display->println(st.wifiClientSSID);
    } else if (st.wifiApOn && st.systemName.length() > 0) {
        g_display->print(F("SSID "));
        g_display->println(st.systemName);
    } else {
        g_display->println();
    }

    // Line 4: heap
    g_display->print(F("Heap "));
    g_display->print(heapKb);
    g_display->println(F(" KB"));

    // Line 5: uptime
    g_display->print(F("Up   "));
    g_display->println(uptimeBuf);

    g_display->display();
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
    return true;
}

void halmetOledInit(GwApi *api) {
    halmetRegisterMicroTask("oledDisplay", oledTask, oledInitMicrotask);
}

#endif  // OLED_ENABLED
#endif  // BOARD_HALMET
