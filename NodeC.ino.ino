#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_idf_version.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <time.h>

// ================= CONFIG =================

#define WIFI_CHANNEL 6
const char* WIFI_SSID = "DreamSP";
const char* WIFI_PASS = "12345678";
const char* BACKUP_WIFI_SSID = "new";
const char* BACKUP_WIFI_PASS = "132412312";
const char* API_URL = "https://smartfarm-cnz8.onrender.com/api/node/sync";
const char* API_TOKEN = "2ef3d41c25343bb090b48ebcb720d5d7";
const char* ROOT_CA = R"EOF(
-----BEGIN CERTIFICATE-----
MIICCTCCAY6gAwIBAgINAgPlwGjvYxqccpBQUjAKBggqhkjOPQQDAzBHMQswCQYD
VQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIG
A1UEAxMLR1RTIFJvb3QgUjQwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAw
WjBHMQswCQYDVQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2Vz
IExMQzEUMBIGA1UEAxMLR1RTIFJvb3QgUjQwdjAQBgcqhkjOPQIBBgUrgQQAIgNi
AATzdHOnaItgrkO4NcWBMHtLSZ37wWHO5t5GvWvVYRg1rkDdc/eJkTBa6zzuhXyi
QHY7qca4R9gq55KRanPpsXI5nymfopjTX15YhmUPoYRlBtHci8nHc8iMai/lxKvR
HYqjQjBAMA4GA1UdDwEB/wQEAwIBhjAPBgNVHRMBAf8EBTADAQH/MB0GA1UdDgQW
BBSATNbrdP9JNqPV2Py1PsVq8JQdjDAKBggqhkjOPQQDAwNpADBmAjEA6ED/g94D
9J+uHXqnLrmvT/aDHQ4thQEd0dlq7A/Cr8deVl5c1RxYIigL9zC2L7F8AjEA8GE8
p/SgguMh1YQdc4acLa/KNJvxn7kjNuK8YAOdgLOaVsjh4rsUecrNIdSUtUlD
-----END CERTIFICATE-----
)EOF";
constexpr uint32_t WEB_LEASE = 10000;
#define QUERY_INTERVAL 2000
#define RETRY_INTERVAL 600
#define MAX_ATTEMPTS 3
#define ONLINE_TIMEOUT 7500
#define LEVEL_TIMEOUT 4500
#define SOIL_TIMEOUT 7500
#define DEBOUNCE_MS 80

// ================= MAC ADDRESS =================

// Node A
uint8_t macA[] = {
  0xC8, 0x85, 0x41, 0x2C, 0x7E, 0xC8
};

// Node B
uint8_t macB[] = {
  0x68, 0x09, 0x47, 0xA0, 0xBA, 0xDC
};

// Expected Node C
uint8_t expectedMacC[] = {
  0xC8, 0x85, 0x41, 0x2C, 0xA5, 0xD4
};

// ================= SELECTOR SWITCH =================

const uint8_t ON_PIN[3]  = {25, 32, 18};
const uint8_t WEB_PIN[3] = {26, 33, 19};

const char* deviceName[3] = {
  "Water Valve",
  "Sprinkler",
  "Mist Valve"
};

const char* modeName[] = {
  "OFF",
  "ON",
  "WEB",
  "INVALID",
  "LOCKED"
};

// ================= PACKET TYPES =================

enum {
  QUERY  = 1,
  OPEN   = 2,
  CLOSE  = 3,
  REPORT = 4,
  LEVEL  = 5,
  SOIL   = 6
};

enum {
  MODE_OFF     = 0,
  MODE_ON      = 1,
  MODE_WEB     = 2,
  MODE_INVALID = 3,
  MODE_LOCKED  = 4
};

enum {
  FLAG_OPEN      = 1,
  FLAG_FULL      = 2,
  FLAG_SIMULATED = 4,
  FLAG_UNKNOWN   = 8
};

// ================= PACKET STRUCTURE =================

struct __attribute__((packed)) Packet {
  uint16_t magic;
  uint8_t version;
  uint8_t kind;
  uint32_t session;
  uint32_t seq;
  uint8_t flags;
  uint8_t target;
  uint8_t reserved[2];
};

static_assert(sizeof(Packet) == 16,
              "Packet size error");

struct RxMessage {
  uint8_t mac[6];
  Packet packet;
};

