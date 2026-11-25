#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>

#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

#include "mbedtls/base64.h"
#include <Update.h>
#include "esp_ota_ops.h"
#include <time.h>
#include "esp_wifi.h"
#include "esp_log.h"


// =======================================================
// Memory protection (v0.7.5)
//
// Every crash seen on hardware from v0.7.1 to v0.7.4 was the same one. Free
// memory hit zero for a moment while a burst of network traffic was queued
// (mDNS announcements from other devices on the LAN). The mDNS code tried to
// log "out of memory", that first log message needed a lock which could not
// be created without memory, and the system aborted.
//
// 1. Wi-Fi may hold at most WIFI_RX_BUFFER_LIMIT received frames at once
//    (the Arduino core sets 32). Frames beyond that are dropped by the radio
//    driver; a burst can no longer take tens of kilobytes. This needs the
//    link option -Wl,--wrap=esp_wifi_init, which build_installer.py passes.
//    Built without it, the limit simply isn't applied.
// 2. warmUpLogging() in setup() creates the logging locks while memory is
//    plentiful, so a later "out of memory" message is printed, not fatal.
// =======================================================

const int WIFI_RX_BUFFER_LIMIT = 12;
static int wifiRxBufferLimit = 0;  // 0 = not applied; reported by /diag

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* config) __attribute__((weak));

extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) {
  wifi_init_config_t limited = *config;
  limited.dynamic_rx_buf_num = WIFI_RX_BUFFER_LIMIT;
  wifiRxBufferLimit = WIFI_RX_BUFFER_LIMIT;
  return __real_esp_wifi_init(&limited);
}

void warmUpLogging() {
  printf("\n");  // the C library's output stream and the serial port's write lock
  fflush(stdout);
  esp_log_write(ESP_LOG_ERROR, "bridge", "\n");  // the same path ESP-IDF's own messages take
}

// =======================================================
// Firmware version
// =======================================================

#define FW_VERSION "v0.7.8"


// =======================================================
// Provisioning (v0.6.0)
//
// Provisioning mode runs when no Wi-Fi is saved, or when "TTPROVISION"
// arrives on USB serial within 3 s of reset. In provisioning mode nothing
// else runs (no Bluetooth, HTTP or mDNS), so serial answers immediately.
//
//   Bridge prints        TTREADY                 every 2 s while waiting
//   Installer sends      TTSCAN                  (optional)
//   Bridge prints        TTSCAN_BEGIN / TTNET|<rssi>|<secure 0/1>|<ssid> / TTSCAN_END
//   Installer sends      TTCONFIG <name> <ssid> <password>
//                        each field base64; an empty password is "-"
//   Bridge prints        TTWIFI_CONNECTING
//                        then either
//                        TTWIFI_FAILED:<WRONG_PASSWORD|NETWORK_NOT_FOUND|TIMEOUT|OTHER>
//                          (nothing saved; still in provisioning mode)
//                        or
//                        TTWIFI_CONNECTED ip=<ip> hostname=<hostname>
//                        TTSAVED  (saved to NVS and read back)
//
// After TTSAVED the bridge starts HTTP, mDNS and the InSight Bluetooth code.
// Other commands, in any mode: TTSTATUS, TTSCAN, TTHELP;
// normal mode also: TTCLEAR, TTDEBUG ON, TTDEBUG OFF.
// =======================================================

Preferences preferences;

String wifiSSID;
String wifiPassword;
String bridgeName = "InSight Pro Bridge";
String bridgeHostname = "insight-pro-bridge";

bool wifiConfigured = false;
bool provisioningMode = false;
bool mdnsStarted = false;
bool webServerConfigured = false;
bool webServerStarted = false;
bool serialTelemetryDebug = false;
unsigned long lastWiFiAttempt = 0;

String serialLine;
bool lastCharWasCR = false;

volatile uint16_t lastDisconnectReason = 0;
volatile uint8_t disconnectCount = 0;

String sanitizeHostname(const String& input) {
  String out;
  out.reserve(32);

  for (size_t i = 0; i < input.length() && out.length() < 32; i++) {
    char c = input[i];
    if ((c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9')) {
      out += (char)tolower(c);
    } else if ((c == ' ' || c == '-' || c == '_') && out.length() > 0 && out[out.length() - 1] != '-') {
      out += '-';
    }
  }

  while (out.endsWith("-")) out.remove(out.length() - 1);
  if (out.length() == 0) out = "insight-bridge";
  return out;
}

void loadProvisioning() {
  preferences.begin("tt-insight", true);
  wifiSSID = preferences.getString("ssid", "");
  wifiPassword = preferences.getString("pass", "");
  bridgeName = preferences.getString("name", "InSight Pro Bridge");
  preferences.end();

  bridgeHostname = sanitizeHostname(bridgeName);
  wifiConfigured = wifiSSID.length() > 0;
}

// Write, then read back and compare.
bool saveProvisioningVerified(const String& name, const String& ssid, const String& password) {
  preferences.begin("tt-insight", false);
  preferences.putString("name", name);
  preferences.putString("ssid", ssid);
  preferences.putString("pass", password);
  preferences.end();

  preferences.begin("tt-insight", true);
  bool ok = preferences.getString("name", "") == name &&
            preferences.getString("ssid", "") == ssid &&
            preferences.getString("pass", "") == password;
  preferences.end();
  return ok;
}

void clearProvisioning() {
  preferences.begin("tt-insight", false);
  preferences.clear();
  preferences.end();
}

void printProvisionStatus() {
  Serial.println();
  Serial.println("TTSTATUS");
  Serial.print("firmware=");
  Serial.println(FW_VERSION);
  Serial.print("mode=");
  Serial.println(provisioningMode ? "provisioning" : "normal");
  Serial.print("name=");
  Serial.println(bridgeName);
  Serial.print("hostname=");
  Serial.println(bridgeHostname);
  Serial.print("wifiConfigured=");
  Serial.println(wifiConfigured ? "true" : "false");
  Serial.print("wifiConnected=");
  Serial.println(WiFi.status() == WL_CONNECTED ? "true" : "false");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("ip=");
    Serial.println(WiFi.localIP());
  }
  Serial.print("serialTelemetryDebug=");
  Serial.println(serialTelemetryDebug ? "true" : "false");
  Serial.print("heapFree=");
  Serial.println((int)ESP.getFreeHeap());
  Serial.print("heapLargest=");
  Serial.println((int)ESP.getMaxAllocHeap());
  Serial.println("TTSTATUS_END");
}

// v0.6.1: heap figures in the log and TTSTATUS, to confirm Bluetooth has room.
void printHeap(const char* stage) {
  Serial.print("Heap after ");
  Serial.print(stage);
  Serial.print(": free=");
  Serial.print((int)ESP.getFreeHeap());
  Serial.print(" largest=");
  Serial.print((int)ESP.getMaxAllocHeap());
  Serial.print(" lowest=");  // v0.7.3: lowest free memory since start-up
  Serial.println((int)ESP.getMinFreeHeap());
}

void printHelp() {
  Serial.println("Commands: TTSTATUS, TTSCAN, TTCONFIG <name> <ssid> <password> (base64; empty password \"-\"),");
  Serial.println("          TTCLEAR, TTDEBUG ON, TTDEBUG OFF, TTOTARESET, TTHELP.");
  Serial.println("To re-provision: reset, then send TTPROVISION within 3 s.");
}

// Accepts CR, LF or CRLF line endings (terminals send CR; scripts send LF).
bool readSerialLine(String& out) {
  while (Serial.available()) {
    char c = (char)Serial.read();

    if (c == '\n' && lastCharWasCR) {
      lastCharWasCR = false;
      continue;
    }

    if (c == '\r' || c == '\n') {
      lastCharWasCR = (c == '\r');
      out = serialLine;
      serialLine = "";
      return true;
    }

    lastCharWasCR = false;
    if (serialLine.length() < 400) {
      serialLine += c;
    }
  }
  return false;
}

void scanWiFiNetworks() {
  Serial.println("TTSCAN_BEGIN");

  // A freshly erased bridge has never started Wi-Fi; scanning needs STA mode.
  if (WiFi.getMode() == WIFI_OFF) {
    WiFi.mode(WIFI_STA);
    delay(100);
  }

  int count = WiFi.scanNetworks(false, false);
  if (count < 0) {
    Serial.println("TTERROR:SCAN_FAILED");
    Serial.println("TTSCAN_END");
    return;
  }

  for (int i = 0; i < count; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;  // hidden network
    ssid.replace("\r", " ");
    ssid.replace("\n", " ");
    Serial.print("TTNET|");
    Serial.print(WiFi.RSSI(i));
    Serial.print("|");
    Serial.print(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "0" : "1");
    Serial.print("|");
    Serial.println(ssid);
  }

  WiFi.scanDelete();
  Serial.println("TTSCAN_END");
}

// ---------- TTCONFIG ----------

bool base64Field(const String& in, String& out, size_t maxLen) {
  out = "";
  if (in == "-") return true;  // empty value
  unsigned char buf[96];
  size_t len = 0;
  if (mbedtls_base64_decode(buf, sizeof(buf), &len,
                            (const unsigned char*)in.c_str(), in.length()) != 0) {
    return false;
  }
  if (len > maxLen) return false;
  out.reserve(len);
  for (size_t i = 0; i < len; i++) {
    if (buf[i] == 0) return false;
    out += (char)buf[i];
  }
  return true;
}

bool validName(const String& s) {
  if (s.length() == 0 || s.length() > 64) return false;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') return false;
  }
  return true;
}

void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    lastDisconnectReason = info.wifi_sta_disconnected.reason;
    if (disconnectCount < 255) disconnectCount++;
  }
}

const char* wifiFailureName(uint16_t reason) {
  switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "WRONG_PASSWORD";
    case WIFI_REASON_NO_AP_FOUND:
      return "NETWORK_NOT_FOUND";
    case 0:
      return "TIMEOUT";
  }
  // 210-212: "no AP found" variants added in ESP-IDF 5.
  if (reason >= 210 && reason <= 212) return "NETWORK_NOT_FOUND";
  return "OTHER";
}

// Joins the network without saving anything. Gives up after 20 s, or
// sooner if the router rejects the join three times.
bool tryJoinWiFi(const String& ssid, const String& password, String& failure) {
  lastDisconnectReason = 0;
  disconnectCount = 0;

  // v0.7.8: keep the radio on. disconnect(true) shut Wi-Fi down after the network scan, and starting it
  // again failed quietly once Bluetooth held its memory, so the join never began ("didn't answer in time").
  WiFi.disconnect(false, false);
  delay(100);
  WiFi.setHostname(bridgeHostname.c_str());  // must precede mode()/begin()
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());

  unsigned long start = millis();
  while (millis() - start < 20000) {
    if (WiFi.status() == WL_CONNECTED) return true;
    if (disconnectCount >= 3) break;
    delay(100);
  }

  failure = wifiFailureName(lastDisconnectReason);
  WiFi.disconnect(false, false);
  return false;
}

// Returns true once Wi-Fi is connected and the settings are saved.
bool handleConfigCommand(const String& line) {
  // "TTCONFIG <name> <ssid> <password>"
  String fields[3];
  int count = 0;
  int pos = 8;  // after "TTCONFIG"
  while (count < 3) {
    while (pos < (int)line.length() && line[pos] == ' ') pos++;
    if (pos >= (int)line.length()) break;
    int end = line.indexOf(' ', pos);
    if (end < 0) end = line.length();
    fields[count++] = line.substring(pos, end);
    pos = end;
  }
  if (count != 3) {
    Serial.println("TTERROR:BAD_FORMAT");
    return false;
  }

  String name, ssid, password;
  if (!base64Field(fields[0], name, 64) || !validName(name)) {
    Serial.println("TTERROR:BAD_NAME");
    return false;
  }
  if (!base64Field(fields[1], ssid, 32) || ssid.length() == 0) {
    Serial.println("TTERROR:BAD_SSID");
    return false;
  }
  if (!base64Field(fields[2], password, 63) ||
      (password.length() > 0 && password.length() < 8)) {
    Serial.println("TTERROR:BAD_PASSWORD");
    return false;
  }

  bridgeName = name;
  bridgeHostname = sanitizeHostname(name);

  Serial.println("TTWIFI_CONNECTING");
  String failure;
  if (!tryJoinWiFi(ssid, password, failure)) {
    loadProvisioning();  // restore whatever was saved before
    Serial.print("TTWIFI_FAILED:");
    Serial.println(failure);
    return false;
  }

  if (!saveProvisioningVerified(name, ssid, password)) {
    WiFi.disconnect(true, false);
    loadProvisioning();
    Serial.println("TTERROR:NVS_VERIFY");
    return false;
  }

  wifiSSID = ssid;
  wifiPassword = password;
  wifiConfigured = true;

  Serial.print("TTWIFI_CONNECTED ip=");
  Serial.print(WiFi.localIP());
  Serial.print(" hostname=");
  Serial.println(bridgeHostname);
  Serial.println("TTSAVED");
  return true;
}

// ---------- Modes ----------

// Called first in setup(). Gives the installer 3 s to ask for provisioning.
bool provisioningRequestedAtBoot() {
  String line;
  unsigned long start = millis();
  while (millis() - start < 3000) {
    if (readSerialLine(line)) {
      line.trim();
      if (line.equalsIgnoreCase("TTPROVISION")) return true;
    }
    delay(5);
  }
  return false;
}

// Blocks until Wi-Fi is connected and saved. Nothing else runs meanwhile.
void runProvisioningMode() {
  provisioningMode = true;
  Serial.println("Provisioning mode: waiting for setup over USB serial.");
  printHelp();

  String line;
  unsigned long lastReady = 0;

  while (true) {
    if (millis() - lastReady >= 2000) {
      lastReady = millis();
      Serial.println("TTREADY");
    }

    if (!readSerialLine(line)) {
      delay(10);
      continue;
    }
    line.trim();
    if (line.length() == 0) continue;

    if (line.equalsIgnoreCase("TTPROVISION")) {
      continue;  // repeats sent while the installer caught the boot window
    } else if (line.equalsIgnoreCase("TTSTATUS")) {
      printProvisionStatus();
    } else if (line.equalsIgnoreCase("TTSCAN")) {
      scanWiFiNetworks();
    } else if (line.equalsIgnoreCase("TTHELP")) {
      printHelp();
    } else if (line.startsWith("TTCONFIG ") || line.startsWith("ttconfig ")) {
      if (handleConfigCommand(line)) {
        provisioningMode = false;
        return;
      }
    } else {
      Serial.println("TTERROR:UNKNOWN_COMMAND");
    }
  }
}

// Normal mode: diagnostics only. Setup happens in provisioning mode.
void handleSerialCommands() {
  String line;
  while (readSerialLine(line)) {
    line.trim();
    if (line.length() == 0) continue;

    if (line.equalsIgnoreCase("TTSTATUS")) {
      printProvisionStatus();
    } else if (line.equalsIgnoreCase("TTSCAN")) {
      scanWiFiNetworks();
    } else if (line.equalsIgnoreCase("TTCLEAR")) {
      clearProvisioning();
      Serial.println("TTCLEARED");
      Serial.flush();
      delay(200);
      ESP.restart();  // comes back up in provisioning mode
    } else if (line.equalsIgnoreCase("TTDEBUG ON")) {
      serialTelemetryDebug = true;
      Serial.println("TTDEBUG=ON");
    } else if (line.equalsIgnoreCase("TTDEBUG OFF")) {
      serialTelemetryDebug = false;
      Serial.println("TTDEBUG=OFF");
    } else if (line.equalsIgnoreCase("TTOTARESET")) {
      // v0.7.6: forgets the /update password so a new one can be set.
      preferences.begin("tt-insight", false);
      preferences.remove("otapass");
      preferences.end();
      Serial.println("TTOTARESET_DONE");
    } else if (line.equalsIgnoreCase("TTHELP")) {
      printHelp();
    } else if (line.equalsIgnoreCase("TTPROVISION")) {
      Serial.println("TTERROR:RESET_FIRST (send TTPROVISION within 3 s of reset)");
    } else if (line.startsWith("TTCONFIG") || line.startsWith("ttconfig")) {
      Serial.println("TTERROR:NOT_PROVISIONING (reset, then send TTPROVISION within 3 s)");
    }
  }
}


