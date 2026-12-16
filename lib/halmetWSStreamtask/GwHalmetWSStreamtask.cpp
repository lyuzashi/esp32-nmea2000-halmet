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
#include "GwHalmetWatchdogTask.h"
#include "N2kMsg.h"
#include <ESPAsyncWebServer.h>
#include <time.h>
#include <type_traits>
#include <utility>
#include <map>
#include <unordered_map>
#include <unordered_set>

extern GwChannelList channels;
extern GwWebServer webserver;

#define WS_CHANNEL_ID 251
#define MAX_WS_CLIENTS 1
#define CLIENT_QUEUE_LIMIT 8
// Force-close a WS client whose send queue has been blocked this long (ms).
// Handles half-open TCP connections after a client network switch, freeing the
// socket so the HTTP server can accept new connections again.
#define CLIENT_STALE_TIMEOUT_MS 3000
#define CLIENT_IDLE_TIMEOUT_MS 12000
// Heap admission thresholds (bytes of free heap).
//   < WS_PANIC_HEAP : force-close all WS clients so browser can retry later
//   < WS_ADMIT_HEAP : refuse new WS_EVT_CONNECT events
// Defaults sized to keep ~10 KB of headroom over the LWIP/AsyncTCP danger zone.
#ifndef WS_ADMIT_HEAP
#define WS_ADMIT_HEAP 20000
#endif
#ifndef WS_PANIC_HEAP
#define WS_PANIC_HEAP 15000
#endif
// Per-client idle interval: only ping a client whose last RX/PONG was older
// than this. Avoids extra traffic when the client is already chatty.
#define CLIENT_PING_IDLE_MS 8000

// Proprietary control PGN used to manage per-client subscriptions over WS.
// Never forwarded to the N2K bus. Payload format:
//   byte 0  : opcode (CTRL_OP_*)
//   SUB/UNSUB:  byte 1 = count, bytes 2.. = uint24 LE PGNs
//   WILDCARD_ON: bytes 1-2 = uint16 LE minIntervalMs (defaults to 0)
//   WILDCARD_OFF / CLEAR: no payload
#define WS_CTRL_PGN 65280
#define CTRL_OP_SUB          0x01
#define CTRL_OP_UNSUB        0x02
#define CTRL_OP_CLEAR        0x03
#define CTRL_OP_WILDCARD_ON  0x04
#define CTRL_OP_WILDCARD_OFF 0x05

static GwApi* g_api = nullptr;
static int g_ourSource = -1;  // cached api->getSourceId(); refreshed in microtask

struct ClientFilter {
    bool wildcard = false;
    uint32_t wildcardMinIntervalMs = 0;
    std::unordered_set<uint32_t> pgns;
    // Last-sent timestamp per PGN; used for wildcard throttling.
    std::unordered_map<uint32_t, unsigned long> lastSentMs;
};
static std::map<uint32_t, ClientFilter> g_clientFilters;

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

//=============================================================================
// PGN subscription helpers
//=============================================================================

// Extract PGN (3rd CSV field) and Source (4th) from a formatted Actisense
// ASCII line. Returns false if the line can't be parsed.
static bool peekPgnAndSrc(const char* line, uint32_t &pgn, int &src) {
    if (!line) return false;
    const char* p = line;
    // Skip timestamp + priority (first two CSV fields) to land on the PGN.
    for (int i = 0; i < 2; i++) {
        p = strchr(p, ',');
        if (!p) return false;
        p++;
    }
    unsigned long pgnVal = 0;
    int source = -1;
    int dest = -1;
    if (sscanf(p, "%lu,%d,%d", &pgnVal, &source, &dest) < 1) return false;
    pgn = (uint32_t)pgnVal;
    src = source;
    return true;
}

static ClientFilter& ensureFilter(uint32_t clientId) {
    return g_clientFilters[clientId];
}