struct TxResult {
  uint8_t mac[6];
  bool success;
};

QueueHandle_t rxQueue;
QueueHandle_t txQueue;

// ================= DEVICE STATE =================

struct Device {

  uint8_t mode = MODE_LOCKED;
  uint8_t rawMode = MODE_LOCKED;

  bool online = false;
  bool actualOpen = false;
  bool pending = false;
  bool armed = false;
  bool offlineReported = false;

  uint8_t flags = 0;
  uint8_t attempts = 0;

  uint32_t seq = 0;
  uint32_t epoch = 0;
  uint32_t changedAt = 0;
  uint32_t lastSeen = 0;
  uint32_t lastQuery = 0;
  uint32_t lastSent = 0;

  uint32_t webLease = 0;
  uint32_t lastCommand = 0;
  Packet request = {};
};

Device devices[3];

// -1 = Unknown, 0 = Failed, 1 = Success
int8_t linkState[2] = {-1, -1};

uint32_t sessionC = 0;

bool radioReady = false;

bool levelKnown = false;
bool tankFull = false;
bool levelSimulated = false;

uint32_t lastLevel = 0;
uint32_t levelSession = 0;
uint32_t levelSeq = 0;

int soilMoisture = -1;
bool soilSimulated = false;
struct CloudState { char json[2048]; };
struct Command { uint8_t id; bool open; uint32_t session, epoch, number, expires; };
QueueHandle_t stateQ = nullptr, cmdQ = nullptr;
uint32_t lastPublish = 0, wifiStarted = 0, lastRetry = 0;
bool wifiOnline = false, connecting = false;
uint8_t wifiProfileIdx = 0; // 0 = primary (DreamSP), 1 = backup (new)
uint8_t failedAttemptsOnProfile = 0;
bool radioPaused = false;
uint8_t activeChannel = WIFI_CHANNEL;

uint32_t lastSoil = 0;
uint32_t soilSession = 0;
uint32_t soilSeq = 0;

// ================= PRINT MAC =================

void printMAC(const uint8_t* mac) {

  Serial.printf(
    "%02X:%02X:%02X:%02X:%02X:%02X\n",
    mac[0], mac[1], mac[2],
    mac[3], mac[4], mac[5]
  );
}

// ================= SELECTOR =================

uint8_t readSelector(uint8_t id) {

  bool on = digitalRead(ON_PIN[id]) == LOW;
  bool web = digitalRead(WEB_PIN[id]) == LOW;

  if (on && web) return MODE_INVALID;
  if (on) return MODE_ON;
  if (web) return MODE_WEB;

  return MODE_OFF;
}

// ================= OFFLINE STATUS =================

void markOffline(uint8_t id) {

  Device &d = devices[id];

  d.online = false;
  d.armed = false;

  if (!d.offlineReported) {

    Serial.printf(
      "[OFFLINE] %s: NO RESPONSE\n",
      deviceName[id]
    );

    d.offlineReported = true;
  }
}

// ================= SEND CALLBACK =================

void queueSendResult(
  const uint8_t* mac,
  esp_now_send_status_t status
) {

  if (!mac || !txQueue) return;

  TxResult result;

  memcpy(result.mac, mac, 6);

  result.success =
    status == ESP_NOW_SEND_SUCCESS;

  xQueueSend(txQueue, &result, 0);
}

// Support newer and older ESP32 Core 3.x

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)

void onSent(
  const wifi_tx_info_t *info,
  esp_now_send_status_t status
) {

  if (!info) return;

  queueSendResult(info->des_addr, status);
}

#else

void onSent(
  const uint8_t *mac,
  esp_now_send_status_t status
) {

  queueSendResult(mac, status);
}

#endif

// ================= LINK DIAGNOSTIC =================

void updateLinkStatus() {

  TxResult result;

  for (uint8_t i = 0; i < 16; i++) {

    if (xQueueReceive(
          txQueue,
          &result,
          0
        ) != pdTRUE) break;

    int id = -1;

    if (memcmp(result.mac, macA, 6) == 0) {
      id = 0;
    }

    if (memcmp(result.mac, macB, 6) == 0) {
      id = 1;
    }

    if (id < 0) continue;

    int8_t current =
      result.success ? 1 : 0;

    if (linkState[id] != current) {

      linkState[id] = current;

      Serial.printf(
        "[ESP-NOW] NODE %s: %s\n",
        id == 0 ? "A" : "B",
        current ? "SEND OK" : "SEND FAILED"
      );
    }
  }
}

