#include "GwHalmetBleApiTask.h"

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwLog.h"
#ifdef OLED_ENABLED
#include "GwHalmetOLEDTask.h"
#endif
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <vector>
#include <NMEA2000.h>

#define BLE_API_SERVICE_UUID "f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_API_CHAR_UUID    "f1b7c6d1-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_API_DEVICE_NAME  "HALMET-API"
#define BLE_API_MAX_REQUEST_SIZE 4096

static GwApi *g_api = nullptr;
static GwLog *g_logger = nullptr;
static NimBLEServer *g_server = nullptr;
static NimBLECharacteristic *g_characteristic = nullptr;
static GwRequestMessage *g_pendingMessage = nullptr;
static String g_pendingCommand;
static String g_pendingId;
static bool g_pendingPing = false;
static String g_pendingError;
static std::vector<uint8_t> g_rxBuffer;
static std::vector<uint8_t> g_txBuffer;
static size_t g_txOffset = 0;
static unsigned long g_lastTxMs = 0;
static bool g_rxReady = false;
static bool g_rxInvalid = false;
static SemaphoreHandle_t g_rxMutex = nullptr;
static TaskHandle_t g_bleTaskHandle = nullptr;
static std::vector<HalmetBleConnListener> g_connListeners;
// Option A: the connection the current API response is routed back to. Set in
// onWrite from the request's conn handle; the TX path indicates only to it
// (chunked to its MTU) instead of broadcasting to every subscriber.
static uint16_t g_pendingConn = 0;

static void queueJson(const JsonDocument &document) {
    String payload;
    serializeJson(document, payload);
    size_t payloadLen = payload.length();
    if (payloadLen > 65532) payloadLen = 65532;

    g_txBuffer.clear();
    g_txBuffer.reserve(payloadLen + 3);
    g_txBuffer.push_back(0);
    g_txBuffer.push_back((uint8_t)(payloadLen & 0xff));
    g_txBuffer.push_back((uint8_t)((payloadLen >> 8) & 0xff));
    g_txBuffer.insert(g_txBuffer.end(),
                      (const uint8_t*)payload.c_str(),
                      (const uint8_t*)payload.c_str() + payloadLen);
    g_txOffset = 0;
}

static void queueError(const char *command, const char *error,
                       const String &id) {
    JsonDocument response;
    response["ok"] = false;
    response["cmd"] = command;
    response["error"] = error;
    if (!id.isEmpty()) response["id"] = id;
    queueJson(response);
}

static void stageRequest(const JsonDocument &request,
                         const char *command,
                         GwRequestMessage *message) {
    g_pendingCommand = command;
    g_pendingId = request["id"].is<const char *>()
        ? request["id"].as<const char *>()
        : "";

    if (!message) {
        g_pendingError = "unknown-command";
        g_pendingMessage = nullptr;
        return;
    }

    GwRequestQueue::MessageSendStatus result =
        g_api->getQueue()->sendAndForget(message);
    if (result != GwRequestQueue::MSG_OK) {
        g_pendingError = "queue-full";
        g_pendingMessage = nullptr;
        message->unref();
        return;
    }

    g_pendingMessage = message;
}

//-----------------------------------------------------------------------------
// tankCal: halmet-custom command for the tank calibration UI (web).
//   read (default): {cmd:"tankCal"}                  -> live raw + status
//   load:           {cmd:"tankCal", action:"load"}   -> calibration points
//   save:           {cmd:"tankCal", action:"save",
//                   tank:1|2, points:"v,l;v,l;..."}  -> persist to NVS (live)
// The 1 s UI poll uses 'read' (small payload - points deliberately
// excluded); 'load' runs once per tab open and on explicit reload.
// Handled here (not in the core request factory) with the ADC task's
// accessors and answered synchronously via queueJson - like ping. Safe
// because the web transport serialises requests/responses per client, so
// a new response is only ever queued once the previous TX has drained.
//-----------------------------------------------------------------------------
// ADC task accessors (forward-declared; ADC_TANK_ENABLED is a base flag)
float halmetADCTankRaw(int tankNum);
bool halmetADCTankRegistered(int tankNum);
bool halmetADCTankCalSave(int tankNum, const char *points);
void halmetADCTankCalGet(int tankNum, char *buf, size_t len);

