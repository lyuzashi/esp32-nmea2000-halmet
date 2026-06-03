/**
 * WebSocket Stream Channel for Halmet
 * 
 * Lightweight N2K message streaming over WebSocket.
 * Uses Actisense ASCII format for bidirectional message exchange.
 * Format: timestamp,priority,pgn,source,dest,len,hex,hex,...
 * 
 * Architecture:
 * - Uses beginBidirectional() - channel manages queues internally
 * - Transport only handles: WS connection, formatting, sending
 * - Output: channel queues msg -> loop formats to ASCII -> WS per-client send
 * - Input: WS text -> channel->queueIncoming() -> loop parse -> handleN2kMessage()
 * 
 * Endpoint: /ws
 */
#include "GwHalmetWSStreamtask.h"

#ifdef BOARD_HALMET
#ifdef WS_STREAM_ENABLED

#include "GwApi.h"
#include "GwLog.h"
#include "GwChannel.h"
#include "GwChannelList.h"
#include "GwWebServer.h"
#include "GwHalmetTask.h"
#include "N2kMsg.h"
#include <ESPAsyncWebServer.h>
#include <time.h>
#include <type_traits>
#include <utility>
#include <map>

extern GwChannelList channels;
extern GwWebServer webserver;

#define WS_CHANNEL_ID 251
#define MAX_WS_CLIENTS 4
#define CLIENT_QUEUE_LIMIT 8
// Force-close a WS client whose send queue has been blocked this long (ms).
// Handles half-open TCP connections after a client network switch, freeing the
// socket so the HTTP server can accept new connections again.
#define CLIENT_STALE_TIMEOUT_MS 3000
#define CLIENT_IDLE_TIMEOUT_MS 12000

static GwLog* g_logger = nullptr;
static GwChannel* g_wsChannel = nullptr;
static AsyncWebSocket* g_ws = nullptr;

// Per-client: last time their queue was NOT blocked.
static std::map<uint32_t, unsigned long> g_clientLastHealthy;
// Per-client: last observed activity (data/pong/connect).
static std::map<uint32_t, unsigned long> g_clientLastActivity;

//=============================================================================
// Compile-time queue API detection (cross library compatibility)
//=============================================================================

template <typename T, typename = void>
struct HasQueueLen : std::false_type {};

template <typename T>
struct HasQueueLen<T, decltype((void)std::declval<const T&>().queueLen(), void())> : std::true_type {};

template <typename T, typename = void>
struct HasQueueIsFull : std::false_type {};

template <typename T>
struct HasQueueIsFull<T, decltype((void)std::declval<const T&>().queueIsFull(), void())> : std::true_type {};

template <typename T, typename = void>
struct HasCanSend : std::false_type {};

template <typename T>
struct HasCanSend<T, decltype((void)std::declval<const T&>().canSend(), void())> : std::true_type {};

//=============================================================================
// Client writability helpers
//=============================================================================

static bool wsClientBlocked(const AsyncWebSocketClient& c) {
    if (c.status() != WS_CONNECTED) return false;

    if constexpr (HasQueueLen<AsyncWebSocketClient>::value) {
        return c.queueLen() > CLIENT_QUEUE_LIMIT;
    } else if constexpr (HasQueueIsFull<AsyncWebSocketClient>::value) {
        return c.queueIsFull();
    } else if constexpr (HasCanSend<AsyncWebSocketClient>::value) {
        return !c.canSend();
    }

    return false;
}

static bool wsClientCanSend(const AsyncWebSocketClient& c) {
    if (c.status() != WS_CONNECTED) return false;
    return !wsClientBlocked(c);
}

// Returns true if at least one client can receive right now.
// Individual blocked clients are skipped in sendWs(); one stale client
// no longer prevents all sends.
static bool wsServerCanWrite() {
    if (!g_ws) return false;
    for (auto& c : g_ws->getClients()) {
        if (wsClientCanSend(c)) return true;
    }
    return false;
}

