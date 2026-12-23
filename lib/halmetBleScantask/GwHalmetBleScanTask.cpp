#include "GwHalmetBleScanTask.h"

#ifdef BOARD_HALMET
#if defined(HALMET_BLE_ONLY) && defined(BLE_API_ENABLED)

#include "GwLog.h"
#include <NimBLEDevice.h>
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <map>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// BLE scan / discovery diagnostic task.
//
// Runs as a NimBLE CENTRAL alongside the API task's peripheral server: it
// scans continuously, logs every advertiser it sees, and auto-connects to the
// discovery target so we can dump its GATT tree and watch characteristic
// values / notifications over the serial console.
//
// Target (identified via Linux BlueZ recon):
//   name contains "Battery", MAC 3c:ab:72:de:11:71 (Qinheng OUI),
//   advertises vendor service 0xfff0. RSSI at the laptop adapter was ~-80;
//   keep the monitor near the board for a stable link.
//
// Serial commands (115200, USB console):
//   connect [mac]   connect to target (or given MAC), dump GATT, read + notify
//   disc            disconnect
//   readall         re-read all readable characteristics
//   scan            restart the scan
//   status          print state
//   help            list commands
// ---------------------------------------------------------------------------

#define BLE_SCAN_TARGET_NAME "Battery"
#define BLE_SCAN_TARGET_SVC  "fff0"
#define BLE_SCAN_TARGET_MAC  "3c:ab:72:de:11:71"

static GwLog *g_logger = nullptr;
static NimBLEClient *g_client = nullptr;
static NimBLEScan *g_scan = nullptr;
static SemaphoreHandle_t g_targetMutex = nullptr;

static volatile bool g_wantConnect = false;
static volatile bool g_wantDisconnect = false;
static volatile bool g_wantReadAll = false;
static volatile bool g_targetSeen = false;
static volatile bool g_linkUp = false;
static volatile bool g_probed = false;

static char g_targetAddr[24] = BLE_SCAN_TARGET_MAC;
static uint8_t g_targetAddrType = BLE_ADDR_PUBLIC;
static uint32_t g_lastConnectTryMs = 0;
static uint32_t g_lastTargetLogMs = 0;
static std::map<std::string, uint32_t> g_seenDevices;

//===========================================================================
// helpers
//===========================================================================
static std::string toLower(std::string s) {
    for (size_t i = 0; i < s.size(); i++) {
        s[i] = (char)tolower((unsigned char)s[i]);
    }
    return s;
}

// hex + every plausible numeric interpretation, so a ~12 V reading is
// identifiable at a glance (u16 in 10 mV / mV, i16, f32, ...)
static void logBytes(const char *tag, const char *uuid, const uint8_t *d, size_t len) {
    Serial.printf("[%s] %s len=%u hex:", tag, uuid ? uuid : "?", (unsigned)len);
    for (size_t i = 0; i < len && i < 32; i++) Serial.printf(" %02x", d[i]);
    if (len > 32) Serial.printf(" ...(%u total)", (unsigned)len);
    Serial.print("\n           dec:");
    if (len >= 1) Serial.printf(" u8=%u", d[0]);
    if (len >= 2) {
        uint16_t u16 = (uint16_t)(d[0] | ((uint16_t)d[1] << 8));
        Serial.printf(" u16=%u i16=%d", (unsigned)u16, (int)(int16_t)u16);
    }
    if (len >= 4) {
        uint32_t u32 = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
                       ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
        float f32 = 0;
        memcpy(&f32, d, 4);
        Serial.printf(" u32=%u i32=%ld f32=%.3f",
                      (unsigned)u32, (long)(int32_t)u32, (double)f32);
    }
    Serial.print(" ascii:");
    for (size_t i = 0; i < len && i < 32; i++) {
        Serial.print((char)((d[i] >= 32 && d[i] < 127) ? d[i] : '.'));
    }
    Serial.println();
}

static void readChar(NimBLERemoteCharacteristic *chr) {
    if (!chr || !chr->canRead()) return;
    std::string uuid = chr->getUUID().toString();
    NimBLEAttValue v = chr->readValue();
    if (v.length() == 0) {
        Serial.printf("[read] %s -> (empty or read failed)\n", uuid.c_str());
        return;
    }
    logBytes("read", uuid.c_str(), v.data(), v.length());
}