static void handleTankCal(const JsonDocument &request) {
    const char *id = request["id"].is<const char *>()
        ? request["id"].as<const char *>() : "";
    const char *action = request["action"] | "read";

    JsonDocument response;
    response["ok"] = true;
    response["cmd"] = "tankCal";
    if (id && id[0]) response["id"] = id;

    if (strcmp(action, "save") == 0) {
        int tank = request["tank"] | 0;
        const char *points = request["points"] | "";
        bool ok = halmetADCTankCalSave(tank, points);
        response["ok"] = ok;
        if (!ok) response["error"] = "tankCal-save-failed";
    } else if (strcmp(action, "load") == 0) {
        // Calibration points only - fetched once per tab open, not per poll
        JsonObject data = response.createNestedObject("data");
        JsonArray tanks = data.createNestedArray("tanks");
        for (int t = 1; t <= 2; t++) {
            JsonObject tk = tanks.createNestedObject();
            tk["id"] = t;
            char pts[256];
            halmetADCTankCalGet(t, pts, sizeof(pts));
            tk["points"] = pts;
        }
    } else {
        // 'read' (default): live raw + status - the 1 s poll path. Points
        // are NOT included (the 'load' action carries them) so the
        // per-poll payload stays small.
        JsonObject data = response.createNestedObject("data");
        JsonArray tanks = data.createNestedArray("tanks");
        for (int t = 1; t <= 2; t++) {
            JsonObject tk = tanks.createNestedObject();
            tk["id"] = t;
            tk["registered"] = halmetADCTankRegistered(t);
            tk["enabled"] = g_api->getConfig()->getBool(
                String("tank") + t + "Enable", false);
            int type = g_api->getConfig()->getInt(
                String("tank") + t + "Type", 0);
            tk["type"] = type;
            tk["unit"] = (type == 1) ? "ohm" : "x0.1V";
            tk["raw"] = halmetADCTankRaw(t);
        }
    }
    queueJson(response);
}

static void handleJson(const JsonDocument &request) {
    const char *command = request["cmd"] | "";

    if (strcmp(command, "ping") == 0) {
        g_pendingPing = true;
        g_pendingId = request["id"].is<const char *>()
            ? request["id"].as<const char *>()
            : "";
        return;
    }

    if (!g_api) {
        g_pendingError = "api-not-ready";
        g_pendingCommand = command;
        g_pendingId = request["id"].is<const char *>()
            ? request["id"].as<const char *>()
            : "";
        return;
    }

    // Halmet-custom command (not in the core request factory) - answered
    // directly from the ADC task's accessors.
    if (strcmp(command, "tankCal") == 0) {
        handleTankCal(request);
        return;
    }

    String arg1;
    String arg2;
    double argValue = 0;

    // Generic passthrough: any route added to the core createApiRequest() factory
    // is automatically reachable over BLE with no firmware changes - clients send
    // the same arg1/arg2/argValue positions the HTTP handlers use.
    if (request["arg1"].is<const char *>()) {
        arg1 = request["arg1"].as<const char *>();
    }
    if (request["arg2"].is<const char *>()) {
        arg2 = request["arg2"].as<const char *>();
    }
    if (request["argValue"].is<double>() || request["argValue"].is<int>() || request["argValue"].is<float>()) {
        argValue = request["argValue"].as<double>();
    }

    // Friendly aliases for existing routes (override the generic fields).
    if (request["hash"].is<const char *>()) {
        arg1 = request["hash"].as<const char *>();
    } else if (request["_hash"].is<const char *>()) {
        arg1 = request["_hash"].as<const char *>();
    }

    if (request["mapping"].is<const char *>()) {
        arg1 = request["mapping"].as<const char *>();
    }
    if (request["time"].is<const char *>()) {
        arg1 = request["time"].as<const char *>();
    }
    if (request["value"].is<double>() || request["value"].is<int>() || request["value"].is<float>()) {
        argValue = request["value"].as<double>();
    }

    if (request["values"].is<JsonVariantConst>() && !request["values"].isNull()) {
        serializeJson(request["values"], arg2);
    }

    if (g_pendingMessage || g_pendingPing || !g_pendingError.isEmpty()) {
        g_pendingError = "request-busy";
        g_pendingCommand = command;
        g_pendingId = request["id"].is<const char *>()
            ? request["id"].as<const char *>()
            : "";
        return;
    }

    GwRequestMessage *message = g_api->createApiRequest(
        String(command), arg1, arg2, argValue);
    stageRequest(request, command, message);
}