// ================= TRANSMIT =================

void transmit(uint8_t id) {
  if (radioPaused) return;
  uint8_t ch = 0; wifi_second_chan_t secondary;
  if (esp_wifi_get_channel(&ch, &secondary) != ESP_OK || ch != activeChannel) return;

  Device &d = devices[id];

  const uint8_t* mac =
    id == 0 ? macA : macB;

  esp_err_t result = esp_now_send(
    mac,
    (uint8_t*)&d.request,
    sizeof(Packet)
  );

  d.lastSent = millis();
  d.attempts++;

  // Hide QUERY and retries

  if (d.request.kind != QUERY &&
      d.attempts == 1) {

    Serial.printf(
      "[CMD] %s -> %s | %s\n",
      deviceName[id],
      d.request.kind == OPEN
        ? "OPEN" : "CLOSE",
      result == ESP_OK
        ? "QUEUED" : "FAILED"
    );
  }
}

// ================= SAFETY CHECK =================

bool canOpen(uint8_t id) {

  if (id > 2) return false;

  Device &d = devices[id];

  if (!radioReady || radioPaused || !d.online)
    return false;

  if (d.mode != MODE_ON &&
      d.mode != MODE_WEB)
    return false;

  if (id == 0) {

    if (!levelKnown || tankFull)
      return false;

    if (levelSimulated)
      return false;

    if (millis() - lastLevel > LEVEL_TIMEOUT)
      return false;

    if (d.flags &
        (FLAG_FULL | FLAG_UNKNOWN | FLAG_SIMULATED))
      return false;
  }

  return true;
}

// ================= SEND COMMAND =================

bool sendCommand(uint8_t id, uint8_t kind) {

  if (!radioReady || id > 2)
    return false;

  Device &d = devices[id];

  if (radioPaused) return false;

  if (kind == OPEN && !canOpen(id)) {

    Serial.printf(
      "[BLOCKED] %s: OPEN NOT ALLOWED\n",
      deviceName[id]
    );

    return false;
  }

  if (++d.seq == 0) ++d.seq;

  d.request = {
    0x4346,
    1,
    kind,
    sessionC,
    d.seq,
    0,
    id,
    {0, 0}
  };

  d.pending = true;
  d.attempts = 0;
  if (kind == CLOSE) d.webLease = 0;

  if (kind == QUERY) {

    d.lastQuery = millis();
  }

  transmit(id);

  return true;
}

// ================= RECEIVE CALLBACK =================

void onReceive(
  const esp_now_recv_info_t *info,
  const uint8_t *data,
  int len
) {

  if (!info || !data) return;

  if (len != sizeof(Packet)) return;

  RxMessage message;

  memcpy(
    message.mac,
    info->src_addr,
    6
  );

  memcpy(
    &message.packet,
    data,
    sizeof(Packet)
  );

  xQueueSend(rxQueue, &message, 0);
}

// ================= PROCESS PACKET =================

