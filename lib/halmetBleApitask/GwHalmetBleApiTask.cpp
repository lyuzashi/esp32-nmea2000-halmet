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

static void handleJson(const JsonDocument &request) {
    const char *command = request["cmd"] | "";

    if (strcmp(command, "ping") == 0) {
        sendOk(request, "ping");
        return;
    }

    if (strcmp(command, "status") == 0) {
        if (!g_api) {
            JsonDocument response;
            response["ok"] = false;
            response["cmd"] = "status";
            response["error"] = "api-not-ready";
            g_dataPipe.sendJson(response);
            return;
        }

        GwApi::Status status;
        g_api->getStatus(status);

        JsonDocument response;
        response["ok"] = true;
        response["cmd"] = "status";
        if (request["id"].is<const char *>()) {
            response["id"] = request["id"].as<const char *>();
        }
        response["heap"] = (uint32_t)ESP.getFreeHeap();
        response["heapMin"] = (uint32_t)ESP.getMinFreeHeap();
        response["n2kRx"] = status.n2kRx;
        response["n2kTx"] = status.n2kTx;
        response["mtu"] = g_dataPipe.getMTU();
        g_dataPipe.sendJson(response);
        return;
    }

    JsonDocument response;
    response["ok"] = false;
    response["cmd"] = command;
    response["error"] = "unknown-command";
    g_dataPipe.sendJson(response);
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