static bool takeRequestFrame(std::vector<uint8_t> &frame, bool &invalid) {
    if (!g_rxMutex || xSemaphoreTake(g_rxMutex, portMAX_DELAY) != pdTRUE) return false;
    if (!g_rxReady) {
        xSemaphoreGive(g_rxMutex);
        return false;
    }
    frame.swap(g_rxBuffer);
    g_rxBuffer.clear();
    invalid = g_rxInvalid;
    g_rxInvalid = false;
    g_rxReady = false;
    xSemaphoreGive(g_rxMutex);
    return true;
}

class BleApiCharacteristicCallbacks : public NimBLECharacteristicCallbacks {
public:
    void onWrite(NimBLECharacteristic *characteristic,
                 NimBLEConnInfo &connInfo) override {
        NimBLEAttValue value = characteristic->getValue();
        if (value.length() == 0 || !g_rxMutex) return;
        if (xSemaphoreTake(g_rxMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
        // Remember who is writing so this request's response is routed back
        // to this connection (and chunked to its MTU).
        g_pendingConn = connInfo.getConnHandle();

        if (!g_rxReady) {
            g_rxBuffer.insert(g_rxBuffer.end(), value.begin(), value.end());
            if (g_rxBuffer.size() > BLE_API_MAX_REQUEST_SIZE + 3) {
                g_rxBuffer.clear();
                g_rxInvalid = true;
                g_rxReady = true;
            } else if (g_rxBuffer.size() >= 3) {
                size_t payloadLen = (size_t)g_rxBuffer[1]
                                  | ((size_t)g_rxBuffer[2] << 8);
                size_t totalLen = payloadLen + 3;
                if (payloadLen > BLE_API_MAX_REQUEST_SIZE || g_rxBuffer.size() > totalLen) {
                    g_rxBuffer.clear();
                    g_rxInvalid = true;
                    g_rxReady = true;
                } else if (g_rxBuffer.size() >= totalLen) {
                    g_rxReady = true;
                }
            }
        }
        bool ready = g_rxReady;
        xSemaphoreGive(g_rxMutex);
        if (ready && g_bleTaskHandle) xTaskNotifyGive(g_bleTaskHandle);
    }
};

class BleApiServerCallbacks : public NimBLEServerCallbacks {
public:
    void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override {
        if (server) {
            // Bound the supervision timeout. A client that vanishes without
            // disconnecting (phone drives off, tab crashes) would otherwise
            // hold a half-open connection: getConnectedCount() stays >0, the
            // advertising watchdog skips, and the board stops being
            // discoverable until the central's (often very long) supervision
            // timeout fires. Cap it at 6 s so recovery is bounded. Only ever
            // tighten - never loosen parameters the central already chose.
            const uint16_t kSupervisionTimeout = 600;   // 6 s, in 10ms units
            uint16_t cur = connInfo.getConnTimeout();
            if (cur == 0 || cur > kSupervisionTimeout) {
                server->updateConnParams(connInfo.getConnHandle(),
                                         24, 40,    // 30-50 ms interval
                                         0,         // no slave latency
                                         kSupervisionTimeout);
            }
        }
        int count = server ? server->getConnectedCount() : 0;
        // NimBLE halts the advert when a central connects. Resume it straight
        // away (rather than waiting for the <=5 s navlink microtask cycle) while
        // the connection pool still has room, so a second device can discover
        // the board immediately. Gated on the pool size so we do not advertise
        // when already full.
        if (server && count < MYNEWT_VAL(BLE_MAX_CONNECTIONS)) {
            NimBLEDevice::startAdvertising();
        }
        // Copy before iterating: a listener must never mutate the vector mid-loop.
        auto listeners = g_connListeners;
        for (HalmetBleConnListener fn : listeners) fn(true, count);
    }

    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &connInfo, int reason) override {
        (void)connInfo;
        (void)reason;
        if (g_rxMutex && xSemaphoreTake(g_rxMutex, 0) == pdTRUE) {
            g_rxBuffer.clear();
            g_rxReady = false;
            g_rxInvalid = false;
            xSemaphoreGive(g_rxMutex);
        }
#ifdef OLED_ENABLED
        // pairing abandoned (or completed): back to the status summary
        halmetOledHidePairingPin();
#endif
        // Restart advertising on any disconnect: with count==0 the board is
        // discoverable again; with count>0 it keeps accepting further clients.
        if (server) NimBLEDevice::startAdvertising();
        int count = server ? server->getConnectedCount() : 0;
        auto listeners = g_connListeners;
        for (HalmetBleConnListener fn : listeners) fn(false, count);
    }

    // BLE pairing PIN = the configured adminPassword, read live so a change
    // takes effect on the next pairing without a reboot. The PIN is stable -
    // it only changes when the user changes adminPassword (never random). BLE
    // passkeys are 0..999999 and adminPassword is a 6-digit numeric PIN, so it
    // parses directly. If it is absent or not 6 digits, fall back to NimBLE's
    // default (123456) rather than pairing with a broken/empty code.
    uint32_t onPassKeyDisplay() override {
        uint32_t pin = 123456;
        if (g_api) {
            GwConfigHandler *cfg = g_api->getConfig();
            if (cfg) {
                String pass = cfg->getString(cfg->adminPassword);
                pass.trim();
                bool numeric = (pass.length() == 6);
                for (unsigned i = 0; numeric && i < pass.length(); i++) {
                    if (pass[i] < '0' || pass[i] > '9') numeric = false;
                }
                if (numeric) {
                    pin = (uint32_t)pass.toInt();
                } else if (g_logger) {
                    g_logger->logDebug(GwLog::LOG,
                        "BLE pairing: adminPassword is not 6 digits; using default PIN 123456");
                }
            }
        }
#ifdef OLED_ENABLED
        // show the PIN full screen on the OLED while the central types it
        halmetOledShowPairingPin(pin, 60000);
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG, "BLE pairing: PIN shown on OLED (60 s)");
        }
#endif
        return pin;
    }

    // Numeric-comparison flow: the same value is compared on both sides.
    // Show it on the OLED, then keep the base behaviour (auto-confirm on our
    // side - the human comparison happens on the central's screen; a
    // button-driven confirm/reject flow is future work for the 1-button UI).
    void onConfirmPassKey(NimBLEConnInfo &connInfo, uint32_t pin) override {
        (void)connInfo;
#ifdef OLED_ENABLED
        halmetOledShowPairingPin(pin, 60000);
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG,
                "BLE pairing: numeric-comparison PIN shown on OLED (60 s)");
        }