void processPacket(const RxMessage &message) {

  Packet p = message.packet;

  if (p.magic != 0x4346) return;
  if (p.version != 1) return;

  if (p.session == 0 || p.seq == 0)
    return;

  bool fromA =
    memcmp(message.mac, macA, 6) == 0;

  bool fromB =
    memcmp(message.mac, macB, 6) == 0;

  if (!fromA && !fromB) return;

  // ================= WATER LEVEL =================

  if (fromB &&
      p.kind == LEVEL &&
      p.target == 2) {

    if (p.flags & ~(FLAG_FULL | FLAG_SIMULATED))
      return;

    if (p.reserved[0] || p.reserved[1])
      return;

    if (levelSession != p.session) {

      levelSession = p.session;
      levelSeq = 0;
    }

    if (p.seq <= levelSeq) return;

    levelSeq = p.seq;

    bool wasFull = tankFull;
    bool wasKnown = levelKnown;
    bool wasSimulated = levelSimulated;

    tankFull =
      (p.flags & FLAG_FULL) != 0;

    levelSimulated =
      (p.flags & FLAG_SIMULATED) != 0;

    levelKnown = true;
    lastLevel = millis();

    if (!wasKnown ||
        wasFull != tankFull ||
        wasSimulated != levelSimulated) {

      Serial.printf(
        "[WATER] %s%s\n",
        tankFull ? "FULL" : "NOT FULL",
        levelSimulated ? " (SIMULATED)" : ""
      );
    }

    if ((tankFull || levelSimulated) &&
        (!wasKnown ||
         wasFull != tankFull ||
         wasSimulated != levelSimulated)) {

      devices[0].armed = false;

      sendCommand(0, CLOSE);
    }

    return;
  }

  // ================= SOIL MOISTURE =================

  if (fromB &&
      p.kind == SOIL &&
      p.target == 2) {

    if (p.flags & ~(FLAG_UNKNOWN | FLAG_SIMULATED))
      return;

    if (p.reserved[0] > 100 || p.reserved[1])
      return;

    if (soilSession != p.session) {

      soilSession = p.session;
      soilSeq = 0;
    }

    if (p.seq <= soilSeq) return;

    soilSeq = p.seq;
    lastSoil = millis();

    int oldSoil = soilMoisture;
    soilSimulated = (p.flags & FLAG_SIMULATED) != 0;

    soilMoisture =
      (p.flags & FLAG_UNKNOWN)
        ? -1 : p.reserved[0];

    if (oldSoil != soilMoisture) {

      if (soilMoisture < 0) {

        Serial.println("[SOIL] UNKNOWN");

      } else {

        Serial.printf(
          "[SOIL] %d%%%s\n",
          soilMoisture,
          (p.flags & FLAG_SIMULATED)
            ? " (SIMULATED)" : ""
        );
      }
    }

    return;
  }

  // ================= DEVICE REPORT =================

  if (p.kind != REPORT) return;
  if (p.target > 2) return;

  if (p.target == 0 && !fromA) return;
  if (p.target != 0 && !fromB) return;

  if (p.session != sessionC) return;

  if (p.reserved[0] || p.reserved[1])
    return;

  uint8_t allowedFlags =
    p.target == 0 ? 15 : 5;

  if (p.flags & ~allowedFlags) return;

  Device &d = devices[p.target];

  if (p.seq != d.seq) return;

  bool oldOnline = d.online;
  bool oldOpen = d.actualOpen;

  uint8_t oldFlags = d.flags;

  bool wasPending = d.pending;
  uint8_t previousKind = d.request.kind;

  d.online = true;
  d.lastSeen = millis();

  d.flags = p.flags;

  d.actualOpen =
    (p.flags & FLAG_OPEN) != 0;

  d.pending = false;

  // Print online only when changed

  if (!oldOnline) {

    Serial.printf(
      "[ONLINE] %s%s\n",
      deviceName[p.target],
      d.offlineReported
        ? " - RECONNECTED" : ""
    );
  }

  d.offlineReported = false;

  // Print valve status only when changed

  if (!oldOnline ||
      oldOpen != d.actualOpen ||
      oldFlags != d.flags) {

    Serial.printf(
      "[STATUS] %s: %s | FLAGS=%d\n",
      deviceName[p.target],
      d.actualOpen ? "OPEN" : "CLOSED",
      d.flags
    );
  }

  if (p.target == 0 &&
      (p.flags &
       (FLAG_FULL | FLAG_UNKNOWN | FLAG_SIMULATED))) {

    d.armed = false;
  }

  if (wasPending &&
      previousKind == OPEN &&
      !d.actualOpen) {

    d.armed = false;
    d.webLease = 0;

    Serial.printf(
      "[WARNING] %s: OPEN NOT CONFIRMED\n",
      deviceName[p.target]
    );
  }

  // Force close when unsafe

  if (d.actualOpen &&
      (d.mode == MODE_OFF ||
       d.mode == MODE_INVALID ||
       d.mode == MODE_LOCKED ||
       (d.mode == MODE_WEB && !d.webLease) ||
       (p.target == 0 && !canOpen(0)))) {

    if (!(wasPending && previousKind == CLOSE)) {

      sendCommand(p.target, CLOSE);
    }
  }
}

// ================= SELECTOR CONTROL =================

