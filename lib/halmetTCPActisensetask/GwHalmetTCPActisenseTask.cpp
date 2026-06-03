#include "GwHalmetTCPActisenseTask.h"

#ifdef BOARD_HALMET
#ifdef TCP_ACTISENSE_ENABLED

#include "GwApi.h"
#include "GwLog.h"
#include "GwChannel.h"
#include "GwChannelList.h"
#include "GwHalmetTask.h"
#include "N2kMsg.h"
#include "GwSocketHelper.h"
#include <WiFi.h>
#include <lwip/sockets.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

extern GwChannelList channels;

#define TCP_ACT_CHANNEL_ID 254  // Unique: 250=NavLink, 251=WS, 252=BLE, 253=Msg
#define TCP_ACT_MAX_CLIENTS_HARD 6
#define TCP_ACT_RX_LINE_MAX 256
#define TCP_ACT_BLOCKED_CLOSE_MS 8000
// If we cannot push any bytes to a client for this long we treat the
// connection as zombie and close it. lwIP keepalive is set to ~30s detection
// but only works when probes can actually be sent; this is the producer-
// independent backstop.
#define TCP_ACT_IDLE_CLOSE_MS 30000
// TX coalescing: collect Actisense lines into a per-client buffer and flush in
// one send() per microtask tick. Reduces pbuf churn under load. ~1 KB matches
// a typical TCP MSS on the LAN.
#define TCP_ACT_TX_BUF_SIZE 1024

struct TcpClientSlot {
    int fd = -1;
    unsigned long lastRxMs = 0;
    unsigned long blockedSinceMs = 0;
    unsigned long lastFlushOkMs = 0;  // last time send() made progress
    int lineLen = 0;
    char line[TCP_ACT_RX_LINE_MAX];
    int txBufLen = 0;
    char txBuf[TCP_ACT_TX_BUF_SIZE];
};

static GwLog* g_logger = nullptr;
static GwApi* g_api = nullptr;
static GwChannel* g_tcpChannel = nullptr;
static int g_listener = -1;
static int g_port = 10110;
static int g_maxClients = 0;
static TcpClientSlot g_clients[TCP_ACT_MAX_CLIENTS_HARD];
static unsigned long g_txCalls = 0;
static unsigned long g_txSent = 0;
static unsigned long g_txBlocked = 0;
static unsigned long g_txErrors = 0;
static unsigned long g_txDropped = 0;  // dropped due to per-client buffer overflow
static unsigned long g_txFlushes = 0;  // number of coalesced flushes
static unsigned long g_rxLines = 0;
static unsigned long g_acceptPolls = 0;
static unsigned long g_acceptEagain = 0;
static int g_lastClientCount = -1;
// sendTcp() runs on the main task (driven by GwChannel::loop TX drain), while
// acceptClients/readClients/flushAllClients/closeClient run on the halmet
// microtask. Both mutate g_clients[] slot state (fd, txBuf, txBufLen, ...).
// Serialize all slot access through this mutex.
static SemaphoreHandle_t g_slotMutex = nullptr;