// notify/indicate handler: matches NimBLERemoteCharacteristic::notify_callback
static void notifyHandler(NimBLERemoteCharacteristic *chr, uint8_t *data, size_t len, bool isNotify) {
    if (!chr || !data) return;
    logBytes(isNotify ? "notify" : "indic", chr->getUUID().toString().c_str(), data, len);
}

static void readAllChars() {
    if (!g_client || !g_client->isConnected()) return;
    const std::vector<NimBLERemoteService *> &svcs = g_client->getServices();
    for (size_t s = 0; s < svcs.size(); s++) {
        if (!svcs[s]) continue;
        const std::vector<NimBLERemoteCharacteristic *> &chrs = svcs[s]->getCharacteristics();
        for (size_t c = 0; c < chrs.size(); c++) readChar(chrs[c]);
    }
}

//===========================================================================
// GATT dump
//===========================================================================
static void dumpGatt() {
    if (!g_client || !g_client->isConnected()) return;
    Serial.printf("[gatt] ===== attribute dump =====\n");
    const std::vector<NimBLERemoteService *> &svcs = g_client->getServices();
    for (size_t s = 0; s < svcs.size(); s++) {
        NimBLERemoteService *svc = svcs[s];
        if (!svc) continue;
        Serial.printf("[gatt] SVC %s\n", svc->getUUID().toString().c_str());
        const std::vector<NimBLERemoteCharacteristic *> &chrs = svc->getCharacteristics();
        for (size_t c = 0; c < chrs.size(); c++) {
            NimBLERemoteCharacteristic *chr = chrs[c];
            if (!chr) continue;
            Serial.printf("[gatt]   CHR %s (r=%d w=%d wn=%d n=%d i=%d b=%d)\n",
                          chr->getUUID().toString().c_str(),
                          (int)chr->canRead(), (int)chr->canWrite(),
                          (int)chr->canWriteNoResponse(), (int)chr->canNotify(),
                          (int)chr->canIndicate(), (int)chr->canBroadcast());
            const std::vector<NimBLERemoteDescriptor *> &dscs = chr->getDescriptors();
            for (size_t d = 0; d < dscs.size(); d++) {
                if (dscs[d]) {
                    Serial.printf("[gatt]     DSC %s\n", dscs[d]->getUUID().toString().c_str());
                }
            }
            readChar(chr);
            if (chr->canNotify()) {
                Serial.printf("[gatt]     subscribe(notify) -> %d\n",
                              (int)chr->subscribe(true, notifyHandler, true));
            }
            if (chr->canIndicate()) {
                Serial.printf("[gatt]     subscribe(indicate) -> %d\n",
                              (int)chr->subscribe(false, notifyHandler, true));
            }
        }
    }
    Serial.printf("[gatt] ===== done - listening for notifications =====\n");
}

//===========================================================================
// protocol probe
//
// The device streams rotating 16-byte tokens on 0xfff4 and exposes a write
// channel (0xfff3) plus an HM-10-style bridge (0xfee0/0xfee1). Real battery
// data is presumably behind a command handshake, so we walk a list of
// candidate writes and log every readable characteristic after each step;
// 0xfff4 notifications keep flowing into the log and can be diffed on the
// host for structured (non-token) frames.
//===========================================================================
static NimBLERemoteCharacteristic* findChar(const char* uuid) {
    if (!g_client || !g_client->isConnected() || !uuid) return nullptr;
    const std::vector<NimBLERemoteService*> &svcs = g_client->getServices();
    for (size_t i = 0; i < svcs.size(); i++) {
        if (!svcs[i]) continue;
        NimBLERemoteCharacteristic* c = svcs[i]->getCharacteristic(uuid);
        if (c) return c;
    }
    return nullptr;
}

static void readCharByName(const char* uuid) {
    readChar(findChar(uuid));
}

static size_t parseHex(const char* s, uint8_t* out, size_t maxOut) {
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    size_t n = 0;
    while (*s && n < maxOut) {
        while (*s == ' ') s++;
        if (!*s) break;
        int hi = hv(*s++);
        if (hi < 0 || !*s) break;
        int lo = hv(*s++);
        if (lo < 0) break;
        out[n++] = (uint8_t)((hi << 4) | lo);
    }
    return n;
}