void updateSelectors() {

  for (uint8_t i = 0; i < 3; i++) {

    Device &d = devices[i];

    uint8_t raw = readSelector(i);

    if (raw != d.rawMode) {

      d.rawMode = raw;
      d.changedAt = millis();
    }

    if (millis() - d.changedAt < DEBOUNCE_MS)
      continue;

    if (raw == d.mode) continue;

    d.mode = raw;
    d.epoch++;
    d.lastCommand = 0;
    d.webLease = 0;

    Serial.printf(
      "[SWITCH] %s -> %s\n",
      deviceName[i],
      modeName[d.mode]
    );

    if (d.mode == MODE_OFF) {

      d.armed = true;

      sendCommand(i, CLOSE);

    } else if (d.mode == MODE_ON) {

      if (d.armed && canOpen(i)) {

        d.armed = false;

        sendCommand(i, OPEN);

      } else {

        d.armed = false;

        sendCommand(i, CLOSE);

        Serial.printf(
          "[BLOCKED] %s: CHECK SAFETY / OFF FIRST\n",
          deviceName[i]
        );
      }

    } else {

      d.armed = false;

      sendCommand(i, CLOSE);
    }
  }
}

// ================= WEB CONTROL =================
// Reserved for future Dashboard connection

bool webControl(
  uint8_t id,
  bool open,
  uint32_t epoch
) {

  if (id > 2) return false;

  Device &d = devices[id];

  if (d.mode != MODE_WEB) return false;
  if (d.epoch != epoch) return false;

  if (open && d.pending && d.request.kind != QUERY) return false;
  if (open && !canOpen(id)) return false;

  return sendCommand(
    id,
    open ? OPEN : CLOSE
  );
}

// ================= RETRY AND QUERY =================

void updateCommunication() {
  if (radioPaused) return;

  uint32_t now = millis();

  for (uint8_t i = 0; i < 3; i++) {

    Device &d = devices[i];

    if (d.online &&
        now - d.lastSeen > ONLINE_TIMEOUT) {

      markOffline(i);
    }

    if (d.pending) {

      if (now - d.lastSent < RETRY_INTERVAL)
        continue;

      if (d.request.kind == OPEN &&
          !canOpen(i)) {

        sendCommand(i, CLOSE);

        continue;
      }

      if (d.attempts < MAX_ATTEMPTS) {

        transmit(i);

      } else {

        uint8_t failedKind = d.request.kind;

        d.pending = false;

        markOffline(i);

        if (failedKind == OPEN) {

          sendCommand(i, CLOSE);
        }
      }

      continue;
    }

    if (now - d.lastQuery >= QUERY_INTERVAL) {

      sendCommand(i, QUERY);
    }
  }
}

// ================= SAFETY =================

void updateSafety() {

  if (levelKnown &&
      millis() - lastLevel > LEVEL_TIMEOUT) {

    levelKnown = false;

    devices[0].armed = false;

    Serial.println(
      "[SAFETY] WATER LEVEL LOST - CLOSE VALVE"
    );

    sendCommand(0, CLOSE);
  }

  for (uint8_t i = 0; i < 3; i++) {
    Device &d = devices[i];
    if (d.webLease && millis() - d.webLease >= WEB_LEASE) {
      Serial.printf("[SAFETY] %s: WEB LEASE EXPIRED\n", deviceName[i]);
      sendCommand(i, CLOSE);
    }
  }

  if (soilMoisture >= 0 &&
      millis() - lastSoil > SOIL_TIMEOUT) {

    soilMoisture = -1;

    Serial.println("[SOIL] SENSOR OFFLINE");
  }
}

// ================= ADD PEER =================

bool addPeer(const uint8_t* mac) {

  esp_now_peer_info_t peer = {};

  memcpy(peer.peer_addr, mac, 6);

  peer.channel = 0;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;

  if (esp_now_is_peer_exist(mac))
    return true;

  return esp_now_add_peer(&peer) == ESP_OK;
}

// ================= WIFI / RENDER =================