static void applyCtrl(uint32_t clientId, const uint8_t* payload, size_t plen) {
    if (plen < 1) return;
    ClientFilter& f = ensureFilter(clientId);
    uint8_t op = payload[0];
    switch (op) {
        case CTRL_OP_SUB:
        case CTRL_OP_UNSUB: {
            if (plen < 2) return;
            uint8_t count = payload[1];
            const uint8_t* p = payload + 2;
            size_t remaining = plen - 2;
            for (uint8_t i = 0; i < count && remaining >= 3; i++, p += 3, remaining -= 3) {
                uint32_t pgn = (uint32_t)p[0]
                             | ((uint32_t)p[1] << 8)
                             | ((uint32_t)p[2] << 16);
                if (op == CTRL_OP_SUB) f.pgns.insert(pgn);
                else                   f.pgns.erase(pgn);
            }
            if (g_logger) g_logger->logDebug(GwLog::LOG,
                "WS sub: client %u %s %u pgn(s) (total %u, wildcard=%d)",
                (unsigned)clientId, op == CTRL_OP_SUB ? "+" : "-",
                (unsigned)count, (unsigned)f.pgns.size(), (int)f.wildcard);
            break;
        }
        case CTRL_OP_CLEAR:
            f.pgns.clear();
            f.wildcard = false;
            f.wildcardMinIntervalMs = 0;
            f.lastSentMs.clear();
            if (g_logger) g_logger->logDebug(GwLog::LOG,
                "WS sub: client %u CLEAR", (unsigned)clientId);
            break;
        case CTRL_OP_WILDCARD_ON: {
            f.wildcard = true;
            f.wildcardMinIntervalMs = 0;
            if (plen >= 3) {
                f.wildcardMinIntervalMs =
                    (uint16_t)payload[1] | ((uint16_t)payload[2] << 8);
            }
            if (g_logger) g_logger->logDebug(GwLog::LOG,
                "WS sub: client %u WILDCARD_ON minIntervalMs=%lu",
                (unsigned)clientId, (unsigned long)f.wildcardMinIntervalMs);
            break;
        }
        case CTRL_OP_WILDCARD_OFF:
            f.wildcard = false;
            f.wildcardMinIntervalMs = 0;
            if (g_logger) g_logger->logDebug(GwLog::LOG,
                "WS sub: client %u WILDCARD_OFF", (unsigned)clientId);
            break;
        default:
            if (g_logger) g_logger->logDebug(GwLog::DEBUG,
                "WS sub: client %u unknown opcode 0x%02x",
                (unsigned)clientId, (unsigned)op);
            break;
    }
}

// Parse an inbound control-PGN line, mutate the client's filter, and return
// true if the line was a control message (and thus should NOT be queued to
// the channel for N2K dispatch).
static bool handleControlPgn(uint32_t clientId, const char* line, size_t /*lineLen*/) {
    uint32_t pgn = 0;
    int src = -1;
    if (!peekPgnAndSrc(line, pgn, src)) return false;
    if (pgn != WS_CTRL_PGN) return false;

    tN2kMsg msg;
    if (!parseActisense(line, msg)) return true;  // malformed but still ours
    if (msg.DataLen == 0) return true;
    applyCtrl(clientId, msg.Data, msg.DataLen);
    return true;
}

// Returns true if this (already formatted) line is allowed for this client.
// Updates throttle bookkeeping on accept.
//
// Per-PGN rate limiting is gated by WS_RATE_LIMIT_ENABLED (default: off).
// When disabled the wildcardMinIntervalMs hint from clients is ignored and
// the lastSentMs map is not maintained, keeping per-client memory minimal.
static bool clientWantsAndThrottle(uint32_t clientId, uint32_t pgn,
                                   bool isLocal, unsigned long now) {
    auto it = g_clientFilters.find(clientId);
    if (it == g_clientFilters.end()) return false;  // default-silent
    ClientFilter& f = it->second;

    bool match = f.wildcard || (f.pgns.find(pgn) != f.pgns.end());
    if (!match) return false;

#ifdef WS_RATE_LIMIT_ENABLED
    // Local messages bypass throttling: they originate from this board and
    // the user explicitly cares about them. Only throttle bus traffic.
    if (!isLocal && f.wildcard && f.wildcardMinIntervalMs > 0) {
        auto lit = f.lastSentMs.find(pgn);
        if (lit != f.lastSentMs.end()
            && (now - lit->second) < f.wildcardMinIntervalMs) {
            return false;
        }
    }
    f.lastSentMs[pgn] = now;
#else
    (void)isLocal; (void)now;
#endif
    return true;
}

