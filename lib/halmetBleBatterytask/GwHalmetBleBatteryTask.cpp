#include "GwHalmetBleBatteryTask.h"

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwLog.h"
#include "N2kMessages.h"
#include <NimBLEDevice.h>
#include <Arduino.h>
#include <mbedtls/aes.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string>

// ---------------------------------------------------------------------------
// BM2 battery monitor -> N2K bus.
//
// Device: the white-label 12/24V BLE monitor sold as Leagend/Konnwei "BM2"
// (app "Battery Monitor", com.dc.battery.monitor2). Protocol from the public
// reverse engineering (KrystianD/bm2-battery-monitor, andystewart999/
// ha_bm2monitor):
//
//  * Enhanced (v9+) firmware broadcasts each reading in a manufacturer-data
//    block: [2-byte rotating id][14-byte AES-128-CBC body]. The whole 16-byte
//    block (id included) decrypts with the app's embedded key and a zero IV
//    (a zero-IV CBC single block == plain AES-128 ECB decrypt):
//        plaintext[6..7] big-endian = voltage * 100
//        plaintext[8]               = state of charge %
//    Validity is checked by range (6..20 V, 0..100 %), which also rejects
//    the rotating-id token blocks that do not carry telemetry.
//  * Legacy firmware only carries the percentage in an Apple iBeacon-shaped
//    record (0x004C, prefix 0215655f83caae16a10a702e31f30d58dd82). Ignored:
//    the enhanced blocks are present on the tested unit and carry voltage.
//
// We never connect: decoding is passive (observer role only), so the BM2
// stays free for the phone app. Published, throttled:
//   PGN 127508 Battery Status      (voltage; the BM2 has no current sensor)
//   PGN 127506 DC Detailed Status  (state of charge)
// on instance BM2_BATTERY_INSTANCE (the VE.Direct MPPTs use 1..3).
// ---------------------------------------------------------------------------

#define BM2_TARGET_NAME          "Battery"           // advert name substring
#define BM2_TARGET_SVC           "fff0"              // advertised service UUID substring
#define BM2_TARGET_MAC           "3c:ab:72:de:11:71" // exact-MAC alternative match
#define BM2_BATTERY_INSTANCE     4                   // N2K DC instance (VE.Direct: 1-3)
#define BM2_PUBLISH_INTERVAL_MS  10000               // throttle between publishes
#define BM2_STALE_LOG_MS         600000              // log once when silent this long

// AES-128 key embedded in the BM2 app: "leagend" + FF FE + "1882466".
// Zero IV (see ha_bm2monitor/bmx_ble.py BM2_AES_KEY).
static const uint8_t BM2_AES_KEY[16] = {
    108, 101, 97, 103, 101, 110, 100, 255,
    254, 49, 56, 56, 50, 52, 54, 54
};

static GwLog *g_logger = nullptr;
static NimBLEScan *g_scan = nullptr;
static mbedtls_aes_context g_aes;
static volatile bool g_aesReady = false;

// Latest decoded reading (written in the NimBLE scan callback context,
// consumed by the publish loop; scalars are atomic on Xtensa - float, not
// double, for the voltage).
static volatile bool g_fresh = false;
static volatile float g_voltage = 0;
static volatile uint8_t g_percentage = 0;
static volatile int8_t g_rssi = 0;
static volatile uint32_t g_lastAdvMs = 0;

static uint32_t g_lastPublishMs = 0;
static bool g_staleLogged = false;