// Update stale-client health timestamps and force-close any client whose send
// queue has been persistently blocked. When a client switches networks the old
// TCP connection goes half-open; AsyncTCP holds it as WS_CONNECTED but the queue
// fills and never drains. After CLIENT_STALE_TIMEOUT_MS we close it, freeing the
// socket so the HTTP server can accept new connections again.
static void updateClientHealth() {
    if (!g_ws) return;
    unsigned long now = millis();

    for (auto& c : g_ws->getClients()) {
        if (c.status() != WS_CONNECTED) {
            g_clientLastHealthy.erase(c.id());
            g_clientLastActivity.erase(c.id());
            continue;
        }

        // Ensure clients always have an activity baseline.
        if (g_clientLastActivity.find(c.id()) == g_clientLastActivity.end()) {
            g_clientLastActivity[c.id()] = now;
        }

        // Close clients idle too long (no sends, receives, or pongs).
        auto activityIt = g_clientLastActivity.find(c.id());
        if (activityIt != g_clientLastActivity.end() && now - activityIt->second > CLIENT_IDLE_TIMEOUT_MS) {
            if (g_logger) g_logger->logDebug(GwLog::LOG,
                "WS: closing idle client %u (%lums)",
                c.id(), now - activityIt->second);
            g_clientLastHealthy.erase(c.id());
            g_clientLastActivity.erase(c.id());
            c.close();
            continue;
        }

        if (!wsClientBlocked(c)) {
            g_clientLastHealthy[c.id()] = now;
        } else {
            auto it = g_clientLastHealthy.find(c.id());
            if (it == g_clientLastHealthy.end()) {
                g_clientLastHealthy[c.id()] = now;  // Start stale timer
            } else if (now - it->second > CLIENT_STALE_TIMEOUT_MS) {
                if (g_logger) g_logger->logDebug(GwLog::LOG,
                    "WS: force-closing stale client %u (blocked %lums)",
                    c.id(), now - it->second);
                g_clientLastHealthy.erase(c.id());
                g_clientLastActivity.erase(c.id());
                c.close();
            }
        }
    }
}

//=============================================================================
// Transport functions (provided to channel)
//=============================================================================

static int formatActisense(const tN2kMsg& msg, char* buf, size_t bufLen) {
    if (!buf || bufLen < 64) return -1;
    
    time_t now;
    time(&now);
    struct tm timeinfo;
    gmtime_r(&now, &timeinfo);
    
    int pos = strftime(buf, bufLen, "%Y-%m-%dT%H:%M:%S", &timeinfo);
    pos += snprintf(buf + pos, bufLen - pos, ".%03dZ,%d,%lu,%d,%d,%d",
                   (int)(millis() % 1000),
                   msg.Priority, msg.PGN, msg.Source, msg.Destination, msg.DataLen);
    
    for (int i = 0; i < (int)msg.DataLen && pos < (int)bufLen - 4; i++) {
        pos += snprintf(buf + pos, bufLen - pos, ",%02x", msg.Data[i]);
    }
    
    return pos;
}

static bool parseActisense(const char* line, tN2kMsg& msg) {
    if (!line) return false;
    
    const char* p = strchr(line, ',');
    if (!p) return false;
    p++;
    
    int priority, source, dest, len;
    unsigned long pgn;
    
    if (sscanf(p, "%d,%lu,%d,%d,%d", &priority, &pgn, &source, &dest, &len) < 5) {
        return false;
    }
    
    msg.Init(priority, pgn, source, dest);
    
    for (int i = 0; i < 5 && p; i++) {
        p = strchr(p, ',');
        if (p) p++;
    }
    
    for (int i = 0; i < len && p; i++) {
        unsigned int byte;
        if (sscanf(p, "%02x", &byte) != 1) break;
        msg.AddByte((uint8_t)byte);
        p = strchr(p, ',');
        if (p) p++;
    }
    
    return msg.DataLen > 0;
}

static bool sendWs(const char* data, size_t len) {
    if (!g_ws || g_ws->count() == 0) return false;

    if (!wsServerCanWrite()) return false;

    bool sent = false;
    for (auto& c : g_ws->getClients()) {
        if (!wsClientCanSend(c)) continue;
        c.text(data, len);
        sent = true;
    }
    return sent;
}

static bool isWsConnected() {
    return g_ws && g_ws->count() > 0;
}

//=============================================================================
// WebSocket event handler
//=============================================================================