struct SlotLock {
    bool held = false;
    SlotLock() {
        if (g_slotMutex && xSemaphoreTake(g_slotMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            held = true;
        }
    }
    ~SlotLock() {
        if (held && g_slotMutex) xSemaphoreGive(g_slotMutex);
    }
    bool ok() const { return held; }
};

static bool tcpRuntimeReady() {
    // The halmet init path runs before gwWifi.setup() in main setup. Avoid any
    // lwIP socket API use until WiFi mode has been configured, otherwise ESP-IDF
    // can assert with "tcpip_send_msg_wait_sem ... Invalid mbox".
    return WiFi.getMode() != WIFI_MODE_NULL;
}

static void closeClient(int i, const char* reason) {
    if (i < 0 || i >= TCP_ACT_MAX_CLIENTS_HARD) return;
    if (g_clients[i].fd >= 0) {
        if (g_logger && reason) {
            g_logger->logDebug(GwLog::LOG, "TCPA: closing client %d (%s)", i, reason);
        }
        close(g_clients[i].fd);
        g_clients[i].fd = -1;
        g_clients[i].lineLen = 0;
        g_clients[i].txBufLen = 0;
        g_clients[i].blockedSinceMs = 0;
        g_clients[i].lastFlushOkMs = 0;
    }
}

static int countClients() {
    int n = 0;
    for (int i = 0; i < g_maxClients; i++) {
        if (g_clients[i].fd >= 0) n++;
    }
    return n;
}

static bool isTcpConnected() {
    SlotLock lk;
    if (!lk.ok()) return false;
    return countClients() > 0;
}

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

// Parse Actisense N2K ASCII (W2K-1) format:
//   A<timestamp> <SS><DD><P> <PGNhex> <hexdata>
// Example: "A000000.000 23FF6 0EA00 05F801"
//   -> src=0x23, dst=0xFF, prio=6, pgn=0x0EA00 (59904), data=05 f8 01
static bool parseActisenseN2KAscii(const char* line, tN2kMsg& msg) {
    if (!line || line[0] != 'A') return false;
    const char* p = strchr(line, ' ');
    if (!p) return false;
    while (*p == ' ') p++;

    unsigned int hdr;
    unsigned long pgn;
    if (sscanf(p, "%5x", &hdr) != 1) return false;
    p = strchr(p, ' ');
    if (!p) return false;
    while (*p == ' ') p++;
    if (sscanf(p, "%lx", &pgn) != 1) return false;
    p = strchr(p, ' ');
    if (!p) return false;
    while (*p == ' ') p++;

    int source   = (hdr >> 12) & 0xff;
    int dest     = (hdr >> 4) & 0xff;
    int priority = hdr & 0x0f;

    msg.Init(priority, pgn, source, dest);
    while (p[0] && p[1]) {
        unsigned int byte;
        if (sscanf(p, "%02x", &byte) != 1) break;
        msg.AddByte((uint8_t)byte);
        p += 2;
    }
    return msg.DataLen > 0;
}

static bool parseActisense(const char* line, tN2kMsg& msg) {
    if (!line) return false;

    // Try Actisense N2K ASCII first (W2K-1 'A' line).
    if (line[0] == 'A' && parseActisenseN2KAscii(line, msg)) return true;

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

// Try to push the slot's coalesced buffer in a single send(). Returns true if
// the buffer is now empty or partial-progress was made; updates blockedSinceMs
// and counters. Caller must handle close() on hard error.
static bool flushClient(int i) {
    TcpClientSlot& slot = g_clients[i];
    if (slot.fd < 0 || slot.txBufLen == 0) {
        slot.blockedSinceMs = 0;
        return true;
    }

    int res = send(slot.fd, slot.txBuf, slot.txBufLen, MSG_DONTWAIT);
    if (res == slot.txBufLen) {
        slot.txBufLen = 0;
        slot.blockedSinceMs = 0;
        slot.lastFlushOkMs = millis();
        g_txSent++;
        g_txFlushes++;
        return true;
    }
    if (res > 0) {
        // Partial write: shift remainder.
        int remaining = slot.txBufLen - res;
        memmove(slot.txBuf, slot.txBuf + res, remaining);
        slot.txBufLen = remaining;
        slot.blockedSinceMs = millis();  // still blocked; partial counts as pressure
        slot.lastFlushOkMs = millis();
        g_txFlushes++;
        return true;
    }
    if (res < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        g_txBlocked++;
        if (slot.blockedSinceMs == 0) slot.blockedSinceMs = millis();
        return true;  // keep buffered; will retry next tick
    }
    // Hard error.
    g_txErrors++;
    closeClient(i, "tx error");
    return false;
}

static bool sendTcp(const char* data, size_t len) {
    g_txCalls++;

    if (!data || len == 0 || g_maxClients <= 0) return false;
    // +2 for CRLF framing.
    if (len + 2 > TCP_ACT_TX_BUF_SIZE) return false;

    SlotLock lk;
    if (!lk.ok()) {
        // Couldn't acquire the slot mutex; drop rather than risk corruption.
        g_txDropped++;
        return false;
    }

    unsigned long now = millis();
    bool queued = false;

    for (int i = 0; i < g_maxClients; i++) {
        TcpClientSlot& slot = g_clients[i];
        if (slot.fd < 0) continue;

        if (slot.blockedSinceMs != 0 && (now - slot.blockedSinceMs) > TCP_ACT_BLOCKED_CLOSE_MS) {
            g_txErrors++;
            closeClient(i, "blocked");
            continue;
        }

        // If this line won't fit, try to flush first.
        if ((int)(slot.txBufLen + len + 2) > TCP_ACT_TX_BUF_SIZE) {
            if (!flushClient(i)) continue;  // closed on error
            if ((int)(slot.txBufLen + len + 2) > TCP_ACT_TX_BUF_SIZE) {
                // Still no room (transport blocked). Drop to protect heap.
                g_txDropped++;
                continue;
            }
        }

        memcpy(slot.txBuf + slot.txBufLen, data, len);
        slot.txBufLen += len;
        slot.txBuf[slot.txBufLen++] = '\r';
        slot.txBuf[slot.txBufLen++] = '\n';
        queued = true;
    }

    return queued;
}

// Flush all clients and prune zombies (called from microtask).
static void flushAllClients() {
    SlotLock lk;
    if (!lk.ok()) return;
    unsigned long now = millis();
    for (int i = 0; i < g_maxClients; i++) {
        TcpClientSlot& slot = g_clients[i];
        if (slot.fd < 0) continue;

        // Producer-independent blocked-close: don't wait for new data to
        // notice a stuck client.
        if (slot.blockedSinceMs != 0 && (now - slot.blockedSinceMs) > TCP_ACT_BLOCKED_CLOSE_MS) {
            g_txErrors++;
            closeClient(i, "blocked (wd)");
            continue;
        }

        // Idle-flush watchdog: if we've not made any send progress for a long
        // time AND there is something to send, close as zombie. Half-closed
        // peers (laptop sleep, NAT eviction) often leave us in EAGAIN forever
        // without keepalive ever getting a chance to probe.
        if (slot.lastFlushOkMs != 0 &&
            slot.txBufLen > 0 &&
            (now - slot.lastFlushOkMs) > TCP_ACT_IDLE_CLOSE_MS) {
            g_txErrors++;
            closeClient(i, "idle zombie");
            continue;
        }

        if (slot.txBufLen > 0) {
            flushClient(i);
        }
    }
}

static bool openListener() {
    if (g_listener >= 0) return true;
    if (g_maxClients <= 0) return false;
    if (!tcpRuntimeReady()) return false;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int enable = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int));

