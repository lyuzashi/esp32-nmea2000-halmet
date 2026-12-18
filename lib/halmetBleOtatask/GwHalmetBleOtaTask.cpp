/**
 * HALMET BLE OTA Task
 *
 * Firmware update over BLE. Patterned after h2zero/NimBLEOta, but adapted to
 * the halmet single-server architecture: it attaches to the NimBLE server
 * owned by halmetBleApitask and adds one dedicated OTA service:
 *
 *   Service  f1b7c6d2-4e77-4d32-9a5d-6de7a1b4c801  (intentionally NOT added to
 *            the advertisement - the 31-byte adv payload is already full with
 *            the API + NAVLink services. Clients discover it after connect via
 *            Web Bluetooth optionalServices.)
 *     CTRL   f1b7c6d3-...  write + notify, JSON control commands:
 *                          {"cmd":"otaBegin","size":N,"_hash":"..."}
 *                          {"cmd":"otaStatus"}
 *                          {"cmd":"otaEnd"}
 *                          {"cmd":"otaAbort"}
 *     DATA   f1b7c6d4-...  write-only, raw firmware chunks (max 512 bytes)
 *
 * Upload flow:
 *   1. Client checks the current version via the regular status API and the
 *      available version from its own source (e.g. a static web host).
 *   2. otaBegin (admin _hash auth) -> Arduino Update.begin() on the free OTA
 *      partition - the same code path the HTTP Update tab uses.
 *   3. Raw DATA chunks. The client uses write-with-response, so the ATT-level
 *      acknowledgement is the flow control; no app-level pacing is needed.
 *   4. otaStatus can be polled for progress / error reporting.
 *   5. otaEnd -> Update.end() verifies the image before the boot partition is
 *      switched, so a corrupted or truncated upload can never brick the
 *      device. On success the board reboots into the new image.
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
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_system.h>

#define BLE_OTA_SERVICE_UUID "f1b7c6d2-4e77-4d32-9a5d-6de7a1b4c801"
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
    if (!Update.begin(size)) {
        noteError(Update.errorString());
        Update.abort();
        respondError("otaBegin", g_otaErrorMsg);
        return;
    }
    g_otaActive = true;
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

static void handleEnd() {
    if (!g_otaActive) {
        respondError("otaEnd", "not-active");
        return;
    }
    if (g_otaError) {
        Update.abort();
        g_otaActive = false;
        respondError("otaEnd", g_otaErrorMsg);
        return;
    }
    if (g_otaWritten != g_otaTotal) {
        Update.abort();
        g_otaActive = false;
        respondError("otaEnd", "size-mismatch");
        return;
    }
    if (!Update.end()) {
        String err = Update.errorString();
        g_otaActive = false;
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
            handleEnd();
        }
        else if (strcmp(cmd, "otaAbort") == 0) {
            if (g_otaActive) {
                Update.abort();
                g_otaActive = false;
            }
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
    }
};

static bool initializeOtaService() {
    NimBLEServer *server = halmetBleApiGetServer();
    if (!server) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: API server not available - attach failed");
        return false;
    }
    NimBLEService *service = server->createService(BLE_OTA_SERVICE_UUID);
    if (!service) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: createService failed");
        return false;
    }
    g_ctrlChar = service->createCharacteristic(
        BLE_OTA_CTRL_UUID,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY,
        BLE_OTA_CTRL_LEN);
    if (!g_ctrlChar) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: createCharacteristic (ctrl) failed");
        return false;
    }
    g_ctrlChar->setCallbacks(new OtaCtrlCallbacks());

    g_dataChar = service->createCharacteristic(
        BLE_OTA_DATA_UUID,
        NIMBLE_PROPERTY::WRITE,
        BLE_OTA_DATA_LEN);
    if (!g_dataChar) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "BLE OTA: createCharacteristic (data) failed");
        return false;
    }
    g_dataChar->setCallbacks(new OtaDataCallbacks());
    return true;
}

void halmetBleOtaInit(GwApi *api) {
    // resolve persistent pointers while the init-time TaskApi wrapper is
    // still alive - it is deleted as soon as this function returns
    g_config = api->getConfig();
    g_logger = api->getLogger();
    if (!initializeOtaService()) return;
    api->addCapability("bleOta", "true");
    g_logger->logDebug(GwLog::LOG, "BLE OTA: service attached (CTRL+DATA on %s)", BLE_OTA_SERVICE_UUID);
}

#endif
#endif