struct ProbeStep { const char* chr; const char* data; const char* note; };
static const ProbeStep kProbeSteps[] = {
    {"fff3", "01",       "cmd 0x01"},
    {"fff3", "02",       "cmd 0x02"},
    {"fff3", "03",       "cmd 0x03"},
    {"fff3", "04",       "cmd 0x04"},
    {"fff3", "ff",       "cmd 0xff"},
    {"fff3", "00",       "cmd 0x00"},
    {"fff3", "55aa",     "cmd 55aa"},
    {"fff3", "aa55",     "cmd aa55"},
    {"fff3", "0100",     "cmd 0100"},
    {"fff3", "ef01",     "cmd ef01"},
    {"fff1", "00",       "mode 0"},
    {"fff1", "02",       "mode 2"},
    {"fff1", "ff",       "mode ff"},
    {"fff1", "01",       "mode 1 (restore)"},
    {"fee1", "01",       "bridge 0x01"},
    {"fee1", "00",       "bridge 0x00"},
    {"fee1", "ff",       "bridge 0xff"},
    {"fee1", "4154",     "bridge 'AT'"},
    {"fee1", "30313233", "bridge '0123'"},
};

static void runProbe() {
    const size_t nsteps = sizeof(kProbeSteps) / sizeof(kProbeSteps[0]);
    Serial.printf("[probe] ===== starting %u-step probe =====\n", (unsigned)nsteps);
    for (size_t i = 0; i < nsteps; i++) {
        const ProbeStep& st = kProbeSteps[i];
        uint8_t buf[16];
        size_t len = parseHex(st.data, buf, sizeof(buf));
        NimBLERemoteCharacteristic* c = findChar(st.chr);
        Serial.printf("[probe] %2u: w %s <%s> (%s)\n",
                      (unsigned)i, st.chr, st.data, st.note);
        if (c && len > 0) {
            Serial.printf("[probe]      write -> %d\n", (int)c->writeValue(buf, len, true));
        } else {
            Serial.printf("[probe]      characteristic not found (c=%p len=%u)\n",
                          (void*)c, (unsigned)len);
        }
        vTaskDelay(pdMS_TO_TICKS(1200));
        readCharByName("fff1");
        readCharByName("fff2");
        readCharByName("fff5");
        readCharByName("fee1");
    }
    Serial.printf("[probe] ===== probe done, monitoring =====\n");
}

//===========================================================================
// connect / disconnect
//===========================================================================
class BattClientCb : public NimBLEClientCallbacks {
public:
    void onDisconnect(NimBLEClient *pClient, int reason) override {
        (void)pClient;
        Serial.printf("[batt] DISCONNECTED reason=%d - auto-reconnect armed\n", reason);
        g_linkUp = false;
    }
};

static void doConnect() {
    if (!g_client) {
        Serial.printf("[batt] ERROR: no client (central role unavailable?)\n");
        return;
    }
    if (g_client->isConnected()) {
        g_linkUp = true;
        return;
    }
    char addr[24];
    uint8_t addrType;
    if (g_targetMutex) xSemaphoreTake(g_targetMutex, pdMS_TO_TICKS(100));
    memcpy(addr, g_targetAddr, sizeof(addr));
    addr[sizeof(addr) - 1] = '\0';
    addrType = g_targetAddrType;
    if (g_targetMutex) xSemaphoreGive(g_targetMutex);

    g_lastConnectTryMs = millis();
    Serial.printf("[batt] connecting to %s (type=%u)...\n", addr, (unsigned)addrType);
    NimBLEAddress target(addr, addrType);
    bool ok = g_client->connect(target, true, false, true);
    Serial.printf("[batt] connect %s\n", ok ? "OK" : "FAILED");
    if (!ok) return;
    g_linkUp = true;
    if (!g_client->discoverAttributes()) {
        Serial.printf("[batt] discoverAttributes FAILED\n");
        g_client->disconnect();
        g_linkUp = false;
        return;
    }
    dumpGatt();
    // first connect per boot: run the protocol probe automatically (serial
    // input is unreliable here - the channel's serial receiver consumes
    // UART0 lines when receiveSerial is enabled - so the probe is autonomous)
    if (!g_probed) {
        g_probed = true;
        vTaskDelay(pdMS_TO_TICKS(2000));
        runProbe();
    }
}

