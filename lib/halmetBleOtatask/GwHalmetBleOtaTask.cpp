/**
 * HALMET BLE OTA Task
 *
 * Firmware update over BLE. Patterned after h2zero/NimBLEOta, but adapted to
 * the halmet single-server architecture: it attaches to the NimBLE server
 * owned by halmetBleApitask and adds its two characteristics to the (already
 * advertised) API service - no separate service, so no advertisement space or
 * optionalServices grant is needed (some Web Bluetooth platforms only expose
 * advertised services reliably):
 *
 *   API service f1b7c6d0-...c801 (advertised, owned by halmetBleApitask)
 *     CTRL   f1b7c6d3-...  write + notify, JSON control commands:
 *                          {"cmd":"otaBegin","size":N,"_hash":"..."}
 *                          {"cmd":"otaStatus"}
 *                          {"cmd":"otaEnd","imgHash":"<sha256 hex>"}
 *                          {"cmd":"otaAbort"}
 *     DATA   f1b7c6d4-...  raw firmware chunks (max 512 bytes), write and
 *                          write-without-response
 *
 * Upload flow:
 *   1. Client checks the current version via the regular status API and the
 *      available version from its own source (e.g. a static web host).
 *   2. otaBegin (admin _hash auth) -> Arduino Update.begin() on the free OTA
 *      partition - the same code path the HTTP Update tab uses. A SHA-256
 *      context is started to accumulate the received-image hash.
 *   3. Raw DATA chunks. Fast mode (clients that see the bleOtaFast
 *      capability): write-without-response bursts paced by otaStatus polls -
 *      the CTRL write serialises against queued DATA writes on the board, so
 *      each poll is an accurate checkpoint. Slow mode: write-with-response,
 *      where the ATT ack is the flow control.
 *   4. otaEnd -> if the client supplied imgHash, the accumulated SHA-256 must
 *      match before the boot partition is switched (a dropped chunk can never
 *      brick the device); Update.end() then verifies the image. On success
 *      the board reboots into the new image after an 800 ms delay so the
 *      response can flush.
 *
 * All OTA state is only touched from NimBLE host-task callbacks, so no extra
 * locking is needed.
 */

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwApi.h"
#include "GwLog.h"
#include "GwHalmetBleApiTask.h"
#include "GwHalmetTask.h"
#ifdef NAVLINK_BLE_ENABLED
#include "GwHalmetNavlinkBLEtask.h"
#endif
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_system.h>
#include "mbedtls/sha256.h"

#define BLE_OTA_CTRL_UUID    "f1b7c6d3-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_OTA_DATA_UUID    "f1b7c6d4-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_OTA_CTRL_LEN     256
#define BLE_OTA_DATA_LEN     512
#define BLE_OTA_MAX_SIZE     (2 * 1024 * 1024)   // sanity bound on declared size

// NOTE: never store the GwApi* passed to an init function - GwUserCode
// deletes the TaskApi wrapper right after the init function returns
// (userTaskStart: "delete task->api"). Store the persistent globals
// instead (config/logger live for the whole uptime), the same way
// halmetADCtask/halmetBme280task resolve them during init.
static GwConfigHandler *g_config = nullptr;
static GwLog *g_logger = nullptr;
static NimBLECharacteristic *g_ctrlChar = nullptr;
static NimBLECharacteristic *g_dataChar = nullptr;

static volatile bool g_otaActive = false;
static volatile size_t g_otaWritten = 0;
static volatile size_t g_otaTotal = 0;
static volatile bool g_otaError = false;
static char g_otaErrorMsg[96] = "";
// received-image hash accumulator for the otaEnd boot-switch gate
static mbedtls_sha256_context g_shaCtx;
static bool g_shaActive = false;

static void noteError(const char *msg) {
    snprintf(g_otaErrorMsg, sizeof(g_otaErrorMsg), "%s", msg);
    g_otaError = true;
}

static void sendCtrl(JsonDocument &doc) {
    if (!g_ctrlChar) return;
    String payload;
    serializeJson(doc, payload);
    g_ctrlChar->setValue((uint8_t *)payload.c_str(), payload.length());
    g_ctrlChar->notify();
}

static void respondOk(const char *cmd) {
    JsonDocument doc;
    doc["ok"] = true;
    doc["cmd"] = cmd;
    sendCtrl(doc);
}

static void respondError(const char *cmd, const char *err) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["cmd"] = cmd;
    doc["error"] = err;
    sendCtrl(doc);
}

