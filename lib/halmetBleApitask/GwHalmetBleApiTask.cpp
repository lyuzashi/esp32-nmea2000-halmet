#include "GwHalmetBleApiTask.h"

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwLog.h"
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

static void sendRequestResult(const JsonDocument &request,
                             const char *command,
                             GwRequestMessage *message) {
    JsonDocument response;
    response["ok"] = true;
    response["cmd"] = command;
    addRequestId(response, request);

    if (!message) {
        response["ok"] = false;
        response["error"] = "unknown-command";
        g_dataPipe.sendJson(response);
        return;
    }

    GwRequestQueue::MessageSendStatus result =
        g_api->getQueue()->sendAndWait(message, message->getTimeout());

    if (result == GwRequestQueue::MSG_OK) {
        String payload = message->getResult();
        JsonDocument data;
        DeserializationError jsonError = deserializeJson(data, payload);
        if (!jsonError) {
            response["data"] = data.as<JsonVariantConst>();
        } else {
            response["data"] = payload;
        }
        message->unref();
    } else {
        response["ok"] = false;
        response["error"] = result == GwRequestQueue::MSG_ERR
            ? "queue-full" : "request-timeout";
        message->unref();
    }

    g_dataPipe.sendJson(response);
}

static void handleJson(const JsonDocument &request) {
    const char *command = request["cmd"] | "";

    if (strcmp(command, "ping") == 0) {
        sendOk(request, "ping");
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

    GwRequestMessage *message = g_api->createApiRequest(
        String(command), arg1, arg2, argValue);
    sendRequestResult(request, command, message);
}

void halmetBleApiInit(GwApi *api) {
    g_api = api;
    g_logger = api->getLogger();

    g_dataPipe.setOnJson(handleJson);
    g_dataPipe.begin();

    g_logger->logDebug(GwLog::LOG,
        "BLE API: started service %s as '%s'",
        BLE_API_SERVICE_UUID, BLE_API_DEVICE_NAME);
}

#endif
#endif