#endif
        NimBLEServerCallbacks::onConfirmPassKey(connInfo, pin);
    }

    void onAuthenticationComplete(NimBLEConnInfo &connInfo) override {
        (void)connInfo;
#ifdef OLED_ENABLED
        halmetOledHidePairingPin();
#endif
        if (g_logger) {
            g_logger->logDebug(GwLog::DEBUG, "BLE pairing: authentication complete");
        }
    }
};

static NimBLEService *g_service = nullptr;

NimBLEServer *halmetBleApiGetServer() {
    return g_server;
}

NimBLEService *halmetBleApiGetService() {
    return g_service;
}

void halmetBleApiAddConnListener(HalmetBleConnListener fn) {
    if (fn) g_connListeners.push_back(fn);
}

static void bleApiTask(GwApi* api) {
    g_api = api;
    g_bleTaskHandle = xTaskGetCurrentTaskHandle();
    std::vector<uint8_t> frame;

    for (;;) {
        bool invalid = false;
        if (takeRequestFrame(frame, invalid)) {
            if (invalid) {
                queueError("", "payload-too-large-or-invalid-frame", "");
            } else if (frame.size() >= 3) {
                size_t payloadLen = (size_t)frame[1]
                                  | ((size_t)frame[2] << 8);
                JsonDocument request;
                DeserializationError error = deserializeJson(
                    request, frame.data() + 3, payloadLen);
                if (!error) handleJson(request);
                else {
                    g_pendingCommand = "";
                    g_pendingId = "";
                    g_pendingError = "invalid-json";
                }
            }
            frame.clear();
        }

        if (g_pendingPing) {
            JsonDocument response;
            response["ok"] = true;
            response["cmd"] = "ping";
            if (!g_pendingId.isEmpty()) response["id"] = g_pendingId;
            queueJson(response);
            g_pendingPing = false;
            g_pendingId = "";
        } else if (!g_pendingError.isEmpty()) {
            queueError(g_pendingCommand.c_str(), g_pendingError.c_str(), g_pendingId);
            g_pendingError = "";
            g_pendingCommand = "";
            g_pendingId = "";
        } else if (g_pendingMessage && g_pendingMessage->wait(1)) {
            JsonDocument envelope;
            envelope["ok"] = true;
            envelope["cmd"] = g_pendingCommand;
            if (!g_pendingId.isEmpty()) envelope["id"] = g_pendingId;

            String payload = g_pendingMessage->getResult();
            if (payload.length() > 48000) {
                envelope["ok"] = false;
                envelope["error"] = "payload-too-large";
            } else {
                envelope["data"] = payload;
            }

            g_pendingMessage->unref();
            g_pendingMessage = nullptr;
            g_pendingCommand = "";
            g_pendingId = "";
            queueJson(envelope);
        }

        if (!g_txBuffer.empty() && g_txOffset < g_txBuffer.size()
            && millis() - g_lastTxMs >= 10
            && g_characteristic && g_server) {
            // Route the response back to the connection that requested it,
            // chunked to that peer's MTU. If the requester is gone, drop it
            // rather than busy-polling an empty peer list or leaking a stale
            // envelope to whichever client happens to be connected.
            auto peers = g_server->getPeerDevices();
            uint16_t dest = g_pendingConn;
            bool destPresent = false;
            for (uint16_t p : peers) {
                if (p == dest) { destPresent = true; break; }
            }
            if (destPresent) {
                uint16_t mtu = g_server->getPeerMTU(dest);
                size_t maxChunk = mtu > 4 ? mtu - 4 : 20;
                size_t remaining = g_txBuffer.size() - g_txOffset;
                size_t chunkLen = remaining < maxChunk ? remaining : maxChunk;
                if (g_characteristic->notify(g_txBuffer.data() + g_txOffset, chunkLen, dest)) {
                    g_txOffset += chunkLen;
                    if (g_txOffset >= g_txBuffer.size()) g_txBuffer.clear();
                }
                g_lastTxMs = millis();
            } else {
                g_txBuffer.clear();
                g_txOffset = 0;
            }
        }

        if (g_pendingMessage) continue;
        if (!g_txBuffer.empty()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
        } else {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
}

void halmetBleApiInit(GwApi *api) {
    g_logger = api->getLogger();
    g_rxMutex = xSemaphoreCreateMutex();
    if (!g_rxMutex || !api->addUserTask(bleApiTask, "halmetBleApi", 4096)) {
        g_logger->logDebug(GwLog::ERROR, "BLE API: failed to create request task");
        return;
    }

    NimBLEDevice::init(BLE_API_DEVICE_NAME);
    NimBLEDevice::setMTU(517);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    // --- OS-level BLE pairing ---
    // Bonding + MITM + LE Secure Connections. The API characteristic below
    // requires an encrypted link, so the first unsecured access is rejected
    // with INSUFFICIENT_ENC, which makes the central's OS stack start pairing
    // and prompt for the PIN. IO cap DISPLAY_ONLY: the peripheral "shows" the
    // passkey, so a keyboard-capable central (phone/PC) is asked to type it;
    // if both sides have displays the flow becomes numeric comparison, which
    // the default server callback auto-confirms on our side. Bonds persist in
    // NVS, so each central pairs once.
    //
    // The passkey is the configured adminPassword (a 6-digit PIN set from the
    // admin interface), supplied live by BleApiServerCallbacks::onPassKeyDisplay.
    // NimBLE's default passkey (123456) is deliberately left in place: the host
    // only consults onPassKeyDisplay() while the configured passkey is still
    // that default, so setting a static value here would bypass the callback.
    NimBLEDevice::setSecurityAuth(true, true, true);         // bond, MITM, LE SC
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);  // we "display" the PIN

    g_server = NimBLEDevice::createServer();
    g_server->setCallbacks(new BleApiServerCallbacks());

    NimBLEService *service = g_server->createService(BLE_API_SERVICE_UUID);
    g_service = service;
    g_characteristic = service->createCharacteristic(
        BLE_API_CHAR_UUID,
        NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE |
        NIMBLE_PROPERTY::NOTIFY |
        // Require an encrypted link for read/write. This is the trigger: the
        // first unsecured access is rejected with INSUFFICIENT_ENC, which makes
        // the central's OS stack start pairing. Responses use NOTIFY (not
        // INDICATE): no per-chunk application ack, so a multi-KB config
        // response streams to the client in a fraction of the time (the link
        // layer still retransmits). The web client calls startNotifications(),
        // which is identical for notify and indicate, so this is transparent.
        NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::WRITE_ENC,
        514);
    g_characteristic->setCallbacks(new BleApiCharacteristicCallbacks());
    service->start();

    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(BLE_API_SERVICE_UUID);
    advertising->enableScanResponse(true);
    advertising->start();

    g_rxBuffer.reserve(2048);

    g_logger->logDebug(GwLog::LOG,
        "BLE API: started direct characteristic %s",
        BLE_API_CHAR_UUID);
}

int halmetBleApiGetConnCount() {
    return g_server ? g_server->getConnectedCount() : 0;
}

#endif
#endif