static bool sendWs(const char* data, size_t len) {
    if (!g_ws || g_ws->count() == 0) return false;

    if (!wsServerCanWrite()) return false;

    uint32_t pgn = 0;
    int src = -1;
    bool parsed = peekPgnAndSrc(data, pgn, src);
    bool isLocal = parsed && g_ourSource >= 0 && src == g_ourSource;
    unsigned long now = millis();

    bool sent = false;
    for (auto& c : g_ws->getClients()) {
        if (!wsClientCanSend(c)) continue;
        if (parsed && !clientWantsAndThrottle(c.id(), pgn, isLocal, now)) continue;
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
        // Heap admission: refuse the new connection if we're already low.
        // Closing here lets the browser retry once conditions recover.
        uint32_t freeHeap = ESP.getFreeHeap();
        if (freeHeap < WS_ADMIT_HEAP) {
            g_logger->logDebug(GwLog::LOG,
                "WS: rejecting client %u, low heap (%lu < %lu)",
                client->id(), (unsigned long)freeHeap, (unsigned long)WS_ADMIT_HEAP);
            client->close();
            return;
        }
        g_clientLastHealthy[client->id()] = millis();
        g_clientLastActivity[client->id()] = millis();
        ensureFilter(client->id());  // default-silent until SUB arrives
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
        g_clientFilters.erase(client->id());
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
                // Intercept control PGN before it reaches the channel queue;
                // never forward to the N2K bus.
                if (handleControlPgn(client->id(), (const char*)data, len)) {
                    return;
                }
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
    static unsigned long lastPanicCloseMs = 0;
    unsigned long now = millis();

    if (!g_ws) return;

    // Refresh cached source address each tick; cheap, covers post address-claim.
    if (api) g_ourSource = api->getSourceId();

    // Heap panic: when free heap dives below the eviction threshold, drop all
    // WS clients so the browser can reconnect once conditions recover. Rate
    // limit to once per 2s to avoid hammering when heap is borderline.
    uint32_t freeHeap = ESP.getFreeHeap();
    if (freeHeap < WS_PANIC_HEAP && (now - lastPanicCloseMs) > 2000) {
        if (g_ws->count() > 0) {
            if (g_logger) g_logger->logDebug(GwLog::ERROR,
                "WS: heap critical (%lu < %lu), evicting %d client(s)",
                (unsigned long)freeHeap, (unsigned long)WS_PANIC_HEAP,
                (int)g_ws->count());
            g_ws->closeAll();
            lastPanicCloseMs = now;
        }
    }

    if (now - lastCleanup > 1000) {
        updateClientHealth();   // Force-close half-open clients before cleanup
        g_ws->cleanupClients();
        lastCleanup = now;
    }

    // Ping only clients that have been quiet for CLIENT_PING_IDLE_MS. A chatty
    // client (regular RX/PONG) doesn't need synthetic keep-alive traffic.
    if (g_ws->count() > 0 && now - lastPing > 5000) {
        for (auto& c : g_ws->getClients()) {
            if (c.status() != WS_CONNECTED) continue;
            auto it = g_clientLastActivity.find(c.id());
            unsigned long last = (it == g_clientLastActivity.end()) ? 0 : it->second;
            if (now - last > CLIENT_PING_IDLE_MS) {
                c.ping();
            }
        }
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
    g_api = api;
    g_ourSource = api->getSourceId();
    g_logger->logDebug(GwLog::LOG, "WS Stream: init (ourSrc=%d)", g_ourSource);
    
    g_ws = new AsyncWebSocket("/ws");
    g_ws->onEvent(onWsEvent);
    g_ws->enable(true);
    
    AsyncWebServer* server = webserver.getServer();
    if (server) {
        server->addHandler(g_ws);
        g_logger->logDebug(GwLog::LOG, "WS Stream: /ws handler added");
        // Register the shared HTTP/WS server with the watchdog so it can
        // detect and recover from LWIP listener wedges under heap pressure.
        halmetWatchdogRegisterServer(server, g_ws, "HTTP+WS");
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