//===========================================================================
// scan callback: match the BM2, decode its enhanced telemetry blocks
//===========================================================================
class Bm2ScanCb : public NimBLEScanCallbacks {
public:
    void onResult(const NimBLEAdvertisedDevice *adv) override {
        if (!adv || !g_aesReady) return;

        std::string addr = adv->getAddress().toString();
        std::string name = adv->getName();

        bool isTarget = (addr == BM2_TARGET_MAC);
        if (!isTarget && !name.empty() &&
            name.find(BM2_TARGET_NAME) != std::string::npos) {
            isTarget = true;
        }
        if (!isTarget && adv->haveServiceUUID()) {
            for (uint8_t i = 0; i < adv->getServiceUUIDCount(); i++) {
                std::string u = adv->getServiceUUID(i).toString();
                for (size_t c = 0; c < u.size(); c++) {
                    u[c] = (char)tolower((unsigned char)u[c]);
                }
                if (u.find(BM2_TARGET_SVC) != std::string::npos) {
                    isTarget = true;
                    break;
                }
            }
        }
        if (!isTarget) return;

        // Enhanced telemetry: a 16-byte manufacturer block (2-byte rotating
        // id + 14-byte AES body). Decrypt and range-check the plaintext.
        for (uint8_t i = 0; i < adv->getManufacturerDataCount(); i++) {
            std::string md = adv->getManufacturerData(i);
            if (md.size() != 16) continue;
            uint8_t out[16];
            if (mbedtls_aes_crypt_ecb(&g_aes, MBEDTLS_AES_DECRYPT,
                                      (const uint8_t *)md.data(), out) != 0) {
                continue;
            }
            double volts = (((unsigned)out[6] << 8) | out[7]) / 100.0;
            unsigned pct = out[8];
            if (volts < 6.0 || volts > 20.0 || pct > 100) continue;

            g_voltage = (float)volts;
            g_percentage = (uint8_t)pct;
            g_rssi = adv->getRSSI();
            g_lastAdvMs = millis();
            g_fresh = true;
            g_staleLogged = false;
            return; // one reading per advert is enough
        }
    }
};

//===========================================================================
// task: start the scan, publish readings throttled
//===========================================================================
static void bm2BatteryTask(GwApi *api) {
    mbedtls_aes_init(&g_aes);
    if (mbedtls_aes_setkey_dec(&g_aes, BM2_AES_KEY, 128) != 0) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BM2: AES setkey failed");
        vTaskDelete(NULL);
        return;
    }
    g_aesReady = true;

    g_scan = NimBLEDevice::getScan();
    if (!g_scan) {
        if (g_logger) {
            g_logger->logDebug(GwLog::ERROR, "BM2: getScan() failed - observer role disabled?");
        }
        vTaskDelete(NULL);
        return;
    }
    g_scan->setActiveScan(true);
    g_scan->setScanCallbacks(new Bm2ScanCb(), true /* duplicates */);
    // Callback-only mode. The library default (m_maxResults=0xFF) keeps every
    // newly seen device in m_deviceVec forever (~150 B each) and RPA rotation
    // mints new addresses constantly - that leaked ~0.5 kB/min of heap. With
    // 0, each device is erased as soon as its callbacks have fired.
    g_scan->setMaxResults(0);
    g_scan->start(0, true /* continue */);
    if (g_logger) {
        g_logger->logDebug(GwLog::LOG, "BM2: scanning (name~'%s' svc=%s mac=%s), instance=%d",
                        BM2_TARGET_NAME, BM2_TARGET_SVC, BM2_TARGET_MAC,
                        BM2_BATTERY_INSTANCE);
    }

    for (;;) {
        if (g_fresh && (g_lastPublishMs == 0 ||
                millis() - g_lastPublishMs >= BM2_PUBLISH_INTERVAL_MS)) {
            g_fresh = false;
            float v = g_voltage;
            uint8_t pct = g_percentage;
            int8_t rssi = g_rssi;
            g_lastPublishMs = millis();

            tN2kMsg batMsg;
            SetN2kDCBatStatus(batMsg, BM2_BATTERY_INSTANCE, (double)v, N2kDoubleNA);
            api->sendN2kMessage(batMsg);

            tN2kMsg dcMsg;
            SetN2kDCStatus(dcMsg, 0xff, BM2_BATTERY_INSTANCE,
                           tN2kDCType::N2kDCt_Battery, pct,
                           N2kUInt8NA, N2kDoubleNA, N2kDoubleNA);
            api->sendN2kMessage(dcMsg);

            if (g_logger) {
                g_logger->logDebug(GwLog::LOG, "BM2: %.2fV %u%% rssi=%d -> PGN 127508+127506",
                                (double)v, (unsigned)pct, (int)rssi);
            }
        } else if (!g_staleLogged && g_lastAdvMs != 0 &&
                   millis() - g_lastAdvMs > BM2_STALE_LOG_MS) {
            g_staleLogged = true;
            if (g_logger) {
                g_logger->logDebug(GwLog::LOG, "BM2: no readings for %lu s",
                                (unsigned long)((millis() - g_lastAdvMs) / 1000));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void halmetBleBatteryInit(GwApi *api) {
    g_logger = api->getLogger();
    if (!api->addUserTask(bm2BatteryTask, "halmetBleBatt", 8192)) {
        if (g_logger) {
            g_logger->logDebug(GwLog::ERROR, "BM2: failed to create task");
        }
    }
}

#endif
#endif