static void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, 
                      AwsEventType type, void *arg, uint8_t *data, size_t len) {
    
    if (type == WS_EVT_CONNECT) {
        if (server->count() > MAX_WS_CLIENTS) {
            g_logger->logDebug(GwLog::LOG, "WS: rejecting client %u, too many", client->id());
            client->close();
            return;
        }
        g_clientLastHealthy[client->id()] = millis();
        g_clientLastActivity[client->id()] = millis();
        g_logger->logDebug(GwLog::LOG, "WS: client %u connected, total=%d", 
                          client->id(), server->count());
        client->text("connected");
        if (server->count() == 1 && g_wsChannel) {
            g_wsChannel->enable(true);
        }
        
    } else if (type == WS_EVT_DISCONNECT) {
        g_logger->logDebug(GwLog::LOG, "WS: client %u disconnected", client->id());
        g_clientLastHealthy.erase(client->id());
        g_clientLastActivity.erase(client->id());
        if (server->count() == 0 && g_wsChannel) {
            g_wsChannel->enable(false);
        }

    } else if (type == WS_EVT_PONG) {
        g_clientLastActivity[client->id()] = millis();
        
    } else if (type == WS_EVT_DATA) {
        g_clientLastActivity[client->id()] = millis();
        AwsFrameInfo *info = (AwsFrameInfo*)arg;
        if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
            if (len > 10 && data[0] == '2' && data[1] == '0' && g_wsChannel) {
                if (!g_wsChannel->queueIncoming((const char*)data, len)) {
                    if (g_logger) g_logger->logDebug(GwLog::DEBUG, "WS: rx queue full");
                }
            }
        }
    }
}

//=============================================================================
// Microtask: stale-client health check, cleanup, and ping
//=============================================================================

static void wsMicroTask(GwApi* api) {
    static unsigned long lastCleanup = 0;
    static unsigned long lastPing = 0;
    static unsigned long lastActiveMs = 0;
    unsigned long now = millis();
    
    if (!g_ws) return;
    
    if (now - lastCleanup > 1000) {
        updateClientHealth();   // Force-close half-open clients before cleanup
        g_ws->cleanupClients();
        lastCleanup = now;
    }
    
    if (g_ws->count() > 0 && now - lastPing > 5000) {
        g_ws->pingAll();
        lastPing = now;
    }

    // Release lazily-allocated channel queues after a prolonged idle period.
    // Safe: WS event callbacks only fire when clients exist; with 0 clients
    // for 30s+ the rx queue producer (queueIncoming from AsyncTCP task) is
    // dormant. The release is mutex-guarded against a racing reconnect.
    if (g_ws->count() > 0) {
        lastActiveMs = now;
    } else if (g_wsChannel && g_wsChannel->isBidirectionalAllocated()
               && lastActiveMs != 0 && (now - lastActiveMs) > 30000) {
        g_wsChannel->releaseBidirectionalQueues();
        lastActiveMs = 0;
    }
}

//=============================================================================
// Init
//=============================================================================

void wsStreamInit(GwApi* api) {
    g_logger = api->getLogger();
    g_logger->logDebug(GwLog::LOG, "WS Stream: init");
    
    g_ws = new AsyncWebSocket("/ws");
    g_ws->onEvent(onWsEvent);
    g_ws->enable(true);
    
    AsyncWebServer* server = webserver.getServer();
    if (server) {
        server->addHandler(g_ws);
        g_logger->logDebug(GwLog::LOG, "WS Stream: /ws handler added");
    }
    
    g_wsChannel = new GwChannel(g_logger, "WS", WS_CHANNEL_ID, -1);
    if (!g_wsChannel->beginBidirectional(
            formatActisense,
            parseActisense,
            sendWs,
            isWsConnected,
            16,    // TX queue size
            4,     // RX queue size
            256    // RX message size
        )) {
        g_logger->logDebug(GwLog::ERROR, "WS: failed to create channel");
        return;
    }
    
    g_wsChannel->enable(false);
    
    channels.addChannel(g_wsChannel);
    g_logger->logDebug(GwLog::LOG, "WS Stream: bidirectional channel added (ID=%d)", WS_CHANNEL_ID);
    
    halmetRegisterMicroTask("WS", wsMicroTask);
}

#endif  // WS_STREAM_ENABLED
#endif  // BOARD_HALMET