    struct sockaddr_in server;
    memset((char*)&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = INADDR_ANY;
    server.sin_port = htons(g_port);

    if (bind(fd, (struct sockaddr*)&server, sizeof(server)) < 0) {
        close(fd);
        return false;
    }
    if (listen(fd, g_maxClients) < 0) {
        close(fd);
        return false;
    }

    fcntl(fd, F_SETFL, O_NONBLOCK);
    g_listener = fd;
    if (g_logger) g_logger->logDebug(GwLog::LOG, "TCPA: listener on %d", g_port);
    return true;
}

static void acceptClients() {
    if (g_listener < 0) return;

    SlotLock lk;
    if (!lk.ok()) return;

    // Drain the entire accept backlog in one pass. The halmet microtask scheduler
    // gives us roughly one slot every 5s, so if we only accept one connection per
    // call lwIP may evict queued SYNs (especially RST'd `nc -vz` probes) before
    // we get back around.
    for (int loop = 0; loop < TCP_ACT_MAX_CLIENTS_HARD + 2; loop++) {
        g_acceptPolls++;

        struct sockaddr_in clientAddr;
        socklen_t cs = sizeof(struct sockaddr_in);
        int fd = accept(g_listener, (struct sockaddr*)&clientAddr, &cs);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                g_acceptEagain++;
            } else {
                if (g_logger) g_logger->logDebug(GwLog::ERROR,
                    "TCPA: accept failed errno=%d listener=%d", errno, g_listener);
            }
            return;
        }