//===========================================================================
// scan
//===========================================================================
class BattScanCb : public NimBLEScanCallbacks {
public:
    void onResult(const NimBLEAdvertisedDevice *adv) override {
        if (!adv) return;
        std::string addr = adv->getAddress().toString();
        std::string name = adv->getName();
        int rssi = adv->getRSSI();

        bool isTarget = (addr == BLE_SCAN_TARGET_MAC);
        if (!isTarget && !name.empty() &&
            name.find(BLE_SCAN_TARGET_NAME) != std::string::npos) {
            isTarget = true;
        }
        if (!isTarget && adv->haveServiceUUID()) {
            for (uint8_t i = 0; i < adv->getServiceUUIDCount(); i++) {
                if (toLower(adv->getServiceUUID(i).toString()).find(BLE_SCAN_TARGET_SVC)
                        != std::string::npos) {
                    isTarget = true;
                    break;
                }
            }
        }

        if (!isTarget) {
            // log each other advertiser once (noise control; also helps spot
            // the target if it ever changes address)
            auto it = g_seenDevices.find(addr);
            if (it == g_seenDevices.end()) {
                if (g_seenDevices.size() > 30) g_seenDevices.clear();
                g_seenDevices[addr] = millis();
                Serial.printf("[scan] %s rssi=%d name='%s'", addr.c_str(), rssi, name.c_str());
                for (uint8_t i = 0; i < adv->getServiceUUIDCount(); i++) {
                    Serial.printf(" svc=%s", adv->getServiceUUID(i).toString().c_str());
                }
                Serial.println();
            }
            return;
        }

        // target: capture identity for (re)connect, rate-limit the log
        if (g_targetMutex) xSemaphoreTake(g_targetMutex, pdMS_TO_TICKS(50));
        strncpy(g_targetAddr, addr.c_str(), sizeof(g_targetAddr) - 1);
        g_targetAddr[sizeof(g_targetAddr) - 1] = '\0';
        g_targetAddrType = adv->getAddressType();
        if (g_targetMutex) xSemaphoreGive(g_targetMutex);
        g_targetSeen = true;

        uint32_t now = millis();
        if (now - g_lastTargetLogMs < 3000) return;
        g_lastTargetLogMs = now;

        Serial.printf("[target] %s rssi=%d name='%s'", addr.c_str(), rssi, name.c_str());
        for (uint8_t i = 0; i < adv->getServiceUUIDCount(); i++) {
            Serial.printf(" svc=%s", adv->getServiceUUID(i).toString().c_str());
        }
        for (uint8_t i = 0; i < adv->getManufacturerDataCount(); i++) {
            std::string md = adv->getManufacturerData(i);
            Serial.printf(" mfg%d[%u]:", i, (unsigned)md.length());
            for (size_t j = 0; j < md.length() && j < 20; j++) {
                Serial.printf(" %02x", (uint8_t)md[j]);
            }
        }
        Serial.println();

        if (now - g_lastConnectTryMs > 15000) {
            g_wantConnect = true;
        }
    }
};