// =======================================================
// HTTP server
// =======================================================

WebServer server(80);


// =======================================================
// InSight Pro BLE identifiers
// =======================================================

static BLEUUID advertisedInsightUUID(
  "69d6d6d1-485d-4202-9f4f-7d6869c5e04a"
);

static BLEUUID telemetryServiceUUID(
  "00000406-0000-1000-8000-00805f9b34fb"
);

static BLEUUID telemetryCharacteristicUUID(
  "b0a09080-7060-5040-3020-10ffeeddcc02"
);


// =======================================================
// BLE state (v0.7.0, reworked in v0.7.2)
//
// One task (insightTask) owns the whole Bluetooth lifecycle. Callbacks that
// run on the Bluetooth stack's own task only set flags and copy bytes; they
// never create or delete objects.
//
// v0.7.2: the BLE library is used to scan, connect and disconnect. Finding
// the telemetry characteristic, reading it and subscribing to it are done
// with the Bluetooth stack's own calls. The library's way builds an object
// for every service, and for every characteristic and descriptor of the
// telemetry service. On the InSight that used about 38 KB and left 24 KB
// free, which is not enough: v0.7.1 ran out of memory after connecting.
// =======================================================

static BLEClient* insightClient = nullptr;  // created once, reused for every connection

// The characteristic the bridge reads and listens to. 0 = none.
static volatile uint16_t telemetryHandleInUse = 0;
static volatile bool telemetryReadable = false;

// v0.7.4: where the InSight's tile list lives. It starts as characteristic
// CC02. If an InSight update moves the list, the bridge searches for it and
// saves the new place here and in flash, so later connections go straight to it.
static const char DEFAULT_TILE_LIST_UUID[] = "b0a09080-7060-5040-3020-10ffeeddcc02";
static char tileListUuid[37] = "b0a09080-7060-5040-3020-10ffeeddcc02";
static volatile bool telemetryPollOnly = false;   // the characteristic in use cannot notify
static volatile bool readLooksLikeTiles = false;  // verdict on the latest read, set by the Bluetooth task

// Set when the InSight leaves a read unanswered. The stack sends one request
// at a time, so an unanswered read holds up the subscription behind it. From
// then on the bridge skips reads and relies on notifications.
static bool readsGoUnanswered = false;

const int MAX_SUBSCRIPTIONS = 5;  // the Bluetooth stack accepts no more than this

// Names (UUIDs) of the characteristics in use, for /raw. Slots 0-4 are
// subscriptions; the last slot is the read in progress. Written by insightTask
// before a request is sent, read by the Bluetooth task when the answer arrives.
struct WatchedCharacteristic {
  uint16_t handle;
  char uuid[37];
};
const int READ_SLOT = MAX_SUBSCRIPTIONS;
static WatchedCharacteristic watched[MAX_SUBSCRIPTIONS + 1];

// Answers to requests, set by the Bluetooth task and awaited by insightTask.
static volatile bool discoveryDone = false;
static volatile bool readDone = false;
static volatile bool registerDone = false;
static volatile bool writeDone = false;
static volatile int discoveryStatus = -1;
static volatile int readStatus = -1;
static volatile int registerStatus = -1;
static volatile int writeStatus = -1;
static volatile uint16_t pendingReadHandle = 0;      // 0 = not waiting
static volatile uint16_t pendingRegisterHandle = 0;
static volatile uint16_t pendingWriteHandle = 0;

const unsigned long DISCOVERY_TIMEOUT_MS = 60000;

// /dump (v0.7.3): one characteristic at a time. The web page handler (loop
// task) asks for the next one; insightTask reads it; the Bluetooth task
// copies the answer here. Nothing is stored beyond this one entry.
const size_t DUMP_MAX_BYTES = 520;
struct DumpEntry {
  bool exists;      // false: past the end of the list
  bool attempted;   // a read was sent
  bool answered;    // the InSight replied
  int status;       // GATT status of the reply (0 = OK)
  uint16_t handle;
  uint8_t properties;
  uint16_t length;
  char uuid[37];
  char service[37];
  uint8_t data[DUMP_MAX_BYTES];
};
static DumpEntry dumpEntry;
static volatile bool dumpWanted = false;   // loop task -> insightTask: next entry, please
static volatile bool dumpRestart = false;  // start again from the first characteristic
static volatile bool dumpDone = false;     // insightTask -> loop task: dumpEntry is ready
static volatile uint16_t dumpReadHandle = 0;

// Lowest free memory since start-up, as it stood when the InSight connected.
// /diag compares it with the figure now: lower now means the low point came
// while connected.
static volatile uint32_t heapLowestAtConnect = 0;
const unsigned long READ_TIMEOUT_MS = 10000;
const unsigned long SUBSCRIBE_TIMEOUT_MS = 10000;

static volatile bool linkUp = false;     // GATT link is open
static volatile bool connected = false;  // link open and subscribed (reported as insightConnected)
static bool telemetryIdentityConfirmed = false;
static bool primaryCharacteristicFound = false;

// Scan result, handed from the scan callback to insightTask.
static volatile bool insightFound = false;
static esp_bd_addr_t foundAddress = {0};
static volatile uint8_t foundAddressType = 0;
static volatile int foundRSSI = 0;
static volatile bool foundFingerprint = false;

// Scan in short windows instead of one endless scan. An endless scan reports
// each device once and remembers every device it hears, so a single missed
// report left the bridge searching forever, and memory grew while it searched.
const uint32_t SCAN_WINDOW_SECONDS = 10;
const uint16_t SCAN_INTERVAL_MS = 160;  // radio listens for Bluetooth 80 of every
const uint16_t SCAN_WINDOW_MS = 80;     // 160 ms, leaving the rest for Wi-Fi
const uint32_t CONNECT_TIMEOUT_MS = 20000;

// Bluetooth link timing, requested once the link is up (unchanged from
// v0.6.4). A relaxed interval leaves air time for Wi-Fi: both share one radio.
const uint16_t CONN_INTERVAL_MIN = 80;          // x 1.25 ms = 100 ms
const uint16_t CONN_INTERVAL_MAX = 160;         // x 1.25 ms = 200 ms
const uint16_t CONN_SUPERVISION_TIMEOUT = 600;  // x 10 ms = 6 s

// Data watchdog: if the InSight goes quiet while the link looks fine, first
// read the value directly, then reconnect.
const unsigned long PROBE_AFTER_SILENCE_MS = 60000;
const unsigned long PROBE_EVERY_MS = 30000;
const unsigned long STALE_BASE_MS = 150000;   // reconnect after 2.5 min of silence...
const unsigned long STALE_MAX_MS = 1800000;   // ...backing off to every 30 min
const unsigned long BLE_TASK_STALL_MS = 120000;
const uint8_t RESTART_AFTER_CONNECT_FAILURES = 6;


// =======================================================
// Diagnostics (v0.7.0), served at /diag
// =======================================================

struct BridgeDiagnostics {
  volatile uint32_t scans;
  volatile uint32_t connectAttempts;
  volatile uint32_t connectFailures;
  volatile uint32_t connects;
  volatile uint32_t disconnects;
  volatile uint32_t staleRecoveries;
  volatile uint32_t notifications;
  volatile uint32_t telemetryPayloads;
  volatile uint32_t probeReads;
  volatile uint32_t wifiReconnects;
  volatile uint32_t httpRequests;
  volatile uint16_t lastDisconnectReason;
  volatile float connIntervalMs;
  volatile unsigned long connectedAt;
  volatile unsigned long lastDisconnectAt;
  volatile unsigned long lastNotifyAt;
  volatile unsigned long taskHeartbeatAt;
  volatile uint16_t telemetryHandle;
  const char* volatile state;
};

static BridgeDiagnostics diag = {};

// Counters are written by one task and read by another.
static inline void bump(volatile uint32_t& counter) {
  counter = counter + 1;
}
static char telemetrySourceUUID[37] = "";
static volatile uint8_t consecutiveStaleRecoveries = 0;
static unsigned long lastProbeAt = 0;
static bool bleTaskStarted = false;
static TaskHandle_t insightTaskHandle = nullptr;

// Survives a restart (not a power cycle), so /diag can say why the bridge restarted.
struct PersistedInfo {
  uint32_t magic;
  uint32_t bootCount;
  char restartReason[24];
};
const uint32_t PERSISTED_MAGIC = 0x54544231;
RTC_NOINIT_ATTR PersistedInfo persisted;
static char previousRestartReason[24] = "";

void restartBridge(const char* reason) {
  strlcpy(persisted.restartReason, reason, sizeof(persisted.restartReason));
  Serial.println();
  Serial.print("Restarting the bridge: ");
  Serial.println(reason);
  Serial.flush();
  delay(200);
  ESP.restart();
}


// =======================================================
// Raw capture (v0.7.0), served at /gatt and /raw
//
// Keeps the latest payload from each characteristic the bridge listens to,
// and lists the InSight's GATT table when /gatt is opened (v0.7.1: on
// request, not on every connection), so a change in the InSight's firmware
// can be mapped without extra tools.
// =======================================================

const size_t CAPTURE_SLOTS = 5;  // v0.7.6: one per subscription (the stack allows 5)
const size_t CAPTURE_MAX_BYTES = 520;

struct CapturedPayload {
  bool used;
  bool isNotify;
  uint16_t handle;
  uint16_t length;
  uint32_t count;
  unsigned long at;
  char uuid[37];
  uint8_t data[CAPTURE_MAX_BYTES];
};

static CapturedPayload captures[CAPTURE_SLOTS];
static String gattTable;                          // guarded by captureMutex
static SemaphoreHandle_t captureMutex = nullptr;  // guards captures[] and gattTable

// /gatt (loop task) asks; insightTask, which owns the Bluetooth link, answers.
static volatile bool gattTableRequested = false;
static volatile bool gattTableReady = false;

// Limits for /gatt. The InSight has many characteristics, and free memory is
// what runs out first on this board.
const size_t GATT_TABLE_MAX_CHARS = 10000;
const uint32_t GATT_TABLE_MIN_FREE_HEAP = 24000;  // leave /gatt alone below this
const uint16_t MAX_GATT_SERVICES = 64;
const uint16_t MAX_GATT_CHARACTERISTICS = 128;    // per service
const uint16_t MAX_GATT_DESCRIPTORS = 16;         // per characteristic