        if (g_logger) {
            char ipBuf[32] = {0};
            inet_ntoa_r(clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
            g_logger->logDebug(GwLog::LOG,
                "TCPA: accept ok fd=%d from %s:%u maxClients=%d",
                fd, ipBuf, (unsigned)ntohs(clientAddr.sin_port), g_maxClients);
        }

        if (!GwSocketHelper::setKeepAlive(fd, true)) {
            if (g_logger) g_logger->logDebug(GwLog::DEBUG, "TCPA: keepalive setup failed, continuing");
        }

        // Disable Nagle so coalesced flushes go out immediately (we already do
        // application-level coalescing in flushClient()).
        int one = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0 && g_logger) {
            g_logger->logDebug(GwLog::DEBUG, "TCPA: TCP_NODELAY failed errno=%d", errno);
        }

        int fcntlRes = fcntl(fd, F_SETFL, O_NONBLOCK);
        if (fcntlRes < 0 && g_logger) {
            g_logger->logDebug(GwLog::ERROR, "TCPA: fcntl O_NONBLOCK failed errno=%d", errno);
        }

        bool placed = false;
        for (int i = 0; i < g_maxClients; i++) {
            if (g_clients[i].fd < 0) {
                g_clients[i].fd = fd;
                g_clients[i].lineLen = 0;
                g_clients[i].txBufLen = 0;
                g_clients[i].lastRxMs = millis();
                g_clients[i].blockedSinceMs = 0;
                g_clients[i].lastFlushOkMs = millis();
                if (g_logger) g_logger->logDebug(GwLog::LOG, "TCPA: client %d connected (fd=%d)", i, fd);
                if (g_tcpChannel) g_tcpChannel->enable(true);
                placed = true;
                break;
            }
        }

        if (!placed) {
            if (g_logger) g_logger->logDebug(GwLog::ERROR,
                "TCPA: no free slot for fd=%d (maxClients=%d) - closing", fd, g_maxClients);
            close(fd);
        }
    }
}

static void processIncomingByte(TcpClientSlot& slot, char ch) {
    if (ch == '\r') return;

    if (ch == '\n') {
        if (slot.lineLen > 0 && g_tcpChannel) {
            slot.line[slot.lineLen] = 0;
            g_rxLines++;
            if (!g_tcpChannel->queueIncoming(slot.line, slot.lineLen)) {
                if (g_logger) g_logger->logDebug(GwLog::DEBUG, "TCPA: rx queue full");
            }
        }
        slot.lineLen = 0;
        return;
    }

    if (slot.lineLen < (TCP_ACT_RX_LINE_MAX - 1)) {
        slot.line[slot.lineLen++] = ch;
    } else {
        // Drop overlong line safely.
        slot.lineLen = 0;
    }
}

static void readClients() {
    SlotLock lk;
    if (!lk.ok()) return;
    char buf[128];

    for (int i = 0; i < g_maxClients; i++) {
        int fd = g_clients[i].fd;
        if (fd < 0) continue;

        int res = recv(fd, (void*)buf, sizeof(buf), MSG_DONTWAIT);
        if (res > 0) {
            g_clients[i].lastRxMs = millis();
            for (int j = 0; j < res; j++) {
                processIncomingByte(g_clients[i], buf[j]);
            }
            continue;
        }

        if (res == 0) {
            closeClient(i, "peer closed");
            continue;
        }

        if (!(errno == EAGAIN || errno == EWOULDBLOCK)) {
            closeClient(i, "rx error");
        }
    }

    if (countClients() == 0 && g_tcpChannel) {
        g_tcpChannel->enable(false);
    }
}