//===========================================================================
// serial commands + task
//===========================================================================
static void handleCmd(const String &line) {
    String cmd = line;
    cmd.trim();
    if (cmd.length() == 0) return;
    Serial.printf("[cmd] '%s'\n", cmd.c_str());

    if (cmd.startsWith("connect")) {
        String arg = cmd.substring(7);
        arg.trim();
        if (arg.length() > 0) {
            if (g_targetMutex) xSemaphoreTake(g_targetMutex, portMAX_DELAY);
            strncpy(g_targetAddr, arg.c_str(), sizeof(g_targetAddr) - 1);
            g_targetAddr[sizeof(g_targetAddr) - 1] = '\0';
            g_targetAddrType = BLE_ADDR_PUBLIC;
            if (g_targetMutex) xSemaphoreGive(g_targetMutex);
            Serial.printf("[cmd] target set to %s\n", g_targetAddr);
        }
        g_lastConnectTryMs = 0; // bypass cooldown for a manual connect
        g_wantConnect = true;
    } else if (cmd == "disc" || cmd.startsWith("disconnect")) {
        g_wantDisconnect = true;
    } else if (cmd == "readall") {
        g_wantReadAll = true;
    } else if (cmd == "probe") {
        runProbe();
    } else if (cmd.startsWith("w ")) {
        // w <chr> <hex bytes>   e.g.: w fff3 01 ff
        String rest = cmd.substring(2);
        rest.trim();
        int sp = rest.indexOf(' ');
        String chrName = (sp < 0) ? rest : rest.substring(0, sp);
        String hexs = (sp < 0) ? String("") : rest.substring(sp + 1);
        uint8_t buf[16];
        size_t len = parseHex(hexs.c_str(), buf, sizeof(buf));
        NimBLERemoteCharacteristic* c = findChar(chrName.c_str());
        Serial.printf("[cmd] w %s len=%u found=%d\n",
                      chrName.c_str(), (unsigned)len, (int)(c != nullptr));
        if (c && len > 0) {
            Serial.printf("[cmd] write -> %d\n", (int)c->writeValue(buf, len, true));
        }
    } else if (cmd.startsWith("r ")) {
        String chrName = cmd.substring(2);
        chrName.trim();
        readCharByName(chrName.c_str());
    } else if (cmd == "scan") {
        if (g_scan) {
            g_scan->stop();
            g_scan->start(0, true);
            Serial.printf("[cmd] scan restarted\n");
        }
    } else if (cmd == "status") {
        Serial.printf("[status] link=%d targetSeen=%d scanning=%d target=%s/%u heap=%u\n",
                      (int)g_linkUp, (int)g_targetSeen,
                      g_scan ? (int)g_scan->isScanning() : -1,
                      g_targetAddr, (unsigned)g_targetAddrType,
                      (unsigned)ESP.getFreeHeap());
    } else if (cmd == "help") {
        Serial.printf("[help] commands: connect [mac] | disc | readall | probe | scan | status | w <chr> <hex> | r <chr>\n");
    } else {
        Serial.printf("[cmd] unknown - try 'help'\n");
    }
}

static void battScanTask(GwApi *api) {
    (void)api;
    Serial.printf("\n[batt] === BLE scan/discovery diagnostic up ===\n");
    Serial.printf("[batt] target: name~'%s' or svc=%s or mac=%s\n",
                  BLE_SCAN_TARGET_NAME, BLE_SCAN_TARGET_SVC, BLE_SCAN_TARGET_MAC);
    Serial.printf("[batt] serial commands: connect [mac] | disc | readall | probe | scan | status | w/r | help\n");
    Serial.printf("[batt] NOTE: serial commands need UART0 free - the channel's\n");
    Serial.printf("[batt] serial receiver consumes them when receiveSerial is on.\n");

    g_targetMutex = xSemaphoreCreateMutex();

    g_client = NimBLEDevice::createClient();
    if (g_client) {
        g_client->setClientCallbacks(new BattClientCb());
    } else {
        Serial.printf("[batt] ERROR: createClient() failed - is the central role enabled?\n");
    }

    g_scan = NimBLEDevice::getScan();
    if (g_scan) {
        g_scan->setActiveScan(true);
        g_scan->setScanCallbacks(new BattScanCb(), true /* duplicates */);
        g_scan->start(0, true /* continue */);
        Serial.printf("[batt] scanning...\n");
    } else {
        Serial.printf("[batt] ERROR: getScan() failed - is the observer role enabled?\n");
    }

    String lineBuf;
    for (;;) {
        while (Serial.available() > 0) {
            char c = (char)Serial.read();
            if (c == '\n' || c == '\r') {
                if (lineBuf.length() > 0) {
                    handleCmd(lineBuf);
                    lineBuf = "";
                }
            } else if (lineBuf.length() < 60) {
                lineBuf += c;
            }
        }

        if (g_wantConnect) {
            g_wantConnect = false;
            doConnect();
        }
        if (g_wantDisconnect) {
            g_wantDisconnect = false;
            if (g_client && g_client->isConnected()) {
                g_client->disconnect();
            }
            g_linkUp = false;
        }
        if (g_wantReadAll) {
            g_wantReadAll = false;
            readAllChars();
        }
        if (g_client && g_linkUp && !g_client->isConnected()) {
            g_linkUp = false; // catch drops seen outside the callback
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void halmetBleScanInit(GwApi *api) {
    g_logger = api->getLogger();
    if (!api->addUserTask(battScanTask, "halmetBleScan", 8192)) {
        if (g_logger) {
            g_logger->logDebug(GwLog::ERROR, "BLE scan: failed to create task");
        }
    }
}

#endif
#endif