static bool checkAuth(const JsonDocument &req) {
    if (!g_config) return false;
    String hash;
    if (req["_hash"].is<const char *>()) hash = req["_hash"].as<const char *>();
    else if (req["hash"].is<const char *>()) hash = req["hash"].as<const char *>();
    return g_config->checkPass(hash);
}

static void handleBegin(const JsonDocument &req) {
    if (!checkAuth(req)) {
        respondError("otaBegin", "auth-failed");
        return;
    }
    size_t size = req["size"] | (size_t)0;
    if (size == 0 || size > BLE_OTA_MAX_SIZE) {
        respondError("otaBegin", "bad-size");
        return;
    }
    // a stale session (e.g. client vanished mid-upload) must not block a retry
    if (g_otaActive) {
        Update.abort();
        g_otaActive = false;
    }
    g_otaWritten = 0;
    g_otaTotal = size;
    g_otaError = false;
    g_otaErrorMsg[0] = 0;
#ifdef NAVLINK_BLE_ENABLED
    // Pause NAVLink N2K streaming while OTA is active to reduce NimBLE/CPU
    // pressure (avoids rx-pool overflow during fast WNR bursts).
    halmetNavlinkBleSetOtaActive(true);
#endif
    if (!Update.begin(size)) {
        noteError(Update.errorString());
        Update.abort();
#ifdef NAVLINK_BLE_ENABLED
        halmetNavlinkBleSetOtaActive(false);
#endif
        respondError("otaBegin", g_otaErrorMsg);
        return;
    }
    g_otaActive = true;
    // start accumulating the received-image hash for the otaEnd gate
    mbedtls_sha256_starts_ret(&g_shaCtx, 0);
    g_shaActive = true;
    respondOk("otaBegin");
}

static void handleStatusCmd() {
    JsonDocument doc;
    doc["ok"] = true;
    doc["cmd"] = "otaStatus";
    doc["active"] = g_otaActive;
    doc["written"] = (unsigned long)g_otaWritten;
    doc["total"] = (unsigned long)g_otaTotal;
    if (g_otaError) doc["error"] = g_otaErrorMsg;
    sendCtrl(doc);
}

static void restartTimerCb(TimerHandle_t timer) {
    (void)timer;
    esp_restart();
}

static void scheduleRestart() {
    static TimerHandle_t s_timer = nullptr;
    if (s_timer) {
        xTimerDelete(s_timer, 0);
        s_timer = nullptr;
    }
    s_timer = xTimerCreate("halmetOtaRestart", pdMS_TO_TICKS(800), pdFALSE,
                           NULL, restartTimerCb);
    if (s_timer) {
        xTimerStart(s_timer, 0);
    }
    else {
        esp_restart();   // fallback: no timer available
    }
}

static void handleEnd(const JsonDocument &req) {
    if (!g_otaActive) {
        respondError("otaEnd", "not-active");
        return;
    }
    if (g_otaError) {
        Update.abort();
        g_otaActive = false;
#ifdef NAVLINK_BLE_ENABLED
        halmetNavlinkBleSetOtaActive(false);
#endif
        respondError("otaEnd", g_otaErrorMsg);
        return;
    }
    if (g_otaWritten != g_otaTotal) {
        Update.abort();
        g_otaActive = false;
#ifdef NAVLINK_BLE_ENABLED
        halmetNavlinkBleSetOtaActive(false);
#endif
        respondError("otaEnd", "size-mismatch");
        return;
    }
    // fast-mode gate: only switch the boot partition when the board's
    // accumulated hash matches the client's - a dropped chunk shows up as a
    // mismatch, the upload is aborted and the old image keeps running
    if (req["imgHash"].is<const char *>()) {
        if (!g_shaActive) {
            respondError("otaEnd", "hash-unavailable");
            return;
        }
        unsigned char digest[32];
        char hex[65];
        mbedtls_sha256_finish_ret(&g_shaCtx, digest);
        for (int i = 0; i < 32; i++) {
            snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        }
        hex[64] = 0;
        if (strcasecmp(hex, req["imgHash"].as<const char *>()) != 0) {
            Update.abort();
            g_otaActive = false;
            g_shaActive = false;
#ifdef NAVLINK_BLE_ENABLED
            halmetNavlinkBleSetOtaActive(false);
#endif
            respondError("otaEnd", "hash-mismatch");
            return;
        }
        g_shaActive = false;
    }
    if (!Update.end()) {
        String err = Update.errorString();
        g_otaActive = false;
#ifdef NAVLINK_BLE_ENABLED
        halmetNavlinkBleSetOtaActive(false);
#endif
        respondError("otaEnd", err.c_str());
        return;
    }
    // image verified and boot partition switched - reboot into the new image.
    // Delay the restart so the otaEnd response (notify + ATT ack) has time to
    // reach the client before the radio goes down. The delay must NOT happen
    // inside onWrite (blocking the NimBLE host task would stall the very
    // notification we want to flush), hence the one-shot timer.
    g_otaActive = false;
    respondOk("otaEnd");
    scheduleRestart();
}

class OtaCtrlCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &connInfo) override {
        (void)c;
        (void)connInfo;
        std::string value = c->getValue();
        if (value.empty()) return;
        JsonDocument req;
        if (deserializeJson(req, value.c_str()) != DeserializationError::Ok) {
            respondError("", "invalid-json");
            return;
        }
        const char *cmd = req["cmd"] | "";
        if (strcmp(cmd, "otaBegin") == 0) {
            handleBegin(req);
        }
        else if (strcmp(cmd, "otaStatus") == 0) {
            handleStatusCmd();
        }
        else if (strcmp(cmd, "otaEnd") == 0) {
            handleEnd(req);
        }
        else if (strcmp(cmd, "otaAbort") == 0) {
            if (g_otaActive) {
                Update.abort();
                g_otaActive = false;
            }
#ifdef NAVLINK_BLE_ENABLED
            halmetNavlinkBleSetOtaActive(false);
#endif
            respondOk("otaAbort");
        }
        else {
            respondError(cmd, "unknown-command");
        }
    }
};

class OtaDataCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &connInfo) override {
        (void)c;
        (void)connInfo;
        if (!g_otaActive || g_otaError) return;   // drop outside/after a failed session
        std::string value = c->getValue();
        size_t len = value.length();
        if (len == 0) return;
        if (g_otaWritten + len > g_otaTotal) {
            noteError("client exceeded declared size");
            return;
        }
        size_t written = Update.write((uint8_t *)value.data(), len);
        if (written != len) {
            // keep the session active so otaEnd can report the error cleanly
            noteError("flash write failed");
            Update.abort();
            return;
        }
        g_otaWritten += len;
        if (g_shaActive) {
            mbedtls_sha256_update_ret(&g_shaCtx,
                (const unsigned char *)value.data(), len);
        }
    }
};

static bool initializeOtaService() {
    // characteristics live under the advertised API service (no separate
    // service -> no adv-space or optionalServices dependency)
    NimBLEService *apiService = halmetBleApiGetService();
    if (!apiService) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: API service not available - attach failed");
        return false;
    }
    g_ctrlChar = apiService->createCharacteristic(
        BLE_OTA_CTRL_UUID,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY,
        BLE_OTA_CTRL_LEN);
    if (!g_ctrlChar) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: createCharacteristic (ctrl) failed");
        return false;
    }
    g_ctrlChar->setCallbacks(new OtaCtrlCallbacks());

    g_dataChar = apiService->createCharacteristic(
        BLE_OTA_DATA_UUID,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR,
        BLE_OTA_DATA_LEN);
    if (!g_dataChar) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: createCharacteristic (data) failed");
        return false;
    }
    g_dataChar->setCallbacks(new OtaDataCallbacks());

    // The API service was already registered with the NimBLE stack when the
    // BLE API task started advertising (init order 205 < 207). Characteristics
    // created afterwards exist only in the service object and stay invisible
    // to GATT discovery until the server is (re)started - which otherwise only
    // happens on the first client disconnect (onDisconnect -> startAdvertising
    // -> NimBLEServer::start() honours the setServiceChanged() flag set by
    // createCharacteristic). Force that re-registration now, while no client
    // is connected during init, so the OTA characteristics are discoverable
    // immediately after boot instead of only appearing after a first
    // connect/disconnect cycle (which made BLE OTA look randomly broken).
    NimBLEServer *srv = apiService->getServer();
    if (srv && !srv->start()) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: GATT re-registration failed");
    }
    return true;
}

void halmetBleOtaInit(GwApi *api) {
    // resolve persistent pointers while the init-time TaskApi wrapper is
    // still alive - it is deleted as soon as this function returns
    g_config = api->getConfig();
    g_logger = api->getLogger();
    if (!initializeOtaService()) return;
    api->addCapability("bleOta", "true");
    // DATA accepts write-without-response: clients may use the fast
    // burst+poll streaming mode (paced by otaStatus, gated by the imgHash)
    api->addCapability("bleOtaFast", "true");
    g_logger->logDebug(GwLog::LOG, "BLE OTA: characteristics attached (CTRL+DATA on API service %s)", BLE_OTA_CTRL_UUID);
}

#endif
#endif