#include "GwHalmetBleApiTask.h"

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwLog.h"
#include "GwHalmetTask.h"
#include <NimBLE-DataPipe.h>
#include <ArduinoJson.h>

#define BLE_API_SERVICE_UUID "f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_API_CHAR_UUID    "f1b7c6d1-4e77-4d32-9a5d-6de7a1b4c801"
#define BLE_API_DEVICE_NAME  "HALMET-API"

static GwApi *g_api = nullptr;
static GwLog *g_logger = nullptr;
static NimBLE_DataPipe g_dataPipe(BLE_API_DEVICE_NAME,
                                  BLE_API_SERVICE_UUID,
                                  BLE_API_CHAR_UUID);
static GwRequestMessage *g_pendingMessage = nullptr;
static String g_pendingCommand;
static String g_pendingId;
static bool g_pendingPing = false;
static String g_pendingError;

static void sendOk(const JsonDocument &request, const char *command) {
    JsonDocument response;
    response["ok"] = true;
    response["cmd"] = command;

    if (request["id"].is<const char *>()) {
        response["id"] = request["id"].as<const char *>();
    }

    g_dataPipe.sendJson(response);
}

static void addRequestId(JsonDocument &response, const JsonDocument &request) {
    if (request["id"].is<const char *>()) {
        response["id"] = request["id"].as<const char *>();
    }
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

static void bleApiMicroTask(GwApi* api) {
    (void)api;

    if (g_pendingPing) {
        JsonDocument response;
        response["ok"] = true;
        response["cmd"] = "ping";
        if (!g_pendingId.isEmpty()) response["id"] = g_pendingId;
        g_dataPipe.sendJson(response);
        g_pendingPing = false;
        g_pendingId = "";
        return;
    }

    if (!g_pendingError.isEmpty()) {
        JsonDocument response;
        response["ok"] = false;
        response["cmd"] = g_pendingCommand;
        response["error"] = g_pendingError;
        if (!g_pendingId.isEmpty()) response["id"] = g_pendingId;
        g_dataPipe.sendJson(response);
        g_pendingError = "";
        g_pendingCommand = "";
        g_pendingId = "";
        return;
    }

    if (!g_pendingMessage) return;
    if (!g_pendingMessage->wait(1)) return;

    JsonDocument envelope;
    envelope["ok"] = true;
    envelope["cmd"] = g_pendingCommand;
    if (!g_pendingId.isEmpty()) envelope["id"] = g_pendingId;

    String payload = g_pendingMessage->getResult();
    envelope["data"] = payload;

    String envelopeJson;
    serializeJson(envelope, envelopeJson);
    g_dataPipe.sendBinary(0,
        (const uint8_t*)envelopeJson.c_str(),
        envelopeJson.length());

    g_pendingMessage->unref();
    g_pendingMessage = nullptr;
    g_pendingCommand = "";
    g_pendingId = "";
}

static void handleJson(const JsonDocument &request) {
    const char *command = request["cmd"] | "";

    if (strcmp(command, "ping") == 0) {
        g_pendingCommand = "ping";
        g_pendingId = request["id"].is<const char *>()
            ? request["id"].as<const char *>()
            : "";
        g_pendingPing = true;
        return;
    }

    if (!g_api) {
        JsonDocument response;
        response["ok"] = false;
        response["cmd"] = command;
        response["error"] = "api-not-ready";
        addRequestId(response, request);
        g_dataPipe.sendJson(response);
        return;
    }

    String arg1;
    String arg2;
    double argValue = 0;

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

    if (request["values"].is<JsonVariantConst>() && request["values"].isNull() == false) {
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

void halmetBleApiInit(GwApi *api) {
    g_api = api;
    g_logger = api->getLogger();

    g_dataPipe.setOnJson(handleJson);
    g_dataPipe.begin();
    halmetRegisterMicroTask("BLEApi", bleApiMicroTask);

    g_logger->logDebug(GwLog::LOG,
        "BLE API: started service %s as '%s'",
        BLE_API_SERVICE_UUID, BLE_API_DEVICE_NAME);
}

#endif
#endif