static void tcpMicroTask(GwApi* api) {
    (void)api;

    static unsigned long lastListenRetry = 0;
    static unsigned long lastStatsLog = 0;
    unsigned long now = millis();

    if (!tcpRuntimeReady()) {
        return;
    }

    if (g_listener < 0) {
        if ((now - lastListenRetry) > 2000) {
            openListener();
            lastListenRetry = now;
        }
        return;
    }

    acceptClients();
    readClients();
    flushAllClients();

    int clientCount = 0;
    {
        SlotLock lk;
        if (lk.ok()) clientCount = countClients();
        else clientCount = g_lastClientCount >= 0 ? g_lastClientCount : 0;
    }
    // Publish for /api/status (halmet GwChannelList::toJson reads this).
    extern volatile int gHalmetTcpaClients;
    gHalmetTcpaClients = clientCount;

    if (clientCount != g_lastClientCount) {
        g_lastClientCount = clientCount;
        if (g_logger) {
            g_logger->logDebug(GwLog::LOG,
                "TCPA: clients=%d, listener=%s",
                clientCount,
                (g_listener >= 0 ? "up" : "down"));
        }
    }

    // Release lazily-allocated channel queues after a prolonged idle period
    // to return ~5KB to the heap. Re-allocated on next client activity.
    static unsigned long lastActiveMs = 0;
    if (clientCount > 0) {
        lastActiveMs = now;
    } else if (g_tcpChannel && g_tcpChannel->isBidirectionalAllocated()
               && lastActiveMs != 0 && (now - lastActiveMs) > 30000) {
        g_tcpChannel->releaseBidirectionalQueues();
        lastActiveMs = 0;
    }

    if ((clientCount > 0 || g_txCalls > 0 || g_rxLines > 0 || g_acceptPolls > 0) && (now - lastStatsLog) > 5000) {
        lastStatsLog = now;
        if (g_logger) {
            unsigned long chDropped = g_tcpChannel ? g_tcpChannel->getDroppedTx() : 0;
            g_logger->logDebug(GwLog::LOG,
                "TCPA: stats clients=%d acceptPolls=%lu acceptEagain=%lu txCalls=%lu txSent=%lu txFlushes=%lu txBlocked=%lu txDropped=%lu txErrors=%lu chDropped=%lu rxLines=%lu",
                clientCount,
                g_acceptPolls,
                g_acceptEagain,
                g_txCalls,
                g_txSent,
                g_txFlushes,
                g_txBlocked,
                g_txDropped,
                g_txErrors,
                chDropped,
                g_rxLines);
        }
    }
}

void tcpActisenseInit(GwApi *api) {
    g_api = api;
    g_logger = api->getLogger();

    g_port = api->getConfig()->getInt(api->getConfig()->serverPort);
    g_maxClients = api->getConfig()->getInt(api->getConfig()->maxClients);
    if (g_maxClients < 0) g_maxClients = 0;
    if (g_maxClients > TCP_ACT_MAX_CLIENTS_HARD) g_maxClients = TCP_ACT_MAX_CLIENTS_HARD;

    if (g_maxClients <= 0) {
        if (g_logger) g_logger->logDebug(GwLog::LOG, "TCPA: disabled (maxClients=0)");
        return;
    }

    g_slotMutex = xSemaphoreCreateMutex();
    if (!g_slotMutex) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "TCPA: failed to create slot mutex");
        return;
    }

    g_tcpChannel = new GwChannel(g_logger, "TCPA", TCP_ACT_CHANNEL_ID, -1);
    if (!g_tcpChannel->beginBidirectional(
            formatActisense,
            parseActisense,
            sendTcp,
            isTcpConnected,
            16,
            4,
            TCP_ACT_RX_LINE_MAX)) {
        if (g_logger) g_logger->logDebug(GwLog::ERROR, "TCPA: failed to create channel");
        return;
    }

    g_tcpChannel->enable(false);
    channels.addChannel(g_tcpChannel);

    halmetRegisterMicroTask("TCPA", tcpMicroTask);
    if (g_logger) g_logger->logDebug(GwLog::LOG, "TCPA: init deferred until WiFi is ready");
}

#endif  // TCP_ACTISENSE_ENABLED
#endif  // BOARD_HALMET