void clearCaptures() {
  if (captureMutex == nullptr || xSemaphoreTake(captureMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
  for (size_t i = 0; i < CAPTURE_SLOTS; i++) captures[i].used = false;
  xSemaphoreGive(captureMutex);
}

const char* watchedUuid(uint16_t handle) {
  for (int i = 0; i <= MAX_SUBSCRIPTIONS; i++) {
    if (watched[i].handle == handle && handle != 0) return watched[i].uuid;
  }
  return "unknown";
}

// Called from the Bluetooth stack's task. waitTicks is 0 for notifications so
// that task is never held up.
void capturePayload(uint16_t handle, const uint8_t* data, size_t length, bool isNotify, TickType_t waitTicks) {
  if (handle == 0 || captureMutex == nullptr) return;
  if (xSemaphoreTake(captureMutex, waitTicks) != pdTRUE) return;

  CapturedPayload* slot = nullptr;
  for (size_t i = 0; i < CAPTURE_SLOTS && slot == nullptr; i++) {
    if (captures[i].used && captures[i].handle == handle && captures[i].isNotify == isNotify) slot = &captures[i];
  }
  if (slot == nullptr) {
    slot = &captures[0];
    for (size_t i = 0; i < CAPTURE_SLOTS; i++) {
      if (!captures[i].used) { slot = &captures[i]; break; }
      if (captures[i].at < slot->at) slot = &captures[i];
    }
    slot->used = true;
    slot->handle = handle;
    slot->isNotify = isNotify;
    slot->count = 0;
    strlcpy(slot->uuid, watchedUuid(handle), sizeof(slot->uuid));
  }

  slot->length = (uint16_t)(length > CAPTURE_MAX_BYTES ? CAPTURE_MAX_BYTES : length);
  memcpy(slot->data, data, slot->length);
  slot->at = millis();
  slot->count++;

  xSemaphoreGive(captureMutex);
}


// =======================================================
// Notify log (v0.7.6), served at /notify
//
// The InSight firmware 2026.11.12 update removed the plain-text tile list.
// To find where the readings went, the bridge keeps a short history of every
// notification it receives. A packet identical to the last one from the same
// characteristic only bumps that entry's repeat count, so a chatty
// characteristic cannot push the others out.
// =======================================================

const size_t NOTIFY_LOG_ENTRIES = 16;  // kept small: free memory is tight while connected
const size_t NOTIFY_LOG_MAX_BYTES = 80;  // the 77-byte block fits whole

struct NotifyLogEntry {
  bool used;
  uint16_t handle;
  uint16_t length;      // bytes kept (at most NOTIFY_LOG_MAX_BYTES)
  uint16_t fullLength;  // bytes received
  uint32_t repeats;     // identical packets after the first
  unsigned long firstAt;
  unsigned long lastAt;
  time_t wallFirst;     // 0 if the clock was not set yet
  time_t wallLast;
  uint8_t data[NOTIFY_LOG_MAX_BYTES];
};

static NotifyLogEntry notifyLog[NOTIFY_LOG_ENTRIES];  // guarded by captureMutex
static size_t notifyLogNext = 0;                       // where the next new entry goes
static volatile uint32_t notifyLogTotal = 0;

time_t wallClockNow() {
  time_t now = time(nullptr);
  return now > 1700000000 ? now : 0;  // before NTP sync the clock reads 1970
}

// Called from the Bluetooth stack's task; never waits for the lock.
void logNotification(uint16_t handle, const uint8_t* data, size_t length) {
  if (captureMutex == nullptr || xSemaphoreTake(captureMutex, 0) != pdTRUE) return;
  notifyLogTotal = notifyLogTotal + 1;
  size_t kept = length > NOTIFY_LOG_MAX_BYTES ? NOTIFY_LOG_MAX_BYTES : length;
  unsigned long now = millis();

  // Newest entry from this characteristic: same bytes means a repeat.
  for (size_t k = 1; k <= NOTIFY_LOG_ENTRIES; k++) {
    NotifyLogEntry& e = notifyLog[(notifyLogNext + NOTIFY_LOG_ENTRIES - k) % NOTIFY_LOG_ENTRIES];
    if (!e.used || e.handle != handle) continue;
    if (e.fullLength == length && e.length == kept && memcmp(e.data, data, kept) == 0) {
      e.repeats++;
      e.lastAt = now;
      e.wallLast = wallClockNow();
      xSemaphoreGive(captureMutex);
      return;
    }
    break;
  }

  NotifyLogEntry& e = notifyLog[notifyLogNext];
  notifyLogNext = (notifyLogNext + 1) % NOTIFY_LOG_ENTRIES;
  e.used = true;
  e.handle = handle;
  e.length = (uint16_t)kept;
  e.fullLength = (uint16_t)length;
  e.repeats = 0;
  e.firstAt = now;
  e.lastAt = now;
  e.wallFirst = wallClockNow();
  e.wallLast = e.wallFirst;
  memcpy(e.data, data, kept);
  xSemaphoreGive(captureMutex);
}

void clearNotifyLog() {
  if (captureMutex == nullptr || xSemaphoreTake(captureMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
  for (size_t i = 0; i < NOTIFY_LOG_ENTRIES; i++) notifyLog[i].used = false;
  notifyLogNext = 0;
  notifyLogTotal = 0;
  xSemaphoreGive(captureMutex);
}


// =======================================================
// Remote update (v0.7.6), served at /update
//
// Needs a partition table with two app slots (Minimal SPIFFS: 1.9 MB each),
// set in build_installer.py. The new firmware goes into the spare slot and
// the bridge restarts into it. Until the new firmware has run with Wi-Fi and
// the web server up for a minute, it is on probation: if it restarts before
// then, the bootloader goes back to the previous firmware.
// =======================================================

static volatile bool otaInProgress = false;
// v0.7.8: Update.begin() needs one free 4 KB block. With Bluetooth and Wi-Fi running the heap is fragmented
// and that block is often missing, so begin() failed with "No Error". A 4 KB block is held while Wi-Fi and
// Bluetooth are both up and handed back just before begin().
static uint8_t* otaReserve = nullptr;
static bool otaAuthorized = false;
static bool otaFailed = false;
static String otaError;
static bool firmwareMarkedValid = false;

// Tells the Arduino core not to accept new firmware as good at start-up; the
// bridge does that itself in markFirmwareValidWhenHealthy().
extern "C" bool verifyRollbackLater() {
  return true;
}

void markFirmwareValidWhenHealthy() {
  if (firmwareMarkedValid || !webServerStarted || millis() < 60000) return;
  firmwareMarkedValid = true;
  esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
  Serial.printf("Firmware %s confirmed as good (%s).\n", FW_VERSION, esp_err_to_name(err));
}


// =======================================================
// Latest telemetry
// =======================================================

volatile float latestCO2 = NAN;
volatile float latestRoomTempF = NAN;
volatile float latestHumidity = NAN;
volatile float latestVOC = NAN;

volatile unsigned long lastTelemetryMillis = 0;


// =======================================================
// Find bytes
// =======================================================

int findBytes(
  const uint8_t* data,
  size_t dataLength,
  const char* marker
) {
  size_t markerLength = strlen(marker);

  if (
    markerLength == 0 ||
    dataLength < markerLength
  ) {
    return -1;
  }

  for (
    size_t i = 0;
    i <= dataLength - markerLength;
    i++
  ) {

    bool match = true;

    for (
      size_t j = 0;
      j < markerLength;
      j++
    ) {

      if (
        data[i + j] !=
        (uint8_t)marker[j]
      ) {
        match = false;
        break;
      }
    }

    if (match) {
      return (int)i;
    }
  }

  return -1;
}


// =======================================================
// Extract telemetry value
// =======================================================

String extractTelemetryValue(
  const uint8_t* data,
  size_t dataLength,
  const char* marker
) {
  int markerPosition =
    findBytes(
      data,
      dataLength,
      marker
    );

  if (markerPosition < 0) {
    return "";
  }

  size_t markerLength =
    strlen(marker);

  size_t lengthPosition =
    markerPosition + markerLength;

  if (
    lengthPosition >= dataLength
  ) {
    return "";
  }

  uint8_t valueLength =
    data[lengthPosition];

  size_t valuePosition =
    lengthPosition + 1;

  if (
    valueLength == 0 ||
    valueLength > 20 ||
    valuePosition + valueLength > dataLength
  ) {
    return "";
  }

  String result;

  result.reserve(
    valueLength
  );

  for (
    size_t i = 0;
    i < valueLength;
    i++
  ) {
    result +=
      (char)data[
        valuePosition + i
      ];
  }

  return result;
}


// =======================================================
// Tiles (v0.7.4)
//
// The InSight sends its readings as a list of display tiles:
//
//   1 byte    how many tiles follow
//   per tile  3 bytes (tile number, a 0/1 flag, an id whose meaning is unknown)
//             then four texts: label, key, value, unit
//             each text is one length byte followed by that many bytes
//
// For example: label "CO2", key "insight::SCD30_CO2", value "783", unit "ppm".
// Which tiles exist is up to the InSight and what is connected to it, so the
// bridge passes every tile on as it arrives and assumes nothing about them.
// The four readings above are still found by their keys, as before.
// =======================================================

const size_t MAX_TILES = 10;

struct Tile {
  uint8_t index;
  uint8_t flag;
  uint8_t id;
  char label[24];
  char key[40];
  char value[20];
  char unit[12];
};

static Tile tiles[MAX_TILES];              // guarded by captureMutex
static volatile uint8_t tileCount = 0;
static volatile unsigned long tilesMillis = 0;

// =======================================================
// ASB protocol (v0.7.7)
//
// InSight firmware 2026.11.12 replaced the plain-text tile list with a
// request/response protocol, worked out from a Bluetooth log of the AvidAqua
// app. Nothing in it is encrypted and it needs no login.
//
//   0x002a  ...0b01  read    "ASBC" capabilities
//   0x002d  ...0b02  write   "ASBQ" requests
//   0x002f  ...0b03  notify  answers, in chunks
//
// Request ("ASBQ", little-endian):
//   'A' 'S' 'B' 'Q'  version 1  op  flag  count  chunk(u16)  offset(u32)  dataset ids (u16 x count)
//   op 1 = read one chunk of a dataset (flag 0, count 1)
//   op 2 = subscribe (flag 1) or unsubscribe (flag 0) to datasets
//
// Answer chunk on 0x002f:
//   version 1  last(0/1)  dataset(u16)  offset(u32)  total(u32)  length(u16)  data
//
// A whole dataset is CBOR: {"v":1, "ds":n, "t":ms, "f":[field names], "r":[[row], ...]}
// The bridge subscribes to two datasets and re-subscribes every 20 s, as the
// app does:
//   1  live values:  uid, status, ..., value (number), display_value, observed_at_ms
//   5  screen tiles: slot, uid, status, title, value (text), unit, ...
// uids look like "insight:123456:SCD30_CO2" or "apex:AC5L:000000:base_pH".
// =======================================================

static const char ASB_REQUEST_UUID[] = "33cc22bb-11aa-0000-8010-00d0cefa0b02";
static const char ASB_ANSWER_UUID[] = "33cc22bb-11aa-0000-8010-00d0cefa0b03";
const uint16_t ASB_DATASET_VALUES = 1;
const uint16_t ASB_DATASET_TILES = 5;
const unsigned long ASB_RESUBSCRIBE_MS = 20000;

static volatile bool asbMode = false;         // this connection uses the ASB protocol
static uint16_t asbRequestHandle = 0;
static volatile uint16_t asbAnswerHandle = 0;
static unsigned long asbSubscribedAt = 0;
static volatile uint32_t asbDatasetsDecoded = 0;  // for /diag
static volatile uint32_t asbDecodeErrors = 0;

// One reassembly buffer per dataset the bridge subscribes to. Only the
// Bluetooth stack's task touches these.
struct AsbBuffer {
  uint16_t dataset;
  uint32_t total;
  uint32_t filled;  // bytes received in order so far
  uint16_t capacity;
  uint8_t* data;
};
static uint8_t asbValuesBytes[1280];
static uint8_t asbTilesBytes[1536];
static uint8_t asbProbeBytes[1536];  // v0.7.8: one dataset read on request, for /provider
const uint16_t ASB_NO_DATASET = 0xFFFF;
static AsbBuffer asbBuffers[3] = {
  { ASB_DATASET_VALUES, 0, 0, sizeof(asbValuesBytes), asbValuesBytes },
  { ASB_DATASET_TILES, 0, 0, sizeof(asbTilesBytes), asbTilesBytes },
  { ASB_NO_DATASET, 0, 0, sizeof(asbProbeBytes), asbProbeBytes },  // the probe slot
};
// /provider (v0.7.8): the loop task asks for a dataset, insightTask reads it into
// the probe slot, and the loop task shows it.
static volatile uint16_t asbProbeWanted = ASB_NO_DATASET;
static volatile bool asbProbeDone = false;
static volatile bool asbProbeOk = false;
static volatile uint32_t asbProbeLength = 0;

void handleAsbChunk(const uint8_t* chunk, size_t length);  // below, with the rest of the ASB code


// Copies text for JSON: valid UTF-8 only, no control characters, never cut in
// the middle of a character. Anything else becomes '?'.
void copyText(char* out, size_t outSize, const uint8_t* in, size_t inLength) {
  size_t o = 0;
  size_t i = 0;
  while (i < inLength) {
    uint8_t b = in[i];
    size_t n = 1;
    if (b < 0x80) n = 1;
    else if ((b & 0xE0) == 0xC0) n = 2;
    else if ((b & 0xF0) == 0xE0) n = 3;
    else if ((b & 0xF8) == 0xF0) n = 4;
    else n = 0;

    bool valid = n > 0 && i + n <= inLength && !(n == 1 && (b < 0x20 || b == 0x7f));
    for (size_t k = 1; valid && k < n; k++) {
      if ((in[i + k] & 0xC0) != 0x80) valid = false;
    }
    if (!valid) {
      if (o + 1 >= outSize) break;
      out[o++] = '?';
      i++;
      continue;
    }
    if (o + n >= outSize) break;  // would not fit whole
    memcpy(out + o, in + i, n);
    o += n;
    i += n;
  }
  out[o] = '\0';
}

// Reads a tile list. Returns the number of tiles, or -1 if the bytes are not a
// tile list: every byte must be accounted for, and labels and keys must be
// text. With out == nullptr it only checks.
int parseTiles(const uint8_t* data, size_t length, Tile* out, size_t maxOut) {
  if (length < 1) return -1;
  size_t count = data[0];
  if (count == 0 || count > 32) return -1;

  bool anyName = false;
  size_t pos = 1;
  for (size_t t = 0; t < count; t++) {
    if (pos + 3 > length) return -1;
    const uint8_t* head = data + pos;
    pos += 3;

    const uint8_t* text[4];
    uint8_t textLength[4];
    for (int f = 0; f < 4; f++) {
      if (pos >= length) return -1;
      textLength[f] = data[pos];
      text[f] = data + pos + 1;
      pos += 1 + (size_t)textLength[f];
      if (pos > length) return -1;
    }

    // Label and key: no control bytes.
    for (int f = 0; f < 2; f++) {
      for (uint8_t k = 0; k < textLength[f]; k++) {
        if (text[f][k] < 0x20 || text[f][k] == 0x7f) return -1;
      }
      if (textLength[f] > 0) anyName = true;
    }

    if (out != nullptr && t < maxOut) {
      out[t].index = head[0];
      out[t].flag = head[1];
      out[t].id = head[2];
      copyText(out[t].label, sizeof(out[t].label), text[0], textLength[0]);
      copyText(out[t].key, sizeof(out[t].key), text[1], textLength[1]);
      copyText(out[t].value, sizeof(out[t].value), text[2], textLength[2]);
      copyText(out[t].unit, sizeof(out[t].unit), text[3], textLength[3]);
    }
  }
  if (pos != length || !anyName) return -1;
  return (int)count;
}

// True if these bytes are the InSight's readings: a tile list, or anything
// carrying "insight::" keys.
bool looksLikeTileList(const uint8_t* data, size_t length) {
  if (findBytes(data, length, "insight::") >= 0) return true;
  return parseTiles(data, length, nullptr, 0) > 0;
}

// Keeps the latest tile list for /insight. Called on the Bluetooth task, so it
// never waits: if the list is being read out, this update is skipped and the
// next one, about two seconds later, takes its place.
void storeTiles(const uint8_t* data, size_t length, bool isNotify) {
  // A read leaves some labels blank that notifications fill in, so a read
  // only replaces the list when there is none or it has gone stale.
  if (!isNotify && tileCount != 0 && millis() - tilesMillis < 10000) return;

  int count = parseTiles(data, length, nullptr, 0);
  if (count <= 0) return;
  if (captureMutex == nullptr || xSemaphoreTake(captureMutex, 0) != pdTRUE) return;
  parseTiles(data, length, tiles, MAX_TILES);
  tileCount = (uint8_t)(count > (int)MAX_TILES ? MAX_TILES : count);
  tilesMillis = millis();
  xSemaphoreGive(captureMutex);
}

void appendJsonText(String& json, const char* text) {
  for (; *text != '\0'; text++) {
    if (*text == '"' || *text == '\\') json += '\\';
    json += *text;
  }
}

// Adds "tiles":[...] and "tilesAgeSeconds" to the /insight answer.
void appendTilesJson(String& json) {
  bool have = false;
  unsigned long ageMs = 0;

  json += ",\"tiles\":[";
  if (captureMutex != nullptr && xSemaphoreTake(captureMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    uint8_t count = tileCount;
    for (uint8_t i = 0; i < count; i++) {
      if (i > 0) json += ',';
      json += "{\"index\":";
      json += String((unsigned)tiles[i].index);
      json += ",\"flag\":";
      json += String((unsigned)tiles[i].flag);
      json += ",\"id\":";
      json += String((unsigned)tiles[i].id);
      json += ",\"label\":\"";
      appendJsonText(json, tiles[i].label);
      json += "\",\"key\":\"";
      appendJsonText(json, tiles[i].key);
      json += "\",\"value\":\"";
      appendJsonText(json, tiles[i].value);
      json += "\",\"unit\":\"";
      appendJsonText(json, tiles[i].unit);
      json += "\"}";
    }
    have = count > 0;
    ageMs = millis() - tilesMillis;
    xSemaphoreGive(captureMutex);
  }
  json += "],\"tilesAgeSeconds\":";
  json += have ? String(ageMs / 1000) : String("null");
}

// The unit text that follows a key's value, for example "ppm". Empty if there
// is none or it is not text.
void extractTelemetryUnit(const uint8_t* data, size_t dataLength, const char* marker, char* out, size_t outSize) {
  out[0] = '\0';
  int markerPosition = findBytes(data, dataLength, marker);
  if (markerPosition < 0) return;

  size_t valueLengthPosition = (size_t)markerPosition + strlen(marker);
  if (valueLengthPosition >= dataLength) return;
  size_t unitLengthPosition = valueLengthPosition + 1 + data[valueLengthPosition];
  if (unitLengthPosition >= dataLength) return;

  uint8_t unitLength = data[unitLengthPosition];
  if (unitLength == 0 || unitLength > 8 || unitLengthPosition + 1 + unitLength > dataLength) return;
  for (uint8_t k = 0; k < unitLength; k++) {
    uint8_t b = data[unitLengthPosition + 1 + k];
    if (b < 0x20 || b == 0x7f) return;  // not text
  }
  copyText(out, outSize, data + unitLengthPosition + 1, unitLength);
}


// =======================================================
// Process InSight telemetry
// =======================================================

void processInsightPayload(
  uint8_t* data,
  size_t length
) {
  String co2 =
    extractTelemetryValue(
      data,
      length,
      "insight::SCD30_CO2"
    );

  String roomTemp =
    extractTelemetryValue(
      data,
      length,
      "insight::SCD30_TEMP"
    );

  String humidity =
    extractTelemetryValue(
      data,
      length,
      "insight::SCD30_HUM"
    );

  String voc =
    extractTelemetryValue(
      data,
      length,
      "insight::SGP30_TVOC"
    );


  bool receivedSomething = false;


  if (co2.length() > 0) {
    latestCO2 = co2.toFloat();
    receivedSomething = true;
  }


  if (roomTemp.length() > 0) {
    // v0.7.4: the InSight sends the unit with the value. roomTempF is always
    // Fahrenheit, so a Celsius value is converted.
    char unit[12];
    extractTelemetryUnit(data, length, "insight::SCD30_TEMP", unit, sizeof(unit));
    size_t unitLength = strlen(unit);
    bool celsius = unitLength > 0 && (unit[unitLength - 1] == 'C' || unit[unitLength - 1] == 'c');

    float value = roomTemp.toFloat();
    latestRoomTempF = celsius ? value * 9.0f / 5.0f + 32.0f : value;

    receivedSomething = true;
  }


  if (humidity.length() > 0) {
    latestHumidity =
      humidity.toFloat();

    receivedSomething = true;
  }

  if (voc.length() > 0) {
    latestVOC = voc.toFloat();
    receivedSomething = true;
  }


  if (receivedSomething) {
    lastTelemetryMillis =
      millis();
    telemetryIdentityConfirmed = true;
    bump(diag.telemetryPayloads);
  }


  if (serialTelemetryDebug) {
    Serial.println();
    Serial.println(
      "========================================"
    );
  
    Serial.println(
      "INSIGHT PRO"
    );
  
    Serial.println(
      "========================================"
    );
  
  
    if (!isnan(latestCO2)) {
      Serial.print("CO2: ");
      Serial.print(latestCO2, 0);
      Serial.println(" ppm");
    } else {
      Serial.println(
        "CO2: not available"
      );
    }
  
  
    if (!isnan(latestRoomTempF)) {
      Serial.print(
        "Room Temp: "
      );
  
      Serial.print(
        latestRoomTempF,
        1
      );
  
      Serial.println(
        " F"
      );
    } else {
      Serial.println(
        "Room Temp: not available"
      );
    }
  
  
    if (!isnan(latestHumidity)) {
      Serial.print(
        "Humidity: "
      );
  
      Serial.print(
        latestHumidity,
        1
      );
  
      Serial.println(
        " %"
      );
    } else {
      Serial.println(
        "Humidity: not available"
      );
    }
  
  
    if (!isnan(latestVOC)) {
      Serial.print("VOC: ");
      Serial.print(latestVOC, 0);
      Serial.println(" ppb");
    } else {
      Serial.println("VOC: not available");
    }
  
  
    Serial.println(
      "========================================"
    );
  }
}


// =======================================================
// Payload handling
// =======================================================

// Every payload, from a notification or a read, comes through here. Runs on
// the Bluetooth stack's task.
void handlePayload(uint16_t handle, uint8_t* data, size_t length, bool isNotify) {
  if (length == 0) return;
  // v0.7.7: answers in the ASB protocol are decoded, and nothing else here applies to them.
  if (asbMode && handle == asbAnswerHandle) {
    capturePayload(handle, data, length, isNotify, isNotify ? 0 : pdMS_TO_TICKS(50));
    handleAsbChunk(data, length);
    return;
  }
  if (isNotify) logNotification(handle, data, length);  // v0.7.6

  // Keep notifications, reads of the telemetry characteristic, and (when
  // searching for moved telemetry) any read that carries "insight::" keys.
  // Other reads would only push those out of the few capture slots.
  if (isNotify || handle == telemetryHandleInUse || findBytes(data, length, "insight::") >= 0) {
    capturePayload(handle, data, length, isNotify, isNotify ? 0 : pdMS_TO_TICKS(50));
  }

  uint32_t before = diag.telemetryPayloads;
  processInsightPayload(data, length);
  storeTiles(data, length, isNotify);

  // Remember which characteristic delivers recognizable telemetry.
  if (diag.telemetryPayloads != before && handle != diag.telemetryHandle) {
    strlcpy(telemetrySourceUUID, watchedUuid(handle), sizeof(telemetrySourceUUID));
    diag.telemetryHandle = handle;
  }
}


// =======================================================
// BLE client callbacks (run on the Bluetooth stack's task: flags only)
// =======================================================

class InsightClientCallbacks :
  public BLEClientCallbacks {

  void onConnect(BLEClient* client) override {
    linkUp = true;
  }

  void onDisconnect(BLEClient* client) override {
    linkUp = false;
    connected = false;
    telemetryIdentityConfirmed = false;
    asbMode = false;
    bump(diag.disconnects);
    diag.lastDisconnectAt = millis();
  }
};

static InsightClientCallbacks clientCallbacks;

// Every GATT client event from the Bluetooth stack arrives here, on the
// stack's own task, after the BLE library has seen it. This is where data
// from the InSight enters the bridge (v0.7.2).
void onGattcEvent(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if, esp_ble_gattc_cb_param_t* param) {
  switch (event) {
    case ESP_GATTC_DISCONNECT_EVT:
      diag.lastDisconnectReason = (uint16_t)param->disconnect.reason;
      break;

    // The stack has finished reading the InSight's service list.
    case ESP_GATTC_DIS_SRVC_CMPL_EVT:
      discoveryStatus = (int)param->dis_srvc_cmpl.status;
      discoveryDone = true;
      break;

    case ESP_GATTC_READ_CHAR_EVT:
      if (pendingReadHandle != 0 && param->read.handle == pendingReadHandle) {
        if (param->read.status == ESP_GATT_OK && param->read.value != nullptr) {
          readLooksLikeTiles = looksLikeTileList(param->read.value, param->read.value_len);
          if (dumpReadHandle == param->read.handle) {  // /dump is waiting for this one
            uint16_t n = param->read.value_len > DUMP_MAX_BYTES ? (uint16_t)DUMP_MAX_BYTES : param->read.value_len;
            memcpy(dumpEntry.data, param->read.value, n);
            dumpEntry.length = n;
          }
          // Only the characteristic in use feeds the readings. Reads made while
          // searching, or for /dump, are looked at and nothing more.
          if (param->read.handle == telemetryHandleInUse) {
            handlePayload(param->read.handle, param->read.value, param->read.value_len, false);
          }
        }
        readStatus = (int)param->read.status;
        readDone = true;
      }
      break;

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
      if (pendingRegisterHandle != 0 && param->reg_for_notify.handle == pendingRegisterHandle) {
        registerStatus = (int)param->reg_for_notify.status;
        registerDone = true;
      }
      break;

    case ESP_GATTC_WRITE_CHAR_EVT:  // v0.7.7: ASB requests
    case ESP_GATTC_WRITE_DESCR_EVT:
      if (pendingWriteHandle != 0 && param->write.handle == pendingWriteHandle) {
        writeStatus = (int)param->write.status;
        writeDone = true;
      }
      break;

    case ESP_GATTC_NOTIFY_EVT:
      bump(diag.notifications);
      diag.lastNotifyAt = millis();
      consecutiveStaleRecoveries = 0;
      if (param->notify.value != nullptr) {
        handlePayload(param->notify.handle, param->notify.value, param->notify.value_len, true);
      }
      break;

    default:
      break;
  }
}

void onGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
  if (event == ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT) {
    diag.connIntervalMs = param->update_conn_params.conn_int * 1.25f;
    Serial.printf("BLE connection interval: %.2f ms, latency %u, timeout %u ms (status %d)\n",
                  param->update_conn_params.conn_int * 1.25f,
                  (unsigned)param->update_conn_params.latency,
                  (unsigned)param->update_conn_params.timeout * 10u,
                  (int)param->update_conn_params.status);
  }
}

const char* disconnectReasonText(uint16_t reason) {
  switch (reason) {
    case 0x00: return "none";
    case 0x01: return "L2CAP failure";
    case 0x08: return "link timeout (signal lost)";
    case 0x13: return "closed by the InSight";
    case 0x16: return "closed by the bridge";
    case 0x22: return "link-layer response timeout";
    case 0x3e: return "failed to establish";
    case 0x100: return "cancelled";
  }
  return "other";
}


// =======================================================
// InSight advertisement fingerprint
// =======================================================

bool manufacturerLooksLikeInsight(BLEAdvertisedDevice& device) {
  if (!device.haveManufacturerData()) {
    return false;
  }

  String md = device.getManufacturerData();
  const uint8_t* bytes = (const uint8_t*)md.c_str();
  size_t n = md.length();

  // Observed production advertisement contains a length-prefixed
  // ASCII identity beginning "INSP-".  Do not hard-code a unit serial.
  const char marker[] = "INSP-";
  for (size_t i = 0; i + sizeof(marker) - 1 <= n; i++) {
    bool match = true;
    for (size_t j = 0; j < sizeof(marker) - 1; j++) {
      if (bytes[i + j] != (uint8_t)marker[j]) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}


// =======================================================
// BLE scan
// =======================================================

// Runs on the Bluetooth stack's task for every advertisement heard. It copies
// the InSight's address and stops the scan; insightTask does the rest.
class InsightScanCallbacks :
  public BLEAdvertisedDeviceCallbacks {

  void onResult(BLEAdvertisedDevice device) override {
    if (insightFound) return;
    if (!device.haveServiceUUID() || !device.isAdvertisingService(advertisedInsightUUID)) return;

    // Manufacturer data is supporting evidence only: BLE stacks may deliver the
    // service UUID and manufacturer fields in separate packets. Final acceptance
    // happens after GATT and telemetry validation.
    memcpy(foundAddress, device.getAddress().getNative(), sizeof(esp_bd_addr_t));
    foundAddressType = device.getAddressType();
    foundRSSI = device.getRSSI();
    foundFingerprint = manufacturerLooksLikeInsight(device);
    insightFound = true;  // set before stop(): stop() releases the waiting task

    BLEDevice::getScan()->stop();
  }
};

static InsightScanCallbacks scanCallbacks;

// One scan window. Returns true when an InSight Pro was heard.
bool scanForInsight(bool announce) {
  diag.state = "scanning";
  bump(diag.scans);
  if (announce) {
    Serial.println();
    Serial.println("Scanning for InSight Pro...");
  }

  insightFound = false;
  BLEScan* scanner = BLEDevice::getScan();
  scanner->clearResults();
  scanner->start(SCAN_WINDOW_SECONDS, false);  // returns early when the callback stops the scan
  scanner->clearResults();
  diag.taskHeartbeatAt = millis();

  if (!insightFound) return false;

  vTaskDelay(pdMS_TO_TICKS(250));  // let the controller finish stopping the scan

  Serial.println();
  Serial.print("InSight advertised UUID matched. Manufacturer INSP- fingerprint: ");
  Serial.println(foundFingerprint ? "YES" : "NO");
  Serial.println();
  Serial.println("****************************************");
  Serial.println("         INSIGHT PRO FOUND");
  Serial.println("****************************************");
  Serial.print("BLE Address: ");
  Serial.println(BLEAddress(foundAddress, foundAddressType).toString());
  Serial.print("RSSI: ");
  Serial.println((int)foundRSSI);
  return true;
}


// =======================================================
// Connect to InSight
// =======================================================

String propertiesText(uint8_t properties) {
  String p;
  if (properties & ESP_GATT_CHAR_PROP_BIT_READ) p += " read";
  if (properties & ESP_GATT_CHAR_PROP_BIT_WRITE) p += " write";
  if (properties & ESP_GATT_CHAR_PROP_BIT_WRITE_NR) p += " write-no-response";
  if (properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY) p += " notify";
  if (properties & ESP_GATT_CHAR_PROP_BIT_INDICATE) p += " indicate";
  return p;
}

// Writes the InSight's services and characteristics to gattTable, for /gatt.
// Runs on insightTask only.
//
// v0.7.1: this reads the list the Bluetooth stack already holds, one entry at
// a time, and creates no objects. v0.7.0 had the BLE library build an object
// for every characteristic of every service on every connection. The InSight
// has enough of them to use up all free memory, and the bridge crashed.
void buildGattTable() {
  String table;
  uint16_t services = 0;
  uint16_t characteristics = 0;
  bool truncated = false;

  if (!linkUp) {
    table = "The bridge isn't connected to the InSight Pro right now.\n";
  } else if (ESP.getFreeHeap() < GATT_TABLE_MIN_FREE_HEAP) {
    table = "Not enough free memory to read the GATT table right now. Try again in a minute.\n";
  } else {
    esp_gatt_if_t gattcIf = insightClient->getGattcIf();
    uint16_t connId = insightClient->getConnId();

    // Size the text once, from the number of entries, so it never has to grow.
    uint16_t entries = 0;
    esp_ble_gattc_get_attr_count(gattcIf, connId, ESP_GATT_DB_ALL, 0x0001, 0xFFFF, 0, &entries);
    size_t capacity = 512 + (size_t)entries * 80;
    if (capacity > GATT_TABLE_MAX_CHARS) capacity = GATT_TABLE_MAX_CHARS;

    char line[128];

    if (!table.reserve(capacity)) {
      table = "Not enough free memory to read the GATT table right now. Try again in a minute.\n";
    } else {
      table += "InSight Pro GATT table, captured by bridge ";
      table += FW_VERSION;
      table += "\nBLE address ";
      table += BLEAddress(foundAddress, foundAddressType).toString();
      table += "\n";

      for (uint16_t s = 0; s < MAX_GATT_SERVICES && linkUp && !truncated; s++) {
        esp_gattc_service_elem_t service = {};
        uint16_t count = 1;
        if (esp_ble_gattc_get_service(gattcIf, connId, nullptr, &service, &count, s) != ESP_GATT_OK || count == 0) break;

        if (table.length() + sizeof(line) + 64 > capacity) {
          truncated = true;
          break;
        }
        services++;
        snprintf(line, sizeof(line), "\nservice %s  handles 0x%04x-0x%04x\n",
                 BLEUUID(service.uuid).toString().c_str(),
                 (unsigned)service.start_handle, (unsigned)service.end_handle);
        table += line;

        for (uint16_t c = 0; c < MAX_GATT_CHARACTERISTICS && linkUp; c++) {
          esp_gattc_char_elem_t characteristic = {};
          count = 1;
          if (esp_ble_gattc_get_all_char(gattcIf, connId, service.start_handle, service.end_handle,
                                         &characteristic, &count, c) != ESP_GATT_OK || count == 0) break;

          if (table.length() + sizeof(line) + 64 > capacity) {
            truncated = true;
            break;
          }
          characteristics++;
          snprintf(line, sizeof(line), "  0x%04x  %s %s%s\n",
                   (unsigned)characteristic.char_handle,
                   BLEUUID(characteristic.uuid).toString().c_str(),
                   propertiesText(characteristic.properties).c_str(),
                   (telemetryHandleInUse != 0 && characteristic.char_handle == telemetryHandleInUse) ? "  <-- tile list" : "");
          table += line;
        }
        diag.taskHeartbeatAt = millis();
      }

      snprintf(line, sizeof(line), "\n%u services, %u characteristics.%s\n",
               (unsigned)services, (unsigned)characteristics, truncated ? " List cut short: too long." : "");
      table += line;
    }
  }

  if (xSemaphoreTake(captureMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    gattTable = std::move(table);
    xSemaphoreGive(captureMutex);
  }
  gattTableRequested = false;
  gattTableReady = true;
}

// -------------------------------------------------------
// Requests to the InSight (v0.7.2). Each one is sent, then insightTask waits,
// with a time limit, for the Bluetooth task to report the answer.
// -------------------------------------------------------

bool waitForAnswer(volatile bool& done, unsigned long timeoutMs) {
  unsigned long start = millis();
  while (!done && linkUp && millis() - start < timeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(20));
    diag.taskHeartbeatAt = millis();
  }
  return done;
}

void watch(int slot, uint16_t handle, const char* uuidText) {
  if (uuidText != watched[slot].uuid) {  // may already be this slot's own name
    watched[slot].handle = 0;
    strlcpy(watched[slot].uuid, uuidText, sizeof(watched[slot].uuid));
  }
  watched[slot].handle = handle;
}

void clearWatched() {
  for (int i = 0; i <= MAX_SUBSCRIPTIONS; i++) watched[i].handle = 0;
}

// The Bluetooth stack reads the InSight's whole service list by itself after
// connecting and reports when it has finished (onGattcEvent sets
// discoveryDone). Nothing is asked of the stack until then.
enum ServiceListResult { SERVICE_LIST_READY, SERVICE_LIST_FAILED, SERVICE_LIST_UNCONFIRMED };

ServiceListResult waitForServiceList() {
  if (waitForAnswer(discoveryDone, DISCOVERY_TIMEOUT_MS)) {
    if (discoveryStatus != ESP_GATT_OK) return SERVICE_LIST_FAILED;
    vTaskDelay(pdMS_TO_TICKS(250));  // let the stack finish its own bookkeeping
    return linkUp ? SERVICE_LIST_READY : SERVICE_LIST_FAILED;
  }
  // No report in time. If the link is still up, look anyway.
  return linkUp ? SERVICE_LIST_UNCONFIRMED : SERVICE_LIST_FAILED;
}

// Looks a characteristic up by its UUID, in whichever service it sits.
bool findCharacteristicByUuid(const char* uuidText, uint16_t& handle, uint8_t& properties) {
  BLEUUID wanted(uuidText);
  esp_gatt_if_t gattcIf = insightClient->getGattcIf();
  uint16_t connId = insightClient->getConnId();

  for (uint16_t s = 0; s < MAX_GATT_SERVICES && linkUp; s++) {
    esp_gattc_service_elem_t service = {};
    uint16_t count = 1;
    if (esp_ble_gattc_get_service(gattcIf, connId, nullptr, &service, &count, s) != ESP_GATT_OK || count == 0) break;

    for (uint16_t c = 0; c < MAX_GATT_CHARACTERISTICS && linkUp; c++) {
      esp_gattc_char_elem_t characteristic = {};
      count = 1;
      if (esp_ble_gattc_get_all_char(gattcIf, connId, service.start_handle, service.end_handle,
                                     &characteristic, &count, c) != ESP_GATT_OK || count == 0) break;
      if (BLEUUID(characteristic.uuid).equals(wanted)) {
        handle = characteristic.char_handle;
        properties = characteristic.properties;
        return true;
      }
    }
  }
  return false;
}

// Reads one characteristic. The value is handled in onGattcEvent.
bool readCharacteristic(uint16_t handle, const char* uuidText) {
  watch(READ_SLOT, handle, uuidText);
  readDone = false;
  readStatus = -1;
  readLooksLikeTiles = false;
  pendingReadHandle = handle;

  esp_err_t err = esp_ble_gattc_read_char(insightClient->getGattcIf(), insightClient->getConnId(),
                                          handle, ESP_GATT_AUTH_REQ_NONE);
  bool ok = err == ESP_OK && waitForAnswer(readDone, READ_TIMEOUT_MS) && readStatus == ESP_GATT_OK;
  pendingReadHandle = 0;
  return ok;
}

// Asks the InSight to send a characteristic's value whenever it changes: the
// same two steps the BLE library takes. Register with the stack, then write
// "on" to the characteristic's client configuration descriptor (0x2902).
bool subscribeCharacteristic(int slot, uint16_t handle, uint8_t properties, const char* uuidText) {
  static BLEUUID clientConfigUUID((uint16_t)ESP_GATT_UUID_CHAR_CLIENT_CONFIG);
  esp_gatt_if_t gattcIf = insightClient->getGattcIf();
  uint16_t connId = insightClient->getConnId();

  uint16_t configHandle = 0;
  for (uint16_t d = 0; d < MAX_GATT_DESCRIPTORS && linkUp; d++) {
    esp_gattc_descr_elem_t descriptor = {};
    uint16_t count = 1;
    if (esp_ble_gattc_get_all_descr(gattcIf, connId, handle, &descriptor, &count, d) != ESP_GATT_OK || count == 0) break;
    if (BLEUUID(descriptor.uuid).equals(clientConfigUUID)) {
      configHandle = descriptor.handle;
      break;
    }
  }

  watch(slot, handle, uuidText);

  esp_bd_addr_t address;
  memcpy(address, foundAddress, sizeof(esp_bd_addr_t));
  registerDone = false;
  registerStatus = -1;
  pendingRegisterHandle = handle;
  bool registered = esp_ble_gattc_register_for_notify(gattcIf, address, handle) == ESP_OK &&
                    waitForAnswer(registerDone, SUBSCRIBE_TIMEOUT_MS) && registerStatus == ESP_GATT_OK;
  pendingRegisterHandle = 0;
  if (!registered) return false;

  if (configHandle == 0) return true;  // no switch to turn on; the library carries on here too

  // The library does not check the result of this write, and v0.6.5 worked
  // that way, so a failure here is reported and not treated as fatal. If no
  // data follows, the data watchdog reconnects.
  uint8_t on[2] = { (uint8_t)((properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY) ? 0x01 : 0x02), 0x00 };
  writeDone = false;
  writeStatus = -1;
  pendingWriteHandle = configHandle;
  bool written = esp_ble_gattc_write_char_descr(gattcIf, connId, configHandle, sizeof(on), on,
                                                ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE) == ESP_OK &&
                 waitForAnswer(writeDone, SUBSCRIBE_TIMEOUT_MS) && writeStatus == ESP_GATT_OK;
  pendingWriteHandle = 0;
  if (!written) {
    Serial.printf("Note: the InSight did not confirm the subscription (status %d).\n", (int)writeStatus);
  }
  return linkUp;
}

// Used when the tile list is not where it was, for example after an InSight
// firmware update. Reads each readable characteristic until one holds the tile
// list, preferring one that can also notify. telemetryHandleInUse is 0 while
// this runs, so nothing read here is taken as a reading.
bool searchForTileList(uint16_t& handleOut, uint8_t& propertiesOut, char* uuidOut, size_t uuidSize) {
  bool found = false;
  esp_gatt_if_t gattcIf = insightClient->getGattcIf();
  uint16_t connId = insightClient->getConnId();

  for (uint16_t s = 0; s < MAX_GATT_SERVICES && linkUp; s++) {
    esp_gattc_service_elem_t service = {};
    uint16_t count = 1;
    if (esp_ble_gattc_get_service(gattcIf, connId, nullptr, &service, &count, s) != ESP_GATT_OK || count == 0) break;

    for (uint16_t c = 0; c < MAX_GATT_CHARACTERISTICS && linkUp; c++) {
      esp_gattc_char_elem_t characteristic = {};
      count = 1;
      if (esp_ble_gattc_get_all_char(gattcIf, connId, service.start_handle, service.end_handle,
                                     &characteristic, &count, c) != ESP_GATT_OK || count == 0) break;
      if (!(characteristic.properties & ESP_GATT_CHAR_PROP_BIT_READ)) continue;

      char uuidText[37];
      strlcpy(uuidText, BLEUUID(characteristic.uuid).toString().c_str(), sizeof(uuidText));

      bool ok = readCharacteristic(characteristic.char_handle, uuidText);
      if (!readDone) {
        // No answer at all. The stack sends one request at a time, so more
        // reads would only queue behind this one.
        Serial.println("A read went unanswered. Stopping the search.");
        return found;
      }
      if (!ok || !readLooksLikeTiles) continue;

      bool notifies = characteristic.properties & (ESP_GATT_CHAR_PROP_BIT_NOTIFY | ESP_GATT_CHAR_PROP_BIT_INDICATE);
      if (!found || notifies) {
        handleOut = characteristic.char_handle;
        propertiesOut = characteristic.properties;
        strlcpy(uuidOut, uuidText, uuidSize);
        found = true;
      }
      if (notifies) return true;
    }
  }
  return found;
}

// Last resort when no tile list was found anywhere: subscribe to the
// characteristics most likely to carry readings (the Bluetooth stack allows 5),
// so /notify and /raw show what the InSight sends.
//
// v0.7.6: v0.7.5 took the first five that could notify. On InSight firmware
// 2026.11.12 those were the Service Changed indicator and the Wi-Fi setup and
// Apex-link characteristics, so nothing useful arrived. Now the order is:
//   1. the characteristics in PREFERRED_NOTIFIERS, in that order
//   2. any others, except the standard GATT service (0x1801) and the Wi-Fi
//      setup service (0x0404)
// The last preferred entry (Apex-link status) notifies every few seconds,
// which keeps the data watchdog from dropping a link that is otherwise quiet.
static const char* const PREFERRED_NOTIFIERS[] = {
  "bbaa9988-7777-5544-3322-1100ffeedd01",  // service 0x0408: 77-byte block of floats
  "33cc22bb-11aa-0000-8010-00d0cefa0b03",  // service 0x040b: refuses reads, notify only
  "33cc22bb-11aa-0000-8010-00d0cefa0b05",  // service 0x040b: "ASCR" block
  "33cc22bb-11aa-0000-8010-00d0cefa0b01",  // service 0x040b: "ASBC" block
  "99887766-5544-3322-1100-ffeeddccbb02",  // service 0x0405: Apex-link status (heartbeat)
};

bool serviceIsSkipped(esp_gattc_service_elem_t& service) {
  static BLEUUID gattService((uint16_t)0x1801);
  static BLEUUID wifiSetupService((uint16_t)0x0404);
  BLEUUID uuid(service.uuid);
  return uuid.equals(gattService) || uuid.equals(wifiSetupService);
}

int listenToFirstNotifiers() {
  int listening = 0;
  uint16_t subscribed[MAX_SUBSCRIPTIONS] = {0};
  esp_gatt_if_t gattcIf = insightClient->getGattcIf();
  uint16_t connId = insightClient->getConnId();
  const uint8_t canPush = ESP_GATT_CHAR_PROP_BIT_NOTIFY | ESP_GATT_CHAR_PROP_BIT_INDICATE;
  const int preferredCount = sizeof(PREFERRED_NOTIFIERS) / sizeof(PREFERRED_NOTIFIERS[0]);

  // Pass 1: the preferred list, in order.
  for (int p = 0; p < preferredCount && linkUp && listening < MAX_SUBSCRIPTIONS; p++) {
    uint16_t handle = 0;
    uint8_t properties = 0;
    if (!findCharacteristicByUuid(PREFERRED_NOTIFIERS[p], handle, properties)) continue;
    if (!(properties & canPush)) continue;
    if (subscribeCharacteristic(listening, handle, properties, PREFERRED_NOTIFIERS[p])) {
      subscribed[listening] = handle;
      listening++;
      Serial.printf("Listening to %s (handle 0x%04x)\n", PREFERRED_NOTIFIERS[p], (unsigned)handle);
    }
  }

  // Pass 2: fill any remaining slots with other characteristics that notify.
  for (uint16_t s = 0; s < MAX_GATT_SERVICES && linkUp && listening < MAX_SUBSCRIPTIONS; s++) {
    esp_gattc_service_elem_t service = {};
    uint16_t count = 1;
    if (esp_ble_gattc_get_service(gattcIf, connId, nullptr, &service, &count, s) != ESP_GATT_OK || count == 0) break;
    if (serviceIsSkipped(service)) continue;

    for (uint16_t c = 0; c < MAX_GATT_CHARACTERISTICS && linkUp && listening < MAX_SUBSCRIPTIONS; c++) {
      esp_gattc_char_elem_t characteristic = {};
      count = 1;
      if (esp_ble_gattc_get_all_char(gattcIf, connId, service.start_handle, service.end_handle,
                                     &characteristic, &count, c) != ESP_GATT_OK || count == 0) break;
      if (!(characteristic.properties & canPush)) continue;

      bool already = false;
      for (int i = 0; i < listening; i++) {
        if (subscribed[i] == characteristic.char_handle) already = true;
      }
      if (already) continue;

      char uuidText[37];
      strlcpy(uuidText, BLEUUID(characteristic.uuid).toString().c_str(), sizeof(uuidText));
      if (subscribeCharacteristic(listening, characteristic.char_handle, characteristic.properties, uuidText)) {
        subscribed[listening] = characteristic.char_handle;
        listening++;
        Serial.printf("Listening to %s (handle 0x%04x)\n", uuidText, (unsigned)characteristic.char_handle);
      }
    }
  }
  return listening;
}

// Saves where the tile list was found, so the next connection goes straight there.
void rememberTileListUuid(const char* uuidText) {
  if (strcmp(tileListUuid, uuidText) == 0) return;
  strlcpy(tileListUuid, uuidText, sizeof(tileListUuid));

  Preferences settings;  // its own handle: the global one belongs to the loop task
  if (settings.begin("tt-insight", false)) {
    settings.putString("tileuuid", uuidText);
    settings.end();
  }
}

void loadTileListUuid() {
  Preferences settings;
  if (!settings.begin("tt-insight", true)) return;
  String saved = settings.getString("tileuuid", DEFAULT_TILE_LIST_UUID);
  settings.end();
  if (saved.length() == 36) strlcpy(tileListUuid, saved.c_str(), sizeof(tileListUuid));
}

// Serves one /dump request: finds the next characteristic in the stack's list
// and, if it is readable, reads it. Runs on insightTask.
void serveDumpRequest() {
  static uint16_t serviceIndex = 0;
  static uint16_t characteristicIndex = 0;
  if (dumpRestart) {
    serviceIndex = 0;
    characteristicIndex = 0;
    dumpRestart = false;
  }

  dumpEntry.exists = false;
  dumpEntry.attempted = false;
  dumpEntry.answered = false;
  dumpEntry.status = -1;
  dumpEntry.length = 0;

  esp_gatt_if_t gattcIf = insightClient->getGattcIf();
  uint16_t connId = insightClient->getConnId();

  while (serviceIndex < MAX_GATT_SERVICES && linkUp) {
    esp_gattc_service_elem_t service = {};
    uint16_t count = 1;
    if (esp_ble_gattc_get_service(gattcIf, connId, nullptr, &service, &count, serviceIndex) != ESP_GATT_OK || count == 0) break;

    esp_gattc_char_elem_t characteristic = {};
    count = 1;
    if (characteristicIndex >= MAX_GATT_CHARACTERISTICS ||
        esp_ble_gattc_get_all_char(gattcIf, connId, service.start_handle, service.end_handle,
                                   &characteristic, &count, characteristicIndex) != ESP_GATT_OK || count == 0) {
      serviceIndex++;  // no more in this service
      characteristicIndex = 0;
      continue;
    }
    characteristicIndex++;

    dumpEntry.handle = characteristic.char_handle;
    dumpEntry.properties = characteristic.properties;
    strlcpy(dumpEntry.uuid, BLEUUID(characteristic.uuid).toString().c_str(), sizeof(dumpEntry.uuid));
    strlcpy(dumpEntry.service, BLEUUID(service.uuid).toString().c_str(), sizeof(dumpEntry.service));
    dumpEntry.exists = true;

    if (characteristic.properties & ESP_GATT_CHAR_PROP_BIT_READ) {
      dumpEntry.attempted = true;
      dumpReadHandle = characteristic.char_handle;
      readCharacteristic(characteristic.char_handle, dumpEntry.uuid);
      dumpReadHandle = 0;
      dumpEntry.answered = readDone;
      dumpEntry.status = readStatus;
    }
    break;
  }

  dumpWanted = false;
  dumpDone = true;
}

void requestRelaxedConnectionParams() {
  esp_ble_conn_update_params_t params = {};
  memcpy(params.bda, foundAddress, sizeof(esp_bd_addr_t));
  params.min_int = CONN_INTERVAL_MIN;
  params.max_int = CONN_INTERVAL_MAX;
  params.latency = 0;
  params.timeout = CONN_SUPERVISION_TIMEOUT;
  esp_err_t err = esp_ble_gap_update_conn_params(&params);
  Serial.print("Requested BLE connection interval 100-200 ms: ");
  Serial.println(err == ESP_OK ? "sent" : esp_err_to_name(err));
}

bool waitForLinkDown(unsigned long timeoutMs) {
  unsigned long start = millis();
  while (linkUp && millis() - start < timeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !linkUp;
}

#include "asb_protocol.h"  // v0.7.7: the ASB protocol code

bool connectToInsight() {
  diag.state = "connecting";
  bump(diag.connectAttempts);
  telemetryHandleInUse = 0;
  telemetryReadable = false;
  primaryCharacteristicFound = false;
  asbMode = false;
  pendingReadHandle = 0;
  discoveryDone = false;  // before connect(): the stack starts reading the service list as soon as the link opens
  discoveryStatus = -1;

  Serial.println();
  printHeap("scan");
  Serial.println("Connecting to InSight Pro...");

  BLEAddress address(foundAddress, foundAddressType);
  if (!insightClient->connect(address, foundAddressType, CONNECT_TIMEOUT_MS)) {
    Serial.println("ERROR: BLE connection failed.");
    return false;
  }
  diag.taskHeartbeatAt = millis();

  Serial.println("Connected to InSight Pro.");
  insightClient->setMTU(517);

  Serial.println("Waiting for the InSight's service list...");
  ServiceListResult serviceList = waitForServiceList();
  if (serviceList == SERVICE_LIST_FAILED) {
    Serial.println("ERROR: could not read the InSight's service list.");
    return false;
  }
  if (serviceList == SERVICE_LIST_UNCONFIRMED) {
    Serial.println("The Bluetooth stack did not report the end of the service list. Checking anyway.");
  }
  printHeap("InSight service list");

  clearCaptures();
  clearWatched();
  int listening = 0;
  uint16_t handle = 0;
  uint8_t properties = 0;
  const uint8_t canPush = ESP_GATT_CHAR_PROP_BIT_NOTIFY | ESP_GATT_CHAR_PROP_BIT_INDICATE;
  char uuidText[37];
  strlcpy(uuidText, tileListUuid, sizeof(uuidText));

  // 0. v0.7.7: firmware 2026.11 and later answer requests in the ASB protocol.
  bool asbStarted = startAsb();
  if (!linkUp) return false;
  if (asbStarted) {
    listening = 1;
    primaryCharacteristicFound = true;
  } else {
    // Older firmware: the plain-text tile list.
    telemetryHandleInUse = 0;
    clearWatched();

    // 1. Look where the tile list was last time.
    bool present = findCharacteristicByUuid(uuidText, handle, properties) && (properties & canPush);
    bool confirmed = false;

    if (present) {
      Serial.print("Tile list characteristic found: ");
      Serial.println(uuidText);
      telemetryHandleInUse = handle;
      telemetryReadable = properties & ESP_GATT_CHAR_PROP_BIT_READ;
      confirmed = true;  // unless a read shows otherwise

      if (telemetryReadable && !readsGoUnanswered) {
        Serial.println("Performing initial read...");
        if (readCharacteristic(handle, uuidText)) {
          confirmed = readLooksLikeTiles;
        } else {
          Serial.println("Initial read gave no data. Continuing.");
          if (!readDone && linkUp) readsGoUnanswered = true;  // no answer at all
        }
      }
      if (!linkUp) return false;
    } else {
      if (!linkUp) return false;
      if (serviceList == SERVICE_LIST_UNCONFIRMED) {
        Serial.println("ERROR: the service list is incomplete.");
        return false;
      }
    }

    // 2. Not there, or no longer a tile list: search the other characteristics.
    if (!confirmed && !readsGoUnanswered) {
      Serial.println(present ? "That characteristic no longer holds the tile list. Searching the others..."
                             : "The tile list characteristic is gone. Searching the others...");
      telemetryHandleInUse = 0;
      buildGattTable();  // now, so /gatt has it even if this link drops

      uint16_t newHandle = 0;
      uint8_t newProperties = 0;
      char newUuid[37] = "";
      if (searchForTileList(newHandle, newProperties, newUuid, sizeof(newUuid))) {
        handle = newHandle;
        properties = newProperties;
        strlcpy(uuidText, newUuid, sizeof(uuidText));
        Serial.print("Tile list found on characteristic ");
        Serial.println(uuidText);
        rememberTileListUuid(uuidText);
        telemetryHandleInUse = handle;
        telemetryReadable = true;
        readCharacteristic(handle, uuidText);  // this time the values are taken
      } else if (present) {
        Serial.println("Not found anywhere else. Staying with the usual characteristic.");
        telemetryHandleInUse = handle;
      }
      if (!linkUp) return false;
    }

    // 3. Listen.
    telemetryPollOnly = false;
    if (telemetryHandleInUse != 0) {
      primaryCharacteristicFound = true;
      if (properties & canPush) {
        Serial.println("Subscribing to live telemetry...");
        if (!subscribeCharacteristic(0, handle, properties, uuidText)) {
          Serial.println("ERROR: could not subscribe to telemetry.");
          return false;
        }
      } else {
        Serial.println("This characteristic cannot notify. The bridge will read it every few seconds.");
        watch(0, handle, uuidText);
        telemetryPollOnly = true;
      }
      listening = 1;
    } else {
      Serial.println("No tile list found. Listening to the first characteristics that notify. See /gatt, /raw and /dump.");
      listening = listenToFirstNotifiers();
    }
  }
  diag.taskHeartbeatAt = millis();

  if (!linkUp) return false;
  if (listening == 0) {
    Serial.println("ERROR: the InSight offers nothing to subscribe to.");
    return false;
  }

  unsigned long now = millis();
  diag.connectedAt = now;
  diag.lastNotifyAt = now;
  lastProbeAt = now;
  bump(diag.connects);
  heapLowestAtConnect = ESP.getMinFreeHeap();
  connected = true;

  requestRelaxedConnectionParams();
  printHeap("InSight connect");

  Serial.println();
  Serial.println("SUCCESS.");
  Serial.println("Waiting for live InSight data...");
  return true;
}


// =======================================================
// JSON API
// =======================================================

void handleData() {

  String json = "{";
  json.reserve(1900);  // v0.7.4: room for the tile list


  // CO2

  json += "\"co2\":";

  if (isnan(latestCO2)) {
    json += "null";
  } else {
    json +=
      String(
        latestCO2,
        0
      );
  }


  // Temperature

  json +=
    ",\"roomTempF\":";

  if (
    isnan(latestRoomTempF)
  ) {
    json += "null";
  } else {
    json +=
      String(
        latestRoomTempF,
        1
      );
  }


  // Humidity

  json +=
    ",\"humidity\":";

  if (
    isnan(latestHumidity)
  ) {
    json += "null";
  } else {
    json +=
      String(
        latestHumidity,
        1
      );
  }


  // VOC

  json +=
    ",\"voc\":";

  if (isnan(latestVOC)) {
    json += "null";
  } else {
    json += String(latestVOC, 0);
  }


  // Bridge identity

  json += ",\"bridge\":\"" + bridgeName + "\"";
  json += ",\"hostname\":\"" + bridgeHostname + "\"";
  json += ",\"apiVersion\":1";
  json += ",\"insightIdentityConfirmed\":";
  json += telemetryIdentityConfirmed ? "true" : "false";


  // BLE status

  json +=
    ",\"insightConnected\":";

  json +=
    connected
      ? "true"
      : "false";


  // Data age

  json +=
    ",\"dataAgeSeconds\":";

  if (
    lastTelemetryMillis == 0
  ) {
    json += "null";
  } else {
    json +=
      String(
        (
          millis() -
          lastTelemetryMillis
        ) / 1000
      );
  }


  // Wi-Fi signal

  json +=
    ",\"wifiRSSI\":";

  json +=
    String(
      WiFi.RSSI()
    );

  // v0.7.4: every tile the InSight sends, as it sends it
  appendTilesJson(json);

  json += "}";


  server.sendHeader(
    "Access-Control-Allow-Origin",
    "*"
  );


  server.send(
    200,
    "application/json",
    json
  );

  // v0.6.5: close our side now. WebServer serves one client at a time and
  // otherwise waits up to 5 s for the client to hang up before accepting the
  // next one, so a second poller (Sentinel, a browser) locked Home Assistant out.
  server.client().stop();
}


// =======================================================
// Simple browser page
// =======================================================

void handleRoot() {

  String page =
    "<!DOCTYPE html>"
    "<html>"
    "<head>"
    "<meta name='viewport' "
    "content='width=device-width,initial-scale=1'>"
    "<title>TelegrahamTested InSight Bridge</title>"
    "</head>"
    "<body>"
    "<h2>TelegrahamTested InSight Bridge</h2>"
    "<p>" + bridgeName + " is online.</p>"
    "<p>Telemetry API:</p>"
    "<p><a href='/insight'>/insight</a></p>"
    "<p>Diagnostics: <a href='/notify'>/notify</a> &middot; <a href='/provider'>/provider</a> &middot; <a href='/raw'>/raw</a> &middot; "
    "<a href='/dump'>/dump</a> &middot; <a href='/gatt'>/gatt</a> &middot; <a href='/diag'>/diag</a></p>"
    "<p><a href='/update'>Update firmware</a> (" FW_VERSION ")</p>"
    "</body>"
    "</html>";


  server.send(
    200,
    "text/html",
    page
  );

  server.client().stop();  // v0.6.5: see handleData()
}


// =======================================================
// Diagnostics API (v0.7.0)
//
//   /diag  bridge and Bluetooth health counters (JSON)
//   /gatt  the InSight's services and characteristics
//   /raw   latest raw payload from each characteristic, as hex
//
// /insight above is unchanged (apiVersion 1).
// =======================================================

unsigned long secondsSince(unsigned long then) {
  return (millis() - then) / 1000;
}

const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout (power dip)";
    case ESP_RST_EXT: return "reset pin";
    default: return "other";
  }
}

void appendJsonNumber(String& json, const char* key, unsigned long value) {
  json += ",\"";
  json += key;
  json += "\":";
  json += String(value);
}

void handleInsight() {
  bump(diag.httpRequests);
  handleData();
}

void handleDiag() {
  bump(diag.httpRequests);

  bool isConnected = connected;
  String json;
  json.reserve(1200);

  json += "{\"firmware\":\"";
  json += FW_VERSION;
  json += "\"";
  appendJsonNumber(json, "uptimeSeconds", millis() / 1000);
  appendJsonNumber(json, "bootCount", persisted.bootCount);
  json += ",\"resetReason\":\"";
  json += resetReasonText();
  json += "\",\"lastRestartReason\":\"";
  json += previousRestartReason;
  json += "\"";
  appendJsonNumber(json, "heapFree", ESP.getFreeHeap());
  appendJsonNumber(json, "heapLargest", ESP.getMaxAllocHeap());
  appendJsonNumber(json, "heapMinFree", ESP.getMinFreeHeap());
  appendJsonNumber(json, "heapMinFreeAtConnect", heapLowestAtConnect);
  appendJsonNumber(json, "wifiRxBufferLimit", (unsigned long)wifiRxBufferLimit);
  appendJsonNumber(json, "bleTaskStackFree", insightTaskHandle != nullptr ? uxTaskGetStackHighWaterMark(insightTaskHandle) : 0);
  json += ",\"wifiRSSI\":";
  json += String(WiFi.RSSI());
  appendJsonNumber(json, "wifiReconnects", diag.wifiReconnects);
  appendJsonNumber(json, "httpRequests", diag.httpRequests);

  json += ",\"ble\":{\"state\":\"";
  json += diag.state != nullptr ? diag.state : "starting";
  json += "\",\"insightRSSI\":";
  json += String((int)foundRSSI);
  json += ",\"primaryCharacteristicFound\":";
  json += primaryCharacteristicFound ? "true" : "false";
  json += ",\"telemetrySource\":\"";
  json += telemetrySourceUUID;
  json += "\"";
  appendJsonNumber(json, "scans", diag.scans);
  appendJsonNumber(json, "connectAttempts", diag.connectAttempts);
  appendJsonNumber(json, "connectFailures", diag.connectFailures);
  appendJsonNumber(json, "connects", diag.connects);
  appendJsonNumber(json, "disconnects", diag.disconnects);
  appendJsonNumber(json, "lastDisconnectCode", diag.lastDisconnectReason);
  json += ",\"lastDisconnectReason\":\"";
  json += disconnectReasonText(diag.lastDisconnectReason);
  json += "\",\"secondsSinceDisconnect\":";
  json += diag.disconnects > 0 ? String(secondsSince(diag.lastDisconnectAt)) : String("null");
  json += ",\"linkSeconds\":";
  json += isConnected ? String(secondsSince(diag.connectedAt)) : String("null");
  appendJsonNumber(json, "staleRecoveries", diag.staleRecoveries);
  appendJsonNumber(json, "notifications", diag.notifications);
  json += ",\"secondsSinceNotification\":";
  json += diag.notifications > 0 ? String(secondsSince(diag.lastNotifyAt)) : String("null");
  appendJsonNumber(json, "telemetryPayloads", diag.telemetryPayloads);
  json += asbMode ? ",\"protocol\":\"asb\"" : ",\"protocol\":\"tile-list\"";
  appendJsonNumber(json, "asbDatasetsDecoded", asbDatasetsDecoded);
  appendJsonNumber(json, "asbDecodeErrors", asbDecodeErrors);
  appendJsonNumber(json, "tiles", tileCount);
  json += ",\"tileListUuid\":\"";
  json += tileListUuid;
  json += "\"";
  appendJsonNumber(json, "probeReads", diag.probeReads);
  json += ",\"connIntervalMs\":";
  json += String(diag.connIntervalMs, 2);
  json += "}}";

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
  server.client().stop();
}

// The table is read when asked for, not on every connection (v0.7.1).
void handleGatt() {
  bump(diag.httpRequests);

  // insightTask owns the Bluetooth link, so ask it and wait for the answer.
  if (connected) {
    gattTableReady = false;
    gattTableRequested = true;
    unsigned long start = millis();
    while (!gattTableReady && millis() - start < 6000) {
      delay(50);
    }
    gattTableRequested = false;
  }

  String table;
  if (captureMutex != nullptr && xSemaphoreTake(captureMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    table = std::move(gattTable);
    gattTable = String();
    xSemaphoreGive(captureMutex);
  }
  bool haveTable = table.length() > 0;
  if (!haveTable) {
    table = connected
      ? "The bridge is busy. Reload this page in a few seconds.\n"
      : "No GATT table yet. The bridge isn't connected to the InSight Pro right now.\n";
  }

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain; charset=utf-8", table);
  server.client().stop();

  // In fallback mode the link may not stay up, so keep the last table.
  if (haveTable && !primaryCharacteristicFound && captureMutex != nullptr &&
      xSemaphoreTake(captureMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (gattTable.length() == 0) gattTable = std::move(table);
    xSemaphoreGive(captureMutex);
  }
}

// 16 bytes per line: offset, hex, printable ASCII.
void appendHexDump(String& out, const uint8_t* data, size_t length) {
  char line[96];
  for (size_t offset = 0; offset < length; offset += 16) {
    int n = snprintf(line, sizeof(line), "%04x  ", (unsigned)offset);
    for (size_t i = 0; i < 16; i++) {
      if (offset + i < length) {
        n += snprintf(line + n, sizeof(line) - n, "%02x ", data[offset + i]);
      } else {
        n += snprintf(line + n, sizeof(line) - n, "   ");
      }
    }
    n += snprintf(line + n, sizeof(line) - n, " |");
    for (size_t i = 0; i < 16 && offset + i < length; i++) {
      uint8_t b = data[offset + i];
      line[n++] = (b >= 0x20 && b < 0x7f) ? (char)b : '.';
    }
    line[n++] = '|';
    line[n++] = '\n';
    line[n] = '\0';
    out += line;
  }
}

// Lists every "insight::NAME" key in a payload with its length-prefixed value,
// whether or not the bridge knows the key. Returns how many it found.
int appendInsightKeys(String& out, const uint8_t* data, size_t length) {
  static const char marker[] = "insight::";
  const size_t markerLength = sizeof(marker) - 1;
  int found = 0;

  for (size_t i = 0; i + markerLength <= length; i++) {
    if (memcmp(data + i, marker, markerLength) != 0) continue;

    size_t end = i;
    while (end < length && (isalnum(data[end]) || data[end] == '_' || data[end] == ':')) end++;

    out += "  ";
    for (size_t k = i; k < end; k++) out += (char)data[k];

    if (end < length) {
      size_t valueLength = data[end];
      size_t valueStart = end + 1;
      if (valueLength >= 1 && valueLength <= 20 && valueStart + valueLength <= length) {
        out += " = ";
        for (size_t k = 0; k < valueLength; k++) {
          uint8_t b = data[valueStart + k];
          out += (b >= 0x20 && b < 0x7f) ? (char)b : '.';
        }
      }
    }
    out += "\n";
    found++;
    i = end;
  }
  return found;
}

void handleRaw() {
  bump(diag.httpRequests);

  static CapturedPayload copy;  // loop task only; too large for the stack
  String out;
  out.reserve(3072);

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");

  out += "InSight Bridge ";
  out += FW_VERSION;
  out += " raw capture\n";
  out += "Latest payload from each characteristic the bridge listens to.\n";
  out += "Telemetry source: ";
  out += telemetrySourceUUID[0] != '\0' ? telemetrySourceUUID : "none recognized yet";
  out += "\n";
  server.sendContent(out);

  int shown = 0;
  for (size_t i = 0; i < CAPTURE_SLOTS; i++) {
    bool have = false;
    if (captureMutex != nullptr && xSemaphoreTake(captureMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (captures[i].used) {
        copy = captures[i];
        have = true;
      }
      xSemaphoreGive(captureMutex);
    }
    if (!have) continue;
    shown++;

    char head[220];
    snprintf(head, sizeof(head),
             "\n[%d] characteristic %s  handle 0x%04x  %s  %u bytes  received %lu times  last %lu s ago\n",
             shown, copy.uuid, (unsigned)copy.handle, copy.isNotify ? "notification" : "read",
             (unsigned)copy.length, (unsigned long)copy.count, secondsSince(copy.at));
    out = head;
    appendHexDump(out, copy.data, copy.length);
    out += "keys:\n";
    if (appendInsightKeys(out, copy.data, copy.length) == 0) out += "  (no insight:: keys in this payload)\n";
    server.sendContent(out);
  }

  if (shown == 0) server.sendContent("\nNothing captured yet.\n");
  server.sendContent("");  // ends the chunked response
  server.client().stop();
}


// /dump (v0.7.3): reads every readable characteristic once and shows the
// bytes. Run it before and after an InSight firmware update to see what moved.
// It takes about 20 seconds, and other requests wait while it runs.
void handleDump() {
  bump(diag.httpRequests);

  String out;
  out.reserve(3072);

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");

  out += "InSight Bridge ";
  out += FW_VERSION;
  out += " full read\n";
  out += "Every characteristic the InSight offers, read once.\n";
  server.sendContent(out);

  if (!connected) {
    server.sendContent("\nThe bridge isn't connected to the InSight Pro right now.\n");
    server.sendContent("");
    server.client().stop();
    return;
  }

  int listed = 0;
  int answered = 0;
  String lastService;
  dumpRestart = true;

  for (int i = 0; i < 400; i++) {
    dumpDone = false;
    dumpWanted = true;
    unsigned long start = millis();
    while (!dumpDone && millis() - start < 15000) {
      delay(20);
    }
    if (!dumpDone) {
      dumpWanted = false;
      server.sendContent("\nStopped: no answer from the Bluetooth side (the link may have dropped). Try again.\n");
      break;
    }
    if (!dumpEntry.exists) break;  // end of the list
    listed++;

    out = "";
    if (lastService != dumpEntry.service) {
      lastService = dumpEntry.service;
      out += "\nservice ";
      out += dumpEntry.service;
      out += "\n";
    }

    char head[120];
    snprintf(head, sizeof(head), "\n  0x%04x  %s %s\n", (unsigned)dumpEntry.handle, dumpEntry.uuid,
             propertiesText(dumpEntry.properties).c_str());
    out += head;

    if (!dumpEntry.attempted) {
      out += "  (not readable)\n";
    } else if (!dumpEntry.answered) {
      out += "  (no answer)\n";
    } else if (dumpEntry.status != ESP_GATT_OK) {
      snprintf(head, sizeof(head), "  (read refused, status 0x%02x)\n", (unsigned)dumpEntry.status);
      out += head;
    } else {
      answered++;
      snprintf(head, sizeof(head), "  %u bytes\n", (unsigned)dumpEntry.length);
      out += head;
      appendHexDump(out, dumpEntry.data, dumpEntry.length);
      appendInsightKeys(out, dumpEntry.data, dumpEntry.length);
    }
    server.sendContent(out);
  }

  char foot[80];
  snprintf(foot, sizeof(foot), "\n%d characteristics, %d read.\n", listed, answered);
  server.sendContent(foot);
  server.sendContent("");  // ends the chunked response
  server.client().stop();
}


// =======================================================
// Start Wi-Fi (normal boot with saved settings)
// =======================================================

// =======================================================
// /provider (v0.7.8): the InSight's controller discovery and links
//
// Reads datasets 17 (provider discovery status), 18 (provider links config) and
// 19 (provider links status) with the same read requests the AvidAqua app uses.
// Read-only: nothing on the InSight changes.
// =======================================================

void handleProvider() {
  bump(diag.httpRequests);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");

  String out = "InSight Bridge ";
  out += FW_VERSION;
  out += " controller discovery and links (read only)\n";
  if (!asbMode || !linkUp) {
    out += "\nThe InSight is not connected with the ASB protocol right now. Try again in a minute.\n";
    server.sendContent(out);
    server.sendContent("");
    server.client().stop();
    return;
  }
  server.sendContent(out);

  const uint16_t datasets[] = { 17, 18, 19 };
  const char* titles[] = { "provider discovery status", "provider links config", "provider links status" };
  for (int i = 0; i < 3; i++) {
    out = "\n== dataset ";
    out += String(datasets[i]);
    out += ": ";
    out += titles[i];
    out += "\n";
    // Up to 3 tries: right after a reconnect, or while the InSight is busy, a read sometimes
    // gets no answer (seen in testing); asking again usually works.
    bool answered = false;
    bool got = false;
    for (int attempt = 0; attempt < 3 && !got; attempt++) {
      if (attempt > 0) delay(1000);
      asbProbeDone = false;
      asbProbeWanted = datasets[i];
      unsigned long start = millis();
      while (!asbProbeDone && millis() - start < 30000) delay(20);
      if (!asbProbeDone) {
        asbProbeWanted = ASB_NO_DATASET;
        break;  // the Bluetooth side is stuck; more tries would only wait longer
      }
      answered = true;
      got = asbProbeOk;
    }
    if (got) {
      appendDatasetText(asbProbeBytes, asbProbeLength, out);
    } else if (!answered) {
      out += "  (no answer from the Bluetooth side)\n";
    } else {
      out += "  (the InSight did not send it after 3 tries, or it is larger than 1536 bytes)\n";
    }
    server.sendContent(out);
  }
  server.sendContent("");
  server.client().stop();
}


// =======================================================
// /notify (v0.7.6)
// =======================================================

void appendWallTime(String& out, time_t t) {
  if (t == 0) { out += "clock not set"; return; }
  struct tm local;
  localtime_r(&t, &local);
  char text[24];
  strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
  out += text;
}

// Little-endian 32-bit floats that look like measurements, tried at every
// 2-byte step. Most offsets give nonsense; only plausible values are listed.
void appendPlausibleFloats(String& out, const uint8_t* data, size_t length) {
  bool any = false;
  for (size_t o = 0; o + 4 <= length; o += 2) {
    float f;
    memcpy(&f, data + o, 4);
    float a = fabsf(f);
    if (!isfinite(f) || a < 0.01f || a > 100000.0f) continue;
    char item[40];
    snprintf(item, sizeof(item), "%s@%u=%.3f", any ? "  " : "float32:  ", (unsigned)o, f);
    out += item;
    any = true;
  }
  if (any) out += "\n";
}

void handleNotify() {
  bump(diag.httpRequests);
  if (server.hasArg("clear")) {
    clearNotifyLog();
    server.sendHeader("Location", "/notify");
    server.send(303, "text/plain", "Cleared.");
    server.client().stop();
    return;
  }

  static NotifyLogEntry copy;  // loop task only; too large for the stack
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");

  String out;
  out.reserve(1024);
  out += "InSight Bridge ";
  out += FW_VERSION;
  out += " notification log\n";
  out += "Every notification received, newest first. Identical repeats are counted, not listed again.\n";
  out += "Now: ";
  appendWallTime(out, wallClockNow());
  out += "   uptime ";
  out += String(millis() / 1000);
  out += " s   notifications since clear: ";
  out += String((unsigned long)notifyLogTotal);
  out += "\nListening to:\n";
  bool listening = false;
  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
    if (watched[i].handle == 0) continue;
    char line[80];
    snprintf(line, sizeof(line), "  0x%04x  %s\n", (unsigned)watched[i].handle, watched[i].uuid);
    out += line;
    listening = true;
  }
  if (!listening) out += "  nothing (InSight not connected)\n";
  out += "Clear the log: /notify?clear=1\n";
  server.sendContent(out);

  int shown = 0;
  for (size_t k = 1; k <= NOTIFY_LOG_ENTRIES; k++) {
    bool have = false;
    if (captureMutex != nullptr && xSemaphoreTake(captureMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      const NotifyLogEntry& e = notifyLog[(notifyLogNext + NOTIFY_LOG_ENTRIES - k) % NOTIFY_LOG_ENTRIES];
      if (e.used) {
        copy = e;
        have = true;
      }
      xSemaphoreGive(captureMutex);
    }
    if (!have) continue;
    shown++;

    out = "\n";
    appendWallTime(out, copy.wallFirst);
    char head[200];
    snprintf(head, sizeof(head), "  (%lu s ago)  handle 0x%04x  %s  %u bytes",
             secondsSince(copy.firstAt), (unsigned)copy.handle, watchedUuid(copy.handle),
             (unsigned)copy.fullLength);
    out += head;
    if (copy.fullLength > copy.length) {
      out += " (first ";
      out += String((unsigned)copy.length);
      out += " kept)";
    }
    if (copy.repeats > 0) {
      out += "\n  repeated ";
      out += String((unsigned long)copy.repeats);
      out += " more times, last ";
      appendWallTime(out, copy.wallLast);
      out += " (";
      out += String(secondsSince(copy.lastAt));
      out += " s ago)";
    }
    out += "\n";
    appendHexDump(out, copy.data, copy.length);
    appendPlausibleFloats(out, copy.data, copy.length);
    server.sendContent(out);
  }

  if (shown == 0) server.sendContent("\nNo notifications yet.\n");
  server.sendContent("");
  server.client().stop();
}


// =======================================================
// /update (v0.7.6)
// =======================================================

String loadOtaPassword() {
  Preferences settings;
  if (!settings.begin("tt-insight", true)) return "";
  String pass = settings.getString("otapass", "");
  settings.end();
  return pass;
}

String htmlEscape(const String& in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '\'') out += "&#39;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// Light theme, like the other Sentinel pages.
void sendUpdateHtml(int code, const String& body) {
  String page =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Update " + htmlEscape(bridgeName) + "</title>"
    "<style>body{font-family:-apple-system,system-ui,sans-serif;background:#f6f7f9;color:#1d2430;margin:0;padding:20px}"
    ".card{background:#fff;border:1px solid #dde1e7;border-radius:10px;padding:18px;max-width:520px;margin:auto}"
    "h2{margin-top:0}input,button{font-size:16px;padding:9px;margin:6px 0;width:100%;box-sizing:border-box}"
    "button{background:#1f6feb;color:#fff;border:0;border-radius:6px}button:disabled{background:#9db8e8}"
    ".muted{color:#5b6573;font-size:14px}progress{width:100%;height:18px}</style></head><body><div class='card'>" +
    body + "</div></body></html>";
  server.send(code, "text/html", page);
}

bool checkOtaAuth() {
  String pass = loadOtaPassword();
  if (pass.length() == 0) return false;
  return server.authenticate("admin", pass.c_str());
}

void handleUpdatePage() {
  bump(diag.httpRequests);
  String pass = loadOtaPassword();

  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* spare = esp_ota_get_next_update_partition(nullptr);
  String info = "<p class='muted'>Running " FW_VERSION " from slot ";
  info += running != nullptr ? running->label : "?";
  if (spare != nullptr) {
    info += ". Room for new firmware: ";
    info += String(spare->size / 1024);
    info += " KB.</p>";
  } else {
    info += ".</p><p><b>This bridge has no spare firmware slot.</b> Install v0.7.6 or later once over USB; "
            "after that, updates work from this page.</p>";
  }

  if (pass.length() == 0) {
    sendUpdateHtml(200,
      "<h2>Set an update password</h2>" + info +
      "<p>Updating firmware over Wi-Fi needs a password. The user name is <b>admin</b>.</p>"
      "<form method='POST' action='/update/password'>"
      "<input type='password' name='p1' placeholder='New password (8 or more characters)' minlength='8' required>"
      "<input type='password' name='p2' placeholder='Same password again' minlength='8' required>"
      "<button type='submit'>Save password</button></form>"
      "<p class='muted'>Forgot it? Connect the bridge by USB and send <code>TTOTARESET</code>.</p>");
    return;
  }

  if (!checkOtaAuth()) {
    server.requestAuthentication(BASIC_AUTH, "InSight Bridge update", "Password required.");
    return;
  }
  if (spare == nullptr) {
    sendUpdateHtml(200, "<h2>Update firmware</h2>" + info);
    return;
  }

  sendUpdateHtml(200,
    "<h2>Update firmware</h2>" + info +
    "<p>Choose the bridge firmware file (<code>.bin</code>, not the installer page). "
    "The bridge stops reading the InSight while the file uploads, then restarts. "
    "If the new firmware fails to start, the bridge goes back to this one.</p>"
    "<input type='file' id='f' accept='.bin'>"
    "<button id='go'>Upload and install</button>"
    "<progress id='bar' value='0' max='100' hidden></progress><p id='msg' class='muted'></p>"
    "<script>"
    "var go=document.getElementById('go');"
    "go.onclick=function(){"
    "var f=document.getElementById('f').files[0],m=document.getElementById('msg'),b=document.getElementById('bar');"
    "if(!f){m.textContent='Choose a .bin file first.';return;}"
    "var d=new FormData();d.append('firmware',f,f.name);var x=new XMLHttpRequest();"
    "x.open('POST','/update');b.hidden=false;go.disabled=true;m.textContent='Uploading...';"
    "x.upload.onprogress=function(e){if(e.lengthComputable)b.value=100*e.loaded/e.total;};"
    "x.onload=function(){m.textContent=x.responseText;if(x.status==200){"
    "setTimeout(function(){location.href='/';},20000);}else{go.disabled=false;}};"
    "x.onerror=function(){m.textContent='Upload failed. Check the connection and try again.';go.disabled=false;};"
    "x.send(d);};"
    "</script>");
}

void handleUpdatePassword() {
  bump(diag.httpRequests);
  // Once a password exists, changing it needs the current one.
  if (loadOtaPassword().length() > 0 && !checkOtaAuth()) {
    server.requestAuthentication(BASIC_AUTH, "InSight Bridge update", "Password required.");
    return;
  }
  String p1 = server.arg("p1");
  String p2 = server.arg("p2");
  if (p1.length() < 8 || p1.length() > 64 || p1 != p2) {
    sendUpdateHtml(400, "<h2>Password not saved</h2><p>The two entries must match and be 8 to 64 characters.</p>"
                        "<p><a href='/update'>Try again</a></p>");
    return;
  }
  Preferences settings;
  bool ok = settings.begin("tt-insight", false) && settings.putString("otapass", p1) > 0;
  settings.end();
  if (!ok) {
    sendUpdateHtml(500, "<h2>Password not saved</h2><p>The bridge could not write it to memory.</p>");
    return;
  }
  sendUpdateHtml(200, "<h2>Password saved</h2><p>User name <b>admin</b>, and the password you chose.</p>"
                      "<p><a href='/update'>Continue to the update page</a></p>");
}

// Called for each piece of the uploaded file.
void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();

  if (upload.status == UPLOAD_FILE_START) {
    otaFailed = false;
    otaError = "";
    otaAuthorized = checkOtaAuth();
    if (!otaAuthorized) {
      otaFailed = true;
      otaError = "Password required.";
      return;
    }
    Serial.printf("Firmware upload started: %s\n", upload.filename.c_str());
    otaInProgress = true;
    // Give the Bluetooth task a moment to drop the InSight link.
    for (int i = 0; i < 50 && linkUp; i++) delay(100);
    // An earlier upload that stopped partway (browser closed, Wi-Fi drop) can leave the updater busy, and
    // Update.begin() then refuses with "No Error". Clear it first.
    if (Update.isRunning()) Update.abort();
    if (otaReserve) { free(otaReserve); otaReserve = nullptr; }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      otaFailed = true;
      otaError = String("Could not start: ") + Update.errorString();
    }
    return;
  }

  if (!otaAuthorized || otaFailed) return;

  if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      otaFailed = true;
      otaError = String("Write failed: ") + Update.errorString();
      Update.abort();
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) {
      otaFailed = true;
      otaError = String("Not installed: ") + Update.errorString();
    } else {
      Serial.printf("Firmware upload complete: %u bytes.\n", (unsigned)upload.totalSize);
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    otaFailed = true;
    otaError = "Upload interrupted.";
    Update.abort();
  }
}

// Called once the whole request has arrived.
void handleUpdateDone() {
  bump(diag.httpRequests);
  if (!otaAuthorized) {
    otaInProgress = false;
    server.requestAuthentication(BASIC_AUTH, "InSight Bridge update", "Password required.");
    return;
  }
  if (otaFailed || !Update.isFinished()) {
    otaInProgress = false;  // the Bluetooth task reconnects to the InSight
    if (Update.isRunning()) Update.abort();
    String why = otaError.length() > 0 ? otaError : String("No firmware file arrived.");
    server.send(500, "text/plain", "Update failed. " + why + " The bridge is still running its old firmware.");
    server.client().stop();
    return;
  }
  server.send(200, "text/plain", "Installed. The bridge is restarting; this page returns in about 20 seconds.");
  server.client().stop();
  delay(500);
  restartBridge("firmware-update");
}


void startMDNSIfNeeded() {
  if (WiFi.status() != WL_CONNECTED || mdnsStarted) return;

  if (MDNS.begin(bridgeHostname.c_str())) {
    MDNS.addService("tt-insight", "tcp", 80);
    MDNS.addServiceTxt("tt-insight", "tcp", "model", "InSight-Pro-Bridge");
    MDNS.addServiceTxt("tt-insight", "tcp", "api", "1");
    MDNS.addServiceTxt("tt-insight", "tcp", "name", bridgeName.c_str());
    mdnsStarted = true;
    Serial.print("mDNS: http://");
    Serial.print(bridgeHostname);
    Serial.println(".local");
  }
}

void connectWiFi() {
  Serial.println();
  Serial.print("Connecting to Wi-Fi SSID: ");
  Serial.println(wifiSSID);

  WiFi.setHostname(bridgeHostname.c_str());  // must precede mode()/begin()
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());
  lastWiFiAttempt = millis();

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start <= 30000) {
    handleSerialCommands();
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println();
    Serial.println("Wi-Fi connection timeout. BLE bridge will continue; Wi-Fi retry runs in background.");
    return;
  }

  Serial.println();
  Serial.println("Wi-Fi connected.");
  Serial.print("IP address: ");
  Serial.println(WiFi.localIP());
  Serial.print("Telemetry API: http://");
  Serial.print(WiFi.localIP());
  Serial.println("/insight");
  startMDNSIfNeeded();
}

// =======================================================
// Setup HTTP server
// =======================================================

void startWebServerIfNeeded() {

  // lwIP sockets are not safe to create until the Wi-Fi/network
  // stack is up. A freshly erased bridge has no credentials, so
  // provisioning must be allowed to run with no HTTP server.
  if (WiFi.status() != WL_CONNECTED || webServerStarted) {
    return;
  }

  if (!webServerConfigured) {
    server.on(
      "/",
      HTTP_GET,
      handleRoot
    );

    server.on(
      "/insight",
      HTTP_GET,
      handleInsight
    );

    server.on("/diag", HTTP_GET, handleDiag);
    server.on("/gatt", HTTP_GET, handleGatt);
    server.on("/raw", HTTP_GET, handleRaw);
    server.on("/dump", HTTP_GET, handleDump);
    server.on("/notify", HTTP_GET, handleNotify);           // v0.7.6
    server.on("/provider", HTTP_GET, handleProvider);       // v0.7.8
    server.on("/update", HTTP_GET, handleUpdatePage);       // v0.7.6
    server.on("/update/password", HTTP_POST, handleUpdatePassword);
    server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);

    // v0.7.6: wall-clock time for /notify, so packets can be matched with
    // what the InSight's screen showed. US Eastern time.
    configTzTime("EST5EDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");

    webServerConfigured = true;
  }

  server.begin();
  webServerStarted = true;

  Serial.println(
    "HTTP server started."
  );
}


// =======================================================
// InSight Bluetooth task (v0.7.0)
//
// Owns the whole lifecycle: scan in short windows, connect, discover,
// subscribe, then supervise the link. Its blocking calls never stall loop(),
// which serves HTTP, serial and Wi-Fi.
//
// What changed from v0.6.x, and why:
//   - One BLEClient is created once and reused. v0.6.x created a new client,
//     and a new callbacks object, on every connection attempt and never freed
//     them, so each reconnect cost memory until Bluetooth could not allocate.
//   - Scans run in 10 s windows that report every advertisement. The old
//     endless scan reported each device once and kept every device it heard.
//   - The link is supervised: if notifications stop, the bridge reads the
//     value directly, then reconnects, instead of waiting forever.
//   - If this task stops making progress for 2 minutes, loop() restarts the
//     bridge.
// =======================================================

unsigned long staleLimitMs() {
  unsigned long limit = STALE_BASE_MS * (1UL + consecutiveStaleRecoveries);
  return limit > STALE_MAX_MS ? STALE_MAX_MS : limit;
}

// Runs about once a second while connected.
void superviseConnection() {
  // v0.7.7: renew the ASB subscription, as the AvidAqua app does.
  if (asbMode && linkUp && millis() - asbSubscribedAt > ASB_RESUBSCRIBE_MS) {
    if (!asbSubscribe()) Serial.println("Note: the InSight did not confirm the renewed subscription.");
    diag.taskHeartbeatAt = millis();
  }

  unsigned long lastNotify = diag.lastNotifyAt;  // read before millis(): the Bluetooth task updates it
  unsigned long now = millis();
  unsigned long silentMs = now - lastNotify;

  // A characteristic that cannot notify is read every few seconds instead.
  if (telemetryPollOnly && linkUp && now - lastProbeAt > 5000 && !readsGoUnanswered) {
    lastProbeAt = now;
    uint16_t handle = telemetryHandleInUse;
    if (handle != 0 && readCharacteristic(handle, watchedUuid(handle))) {
      diag.lastNotifyAt = millis();  // counts as fresh data
    }
    diag.taskHeartbeatAt = millis();
    return;
  }

  // Quiet for a minute: read the value directly so data keeps flowing.
  if (silentMs > PROBE_AFTER_SILENCE_MS && now - lastProbeAt > PROBE_EVERY_MS) {
    lastProbeAt = now;
    uint16_t handle = telemetryHandleInUse;
    if (linkUp && handle != 0 && telemetryReadable && !readsGoUnanswered) {
      readCharacteristic(handle, watchedUuid(handle));
      bump(diag.probeReads);
      diag.taskHeartbeatAt = millis();
    }
  }

  // Still no notifications: drop the link and start over with a fresh scan.
  if (linkUp && silentMs > staleLimitMs()) {
    Serial.println();
    Serial.printf("No InSight notifications for %lu s. Reconnecting.\n", silentMs / 1000);
    bump(diag.staleRecoveries);
    if (consecutiveStaleRecoveries < 11) consecutiveStaleRecoveries = consecutiveStaleRecoveries + 1;
    insightClient->disconnect();
    if (!waitForLinkDown(5000)) restartBridge("ble-disconnect-stuck");
  }
}

// v0.7.5: says so in the log when free memory reaches a new low, so the log
// shows what was going on at the time.
void reportMemoryLow() {
  static uint32_t reported = 20000;  // only below this, and only when 2 KB lower than last time
  uint32_t lowest = ESP.getMinFreeHeap();
  if (lowest + 2048 > reported) return;
  reported = lowest;
  Serial.printf("Memory low point: %u bytes free at the lowest (now %u). Uptime %lu s, InSight %s.\n",
                (unsigned)lowest, (unsigned)ESP.getFreeHeap(), millis() / 1000,
                diag.state != nullptr ? diag.state : "starting");
}

void insightTask(void* param) {
  insightClient = BLEDevice::createClient();
  insightClient->setClientCallbacks(&clientCallbacks);

  BLEScan* scanner = BLEDevice::getScan();
  scanner->setAdvertisedDeviceCallbacks(&scanCallbacks, true);  // true: report every advertisement
  scanner->setActiveScan(true);
  scanner->setInterval(SCAN_INTERVAL_MS);
  scanner->setWindow(SCAN_WINDOW_MS);

  uint8_t consecutiveConnectFailures = 0;
  uint32_t emptyScanWindows = 0;
  bool wasConnected = false;

  for (;;) {
    diag.taskHeartbeatAt = millis();
    reportMemoryLow();

    // v0.7.6: a firmware upload is running. Free the radio and memory for it.
    if (otaInProgress) {
      diag.state = "updating";
      connected = false;
      if (linkUp) {
        insightClient->disconnect();
        waitForLinkDown(5000);
      }
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    if (linkUp && connected) {
      wasConnected = true;
      diag.state = "connected";
      superviseConnection();
      if (gattTableRequested && linkUp) buildGattTable();
      if (dumpWanted && linkUp) serveDumpRequest();
      if (asbProbeWanted != ASB_NO_DATASET) {  // v0.7.8: /provider
        uint16_t dataset = asbProbeWanted;
        if (asbMode && linkUp) asbReadDataset(dataset);
        asbProbeWanted = ASB_NO_DATASET;
        asbProbeDone = true;
      }
      // About a second, in short steps so /gatt and /dump get a prompt answer.
      for (int i = 0; i < 10 && !gattTableRequested && !dumpWanted && asbProbeWanted == ASB_NO_DATASET; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
      }
      continue;
    }

    // Not connected. Discard everything from the old link.
    connected = false;
    telemetryHandleInUse = 0;

    if (wasConnected) {
      wasConnected = false;
      Serial.println();
      Serial.print("InSight Pro disconnected: ");
      Serial.println(disconnectReasonText(diag.lastDisconnectReason));
      vTaskDelay(pdMS_TO_TICKS(3000));
    }

    if (linkUp) {
      insightClient->disconnect();
      if (!waitForLinkDown(5000)) restartBridge("ble-disconnect-stuck");
    }

    // A completely fresh scan before every connection.
    if (!scanForInsight(emptyScanWindows % 30 == 0)) {
      emptyScanWindows++;
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    emptyScanWindows = 0;

    if (connectToInsight()) {
      consecutiveConnectFailures = 0;
      continue;
    }

    bump(diag.connectFailures);
    consecutiveConnectFailures++;
    if (linkUp) {
      insightClient->disconnect();
      waitForLinkDown(5000);
    }

    Serial.println();
    Serial.println("Connection failed.");

    // Repeated failures with the InSight in range can mean the Bluetooth stack
    // itself is stuck. Restart, at most once per 10 minutes of uptime.
    if (consecutiveConnectFailures >= RESTART_AFTER_CONNECT_FAILURES && millis() > 600000UL) {
      restartBridge("ble-connect-failures");
    }

    Serial.println("Retrying scan in 5 seconds...");
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
}


// =======================================================
// Setup
// =======================================================

void setup() {

  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  warmUpLogging();  // v0.7.5: before anything can run short of memory

  // v0.7.0: restart bookkeeping for /diag. RTC memory is random after a power
  // cycle, so start clean then.
  if (esp_reset_reason() == ESP_RST_POWERON || persisted.magic != PERSISTED_MAGIC) {
    persisted.magic = PERSISTED_MAGIC;
    persisted.bootCount = 0;
    persisted.restartReason[0] = '\0';
  }
  persisted.bootCount++;
  persisted.restartReason[sizeof(persisted.restartReason) - 1] = '\0';
  strlcpy(previousRestartReason, persisted.restartReason, sizeof(previousRestartReason));
  persisted.restartReason[0] = '\0';

  captureMutex = xSemaphoreCreateMutex();

  WiFi.persistent(false);  // settings live in our own NVS namespace only
  WiFi.onEvent(onWiFiEvent);

  // The installer resets the ESP32 and sends TTPROVISION during this window.
  bool requested = provisioningRequestedAtBoot();

  Serial.println();
  Serial.println("========================================");
  Serial.print(" TelegrahamTested InSight Bridge ");
  Serial.println(FW_VERSION);
  Serial.println("========================================");

  loadProvisioning();
  loadTileListUuid();  // v0.7.4: where the tile list was last found

  // v0.6.1: initialize Bluetooth before Wi-Fi. Bluetooth needs large
  // contiguous blocks; once Wi-Fi, HTTP and mDNS are up the heap is too
  // fragmented and BLEDevice::init() crashed (fixed_queue_new assert).
  // This only allocates memory. Scanning and the InSight connection
  // still start last, after Wi-Fi and network services.
  BLEDevice::init(
    bridgeName.c_str()
  );
  printHeap("Bluetooth init");
  BLEDevice::setCustomGapHandler(onGapEvent);      // connection interval in effect
  BLEDevice::setCustomGattcHandler(onGattcEvent);  // why a link closed

  if (!wifiConfigured || requested) {
    // Returns only after Wi-Fi is connected and the settings are saved.
    runProvisioningMode();
    startWebServerIfNeeded();
    startMDNSIfNeeded();
  } else {
    connectWiFi();
    startWebServerIfNeeded();
  }


  printHeap("network services");

  // BLE (initialized above). Scanning and the InSight connection run in
  // their own task so setup() finishes and loop() starts immediately.
  diag.state = "starting";
  diag.taskHeartbeatAt = millis();
  bleTaskStarted = true;
  xTaskCreatePinnedToCore(
    insightTask,
    "insight",
    7168,  // v0.7.2 used under 2 KB of 10 KB; /diag reports what is left unused (bleTaskStackFree)
    nullptr,
    1,
    &insightTaskHandle,
    ARDUINO_RUNNING_CORE
  );
}


// =======================================================
// Main loop
// =======================================================

void loop() {

  // Hold the updater's 4 KB only while Wi-Fi is up: joining a network needs that memory itself.
  bool wifiUp = WiFi.status() == WL_CONNECTED;
  if (!otaReserve && !otaInProgress && linkUp && wifiUp) otaReserve = (uint8_t*)malloc(4096);
  else if (otaReserve && !wifiUp) { free(otaReserve); otaReserve = nullptr; }

  // Handle HTTP requests

  if (webServerStarted && WiFi.status() == WL_CONNECTED) {
    server.handleClient();
  }
  handleSerialCommands();


  // Safety net: the Bluetooth task reports in at least every few seconds,
  // and within 30 s even while connecting. Two minutes of silence means a
  // Bluetooth call hung, and a hung call can't be cancelled, so restart.
  unsigned long heartbeat = diag.taskHeartbeatAt;  // read before millis()
  if (bleTaskStarted && millis() - heartbeat > BLE_TASK_STALL_MS) {
    restartBridge("ble-task-stalled");
  }


  // Reconnect Wi-Fi if needed

  if (wifiConfigured && WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWiFiAttempt > 10000) {
      lastWiFiAttempt = millis();
      mdnsStarted = false;
      bump(diag.wifiReconnects);
      Serial.println("Wi-Fi disconnected. Reconnecting...");
      WiFi.disconnect(false, false);
      WiFi.setHostname(bridgeHostname.c_str());
      WiFi.mode(WIFI_STA);
      WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());
    }
  } else if (WiFi.status() == WL_CONNECTED) {
    startWebServerIfNeeded();
    startMDNSIfNeeded();
  }
  markFirmwareValidWhenHealthy();  // v0.7.6


  delay(
    10
  );
}