// Pause commands while the Wi-Fi driver scans. Re-arm only after fresh reports.
void pauseRadio() {
  radioPaused = true;
  levelKnown = false;
  soilMoisture = -1;
  for (uint8_t i=0; i<3; ++i) {
    Device &d=devices[i];
    d.online=false; d.armed=false; d.pending=false; d.webLease=0;
    d.epoch++; d.lastCommand=0;
  }
}
void resumeRadio(uint8_t ch) {
  activeChannel=ch;
  xQueueReset(rxQueue);
  xQueueReset(txQueue);
  if(cmdQ) xQueueReset(cmdQ);
  radioPaused=false;
  Serial.printf("[ESP-NOW] ACTIVE CHANNEL: %u\n", ch);
  for(uint8_t i=0;i<3;i++) sendCommand(i,CLOSE);
}
void restoreChannel(){
  WiFi.disconnect(false,false);
  delay(100);
  if(esp_wifi_set_channel(WIFI_CHANNEL,WIFI_SECOND_CHAN_NONE)==ESP_OK) {
    resumeRadio(WIFI_CHANNEL);
  } else {
    Serial.println("[ESP-NOW] RESTORE FAILED - CONTROL LOCKED");
  }
}
const char* currentWifiSsid() {
  return wifiProfileIdx == 0 ? WIFI_SSID : BACKUP_WIFI_SSID;
}
const char* currentWifiPass() {
  return wifiProfileIdx == 0 ? WIFI_PASS : BACKUP_WIFI_PASS;
}
void startWifi(){
  const char* ssid = currentWifiSsid();
  const char* pass = currentWifiPass();
  if(!ssid || !ssid[0] || !strcmp(ssid,"YOUR_WIFI_NAME"))return;
  // Do not interrupt an active or unconfirmed OPEN command.
  for(uint8_t i=0;i<3;i++) {
    Device &d=devices[i];
    if(d.actualOpen || (d.pending && d.request.kind==OPEN)) {
      lastRetry=millis(); return;
    }
  }
  pauseRadio();
  connecting=true;
  wifiStarted=lastRetry=millis();
  WiFi.begin(ssid,pass);
  Serial.printf("[WIFI] CONNECTING (%s) - ESP-NOW PAUSED\n", ssid);
}
void updateWifi(){
  uint32_t now=millis();
  if(WiFi.status()==WL_CONNECTED){
    uint8_t ch=WiFi.channel();
    connecting=false;
    failedAttemptsOnProfile=0;
    if(!wifiOnline || ch!=activeChannel){
      if(!radioPaused) pauseRadio();
      wifiOnline=true;
      Serial.printf("[WIFI] CONNECTED (%s) CHANNEL: %u | LOCAL DEFAULT: %u\n", currentWifiSsid(), ch, WIFI_CHANNEL);
      Serial.println(WiFi.localIP());
      resumeRadio(ch);
      configTime(0,0,"pool.ntp.org","time.google.com");
    }
    return;
  }
  if(wifiOnline){
    wifiOnline=false; connecting=false;
    pauseRadio(); restoreChannel(); lastRetry=now;
    Serial.println("[WIFI] DISCONNECTED");
  }
  if(connecting&&now-wifiStarted>20000){
    connecting=false;
    failedAttemptsOnProfile++;
    restoreChannel(); lastRetry=now;
    Serial.printf("[WIFI] TIMEOUT (%s)\n", currentWifiSsid());
    if(failedAttemptsOnProfile>=1){
      wifiProfileIdx=(wifiProfileIdx==0)?1:0;
      failedAttemptsOnProfile=0;
      Serial.printf("[WIFI] SWITCH TO: %s\n", currentWifiSsid());
    }
  }
  if(!connecting&&now-lastRetry>10000) startWifi();
}
void publish(){
  if(!stateQ||millis()-lastPublish<2000)return;
  lastPublish=millis();
  JsonDocument j;
  j["node"]="NODE_C";
  j["session"]=sessionC;
  j["wifi"]=wifiOnline;
  j["ch"]=WiFi.channel();
  j["rssi"]=WiFi.RSSI();
  j["soil"]=soilMoisture;
  j["soilSim"]=soilSimulated;
  j["level"]=levelKnown?(tankFull?1:0):-1;
  j["levelSim"]=levelSimulated;
  j["levelAge"]=levelKnown?int32_t(millis()-lastLevel):-1;
  JsonArray arr=j["d"].to<JsonArray>();
  for(int i=0;i<3;i++){
    auto &x=devices[i];
    JsonObject v=arr.add<JsonObject>();
    v["id"]=i;
    v["name"]=deviceName[i];
    v["mode"]=x.mode;
    v["epoch"]=x.epoch;
    v["online"]=x.online;
    v["paired"]=true;
    v["open"]=x.actualOpen;
    v["flags"]=x.flags;
    v["pending"]=x.pending;
    v["age"]=x.online?int32_t(millis()-x.lastSeen):-1;
    v["lastCommand"]=x.lastCommand;
  }
  CloudState s={
  }
  ;
  if(measureJson(j)<sizeof(s.json)){
    serializeJson(j,s.json,sizeof(s.json));
    xQueueOverwrite(stateQ,&s);
  }
}
void cloudTask(void*){
  bool online=false;
  CloudState s;
  while(true){
    if(WiFi.status()!=WL_CONNECTED||time(nullptr)<1700000000||!ROOT_CA[0]||!strcmp(API_TOKEN,"YOUR_SECRET_TOKEN")){
      if(online){
        online=false;
        Serial.println("[CLOUD] OFFLINE");
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if(xQueueReceive(stateQ,&s,pdMS_TO_TICKS(1000))!=pdTRUE)continue;
    WiFiClientSecure client;
    client.setCACert(ROOT_CA);
    HTTPClient http;
    http.setConnectTimeout(2500);
    http.setTimeout(2500);
    if(!http.begin(client,API_URL)){
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    http.addHeader("Content-Type","application/json");
    http.addHeader("Authorization",String("Bearer ")+API_TOKEN);
    int status=http.POST(String(s.json));
    if(status==200){
      if(!online){
        online=true;
        Serial.println("[CLOUD] ONLINE");
      }
      JsonDocument j;
      if(!deserializeJson(j,http.getString())){
        for(JsonObject c:j["commands"].as<JsonArray>()){
          if(!c["id"].is<int>()||!c["session"].is<uint32_t>()||!c["epoch"].is<uint32_t>()||!c["number"].is<uint32_t>()||!c["expires"].is<uint32_t>())continue;
          int i=c["id"].as<int>();
          uint32_t expiry=c["expires"].as<uint32_t>();
          time_t now=time(nullptr);
          const char* action=c["action"]|"";
          if(i<0||i>2||expiry<=now||expiry>now+10||(strcmp(action,"OPEN")&&strcmp(action,"CLOSE")))continue;
          Command cmd={
            (uint8_t)i,!strcmp(action,"OPEN"),c["session"].as<uint32_t>(),c["epoch"].as<uint32_t>(),c["number"].as<uint32_t>(),expiry
          }
          ;
          xQueueSend(cmdQ,&cmd,0);
        }
      }
    }
    else if(online){
      online=false;
      Serial.printf("[CLOUD] ERROR %d\n",status);
    }
    http.end();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}
void webCommands() {
  if (!cmdQ) return;
  Command c;
  while (xQueueReceive(cmdQ, &c, 0) == pdTRUE) {
    if (c.id > 2 || c.expires <= time(nullptr)) continue;
    Device &d = devices[c.id];
    if (c.session != sessionC || c.epoch != d.epoch ||
    d.mode != MODE_WEB || c.number <= d.lastCommand) continue;
    d.lastCommand = c.number;
    if (!c.open) {
      webControl(c.id, false, c.epoch);
      continue;
    }
    if (!wifiOnline || !canOpen(c.id)) continue;
    if (d.pending && d.request.kind == CLOSE) continue;
    if (d.actualOpen || (d.pending && d.request.kind == OPEN)) {
      d.webLease = millis();
      continue;
    }
    if (webControl(c.id, true, c.epoch)) {
      d.webLease = millis();
      Serial.printf("[WEB CMD] %s -> OPEN\n", deviceName[c.id]);
    }
  }
}

// ================= SETUP =================

void setup() {

  Serial.begin(115200);

  delay(500);

  // Setup selector switches

  for (uint8_t i = 0; i < 3; i++) {

    pinMode(ON_PIN[i], INPUT_PULLUP);
    pinMode(WEB_PIN[i], INPUT_PULLUP);

    devices[i].rawMode = readSelector(i);
    devices[i].changedAt = millis();
  }

  // Generate session

  do {

    sessionC = esp_random();

  } while (sessionC == 0);

  rxQueue = xQueueCreate(
    32,
    sizeof(RxMessage)
  );

  txQueue = xQueueCreate(
    32,
    sizeof(TxResult)
  );

  if (!rxQueue || !txQueue) {

    Serial.println("[ERROR] QUEUE FAILED");

    return;
  }

  // ================= ESP-NOW ONLY =================

  if (!WiFi.mode(WIFI_STA)) {

    Serial.println("[ERROR] WIFI MODE FAILED");

    return;
  }

  WiFi.setAutoReconnect(false);

  WiFi.disconnect(false, false);

  WiFi.setSleep(false);

  delay(500);

  // Force configured fallback channel

  if (esp_wifi_set_channel(
        WIFI_CHANNEL,
        WIFI_SECOND_CHAN_NONE
      ) != ESP_OK) {

    Serial.println("[ERROR] CHANNEL FAILED");

    return;
  }

  uint8_t actualChannel = 0;

  wifi_second_chan_t secondChannel;

  if (esp_wifi_get_channel(
        &actualChannel,
        &secondChannel
      ) != ESP_OK ||
      actualChannel != WIFI_CHANNEL) {

    Serial.println("[ERROR] CHANNEL MISMATCH");

    return;
  }

  // Read actual MAC address

  uint8_t macC[6] = {};

  if (esp_wifi_get_mac(
        WIFI_IF_STA,
        macC
      ) != ESP_OK) {

    if (esp_read_mac(
          macC,
          ESP_MAC_WIFI_STA
        ) != ESP_OK) {

      Serial.println("[ERROR] READ MAC FAILED");

      return;
    }
  }

  // ================= STARTUP LOG =================

  Serial.println();
  Serial.println("==========================");
  Serial.println(" SMART FARM - NODE C");
  Serial.println("==========================");

  Serial.print("MAC A   : ");
  printMAC(macA);

  Serial.print("MAC B   : ");
  printMAC(macB);

  Serial.print("MAC C   : ");
  printMAC(macC);

  Serial.print("CHANNEL : ");
  Serial.println(actualChannel);

  Serial.println("WIFI MODE   : ESP-NOW + WIFI");
  Serial.println("ENCRYPTION  : OFF");
  Serial.println("SERIAL MODE : CHANGE ONLY");

  Serial.println("==========================");

  if (memcmp(macC, expectedMacC, 6) != 0) {

    Serial.println(
      "[ERROR] NODE C MAC MISMATCH"
    );

    return;
  }

  // Initialize ESP-NOW

  if (esp_now_init() != ESP_OK) {

    Serial.println("[ERROR] ESP-NOW INIT");

    return;
  }

  // Register callbacks

  if (esp_now_register_recv_cb(onReceive)
      != ESP_OK) {

    Serial.println("[ERROR] RX CALLBACK");

    return;
  }

  if (esp_now_register_send_cb(onSent)
      != ESP_OK) {

    Serial.println("[ERROR] TX CALLBACK");

    return;
  }

  // Add Node A

  if (!addPeer(macA)) {

    Serial.println("[ERROR] NODE A PAIRING");

    return;
  }

  Serial.println("[PEER] NODE A ADDED");

  // Add Node B

  if (!addPeer(macB)) {

    Serial.println("[ERROR] NODE B PAIRING");

    return;
  }

  Serial.println("[PEER] NODE B ADDED");

  radioReady = true;

  // Close all devices at startup

  for (uint8_t i = 0; i < 3; i++) {

    sendCommand(i, CLOSE);
  }

  Serial.println("[SYSTEM] NODE C READY");
  stateQ = xQueueCreate(1, sizeof(CloudState));
  cmdQ = xQueueCreate(16, sizeof(Command));
  if (!stateQ || !cmdQ) {
    Serial.println("[ERROR] CLOUD QUEUE FAILED");
    return;
  }
  if (xTaskCreate(cloudTask, "CloudTask", 12288, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("[ERROR] CLOUD TASK FAILED");
  }
  startWifi();
  if (!ROOT_CA[0]) Serial.println("[CLOUD] ROOT CA MISSING - HTTPS DISABLED");
}

// ================= LOOP =================

void loop() {

  if (!radioReady) {

    delay(100);

    return;
  }

  updateSafety();
  updateSelectors();
  updateLinkStatus();

  RxMessage message;

  for (uint8_t i = 0; i < 16; i++) {

    if (xQueueReceive(
          rxQueue,
          &message,
          0
        ) != pdTRUE) break;

    if (!radioPaused) processPacket(message);
  }

  updateSafety();
  if (stateQ && cmdQ) {
    updateWifi();
    webCommands();
    publish();
  }
  updateCommunication();

  delay(1);
}