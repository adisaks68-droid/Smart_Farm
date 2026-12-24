#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>
#include <esp_mac.h>
#include <esp_system.h>

// ================= CONFIG =================

#define SOIL_PIN  34
#define FLOAT_PIN 32

// Valve / relay outputs on Node B
// target 1 = Sprinkler, target 2 = Mist Valve   (ตาม Node C)
// *** แก้ขา GPIO ให้ตรงกับที่ต่อรีเลย์จริง ***
#define SPRINKLER_PIN 26
#define MIST_PIN      27

// รีเลย์ทำงานที่ระดับไหน: HIGH = Active High, LOW = Active Low
#define RELAY_ACTIVE_LEVEL LOW
#define RELAY_OFF_LEVEL    (RELAY_ACTIVE_LEVEL == HIGH ? LOW : HIGH)

// Node C currently uses channel 6
#define WIFI_CHANNEL 6

// Float: HIGH = full or disconnected; LOW = not full
#define FLOAT_FULL_STATE HIGH
// NC to GND when not full; open circuit = FULL (fail-safe).
const bool SOIL_INSTALLED = true;
#define SEND_INTERVAL 1000    // ส่ง LEVEL + SOIL ทุก 1 วินาที (C timeout 4.5 s / 7.5 s)
#define COMMS_TIMEOUT 7500   // ไม่ได้ยินจาก C นานเกินนี้ -> ปิดวาล์วทั้งหมด

#define MAGIC 0x4346

// ================= MAC ADDRESS =================

// Node B = 68:09:47:A0:BA:DC (ตัวนี้)

uint8_t macA[] = {0xC8,0x85,0x41,0x2C,0x7E,0xC8};
uint8_t macB[] = {0x68,0x09,0x47,0xA0,0xBA,0xDC};
// Node C
uint8_t macC[] = {
  0xC8, 0x85, 0x41, 0x2C, 0xA5, 0xD4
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

static_assert(sizeof(Packet) == 16, "Packet size error");

struct RxMessage {
  uint8_t mac[6];
  Packet packet;
};

// ================= VARIABLES =================

QueueHandle_t rxQueue;

uint32_t sessionB = 0;
uint32_t sequenceB = 0;

uint16_t soilRaw = 0;
uint8_t moisture = 0;
bool soilValid = false;
bool tankFull = true;
bool rawFull = true;
uint32_t floatChangedAt = 0;
uint32_t lastLevel = 0;

bool radioReady = false;
volatile int8_t linkA = -1;
int8_t linkAPrinted = -1;
volatile int8_t linkC = -1;      // -1 unknown, 0 failed, 1 ok
int8_t linkPrinted = -1;

uint32_t lastSend = 0;
uint32_t lastFromC[2] = {0,0};
bool online[2] = {false,false};
uint32_t activeSession = 0;

// Valves: index 0 = Sprinkler (target 1), index 1 = Mist (target 2)
const uint8_t valvePin[2] = {SPRINKLER_PIN, MIST_PIN};
const char *valveName[2] = {"Sprinkler", "Mist Valve"};
bool valveOpen[2] = {false, false};

// กัน packet เก่า (C ส่งซ้ำด้วย seq เดิมได้ แต่ห้ามย้อนหลัง)
uint32_t cmdSession[2] = {0, 0};
uint32_t cmdSeq[2] = {0, 0};

// ================= VALVE =================

void setValve(uint8_t i, bool open) {
  digitalWrite(valvePin[i], open ? RELAY_ACTIVE_LEVEL : RELAY_OFF_LEVEL);

  if (valveOpen[i] != open) {
    Serial.printf("[VALVE] %s -> %s\n", valveName[i], open ? "OPEN" : "CLOSED");
  }
  valveOpen[i] = open;
}

void closeAllValves() {
  setValve(0, false);
  setValve(1, false);
}

// ================= ADD PEER =================

bool addPeer(const uint8_t *mac) {

  if (esp_now_is_peer_exist(mac)) {
    return true;
  }

  esp_now_peer_info_t peer = {};

  memcpy(peer.peer_addr, mac, 6);

  peer.channel = WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;

  return esp_now_add_peer(&peer) == ESP_OK;
}

// ================= SEND CALLBACK =================

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)

void onSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  if (!info) return;
  if (!memcmp(info->des_addr, macA, 6)) linkA = status == ESP_NOW_SEND_SUCCESS;
  if (!memcmp(info->des_addr, macC, 6)) linkC = status == ESP_NOW_SEND_SUCCESS;
}

#else

void onSent(const uint8_t *mac, esp_now_send_status_t status) {
  if (!mac) return;
  if (!memcmp(mac, macA, 6)) linkA = status == ESP_NOW_SEND_SUCCESS;
  if (!memcmp(mac, macC, 6)) linkC = status == ESP_NOW_SEND_SUCCESS;
}

#endif

// ================= RECEIVE CALLBACK =================
// ทำแค่ใส่คิว แล้วไปประมวลผลใน loop()

void onReceive(
  const esp_now_recv_info_t *info,
  const uint8_t *data,
  int len
) {

  if (!info || !data) return;
  if (len != sizeof(Packet)) return;

  RxMessage m;

  memcpy(m.mac, info->src_addr, 6);
  memcpy(&m.packet, data, sizeof(Packet));

  xQueueSend(rxQueue, &m, 0);
}

// ================= SEND HELPERS =================

void sendPacket(const Packet &p) {
  esp_err_t err = esp_now_send(macC, (const uint8_t *)&p, sizeof(p));
  if (err != ESP_OK) Serial.printf("[TX C ERROR] %d\n", (int)err);
}

// ส่ง LEVEL ไป A (target 0) และ C (target 2)
void sendLevel() {

  Packet p = {};

  p.magic = MAGIC;
  p.version = 1;
  p.kind = LEVEL;
  p.session = sessionB;
  p.seq = ++sequenceB;
  p.flags = tankFull ? FLAG_FULL : 0;
  p.target = 0;
  esp_err_t a = esp_now_send(macA, (const uint8_t *)&p, sizeof(p));
  if (a != ESP_OK) Serial.printf("[TX A ERROR] %d\n", (int)a);
  p.target = 2;
  sendPacket(p);
  lastLevel = millis();
}

// ส่ง SOIL ไป Node C (ค่าความชื้น 0-100 อยู่ใน reserved[0], target = 2)
void sendSoil() {

  Packet p = {};

  p.magic = MAGIC;
  p.version = 1;
  p.kind = SOIL;
  p.session = sessionB;
  p.seq = ++sequenceB;
  p.flags = soilValid ? 0 : FLAG_UNKNOWN;
  p.target = 2;
  p.reserved[0] = soilValid ? moisture : 0;
  p.reserved[1] = 0;

  sendPacket(p);
}

// ตอบ REPORT กลับ C (ต้อง session/seq/target ตรงกับคำสั่งที่ได้รับ)
void sendReport(const Packet &req, uint8_t i) {

  Packet r = {};

  r.magic = MAGIC;
  r.version = 1;
  r.kind = REPORT;
  r.session = req.session;
  r.seq = req.seq;
  r.flags = valveOpen[i] ? FLAG_OPEN : 0;
  r.target = req.target;

  sendPacket(r);
  if (req.kind != QUERY) Serial.printf("[REPORT] %s: %s | SEQ=%lu\n", valveName[i], valveOpen[i] ? "OPEN" : "CLOSED", (unsigned long)r.seq);
}

// ================= PROCESS COMMAND FROM C =================

void processPacket(const RxMessage &m) {

  const Packet &p = m.packet;

  if (memcmp(m.mac, macC, 6) != 0) return;     // รับเฉพาะจาก Node C
  if (p.magic != MAGIC) return;
  if (p.version != 1) return;
  if (p.session == 0 || p.seq == 0) return;

  if (p.kind != QUERY && p.kind != OPEN && p.kind != CLOSE) return;
  if (p.target < 1 || p.target > 2) return;
  if (p.flags || p.reserved[0] || p.reserved[1]) return;

  uint8_t i = p.target - 1;

  if (activeSession != p.session) {
    if (p.kind == OPEN) return;
    closeAllValves();
    activeSession = p.session;
    for (int j=0;j<2;j++) { cmdSession[j]=p.session; cmdSeq[j]=0; online[j]=false; }
  }
  if (p.seq < cmdSeq[i]) return;
  if (p.seq == cmdSeq[i]) { sendReport(p,i); return; }
  if (p.kind == OPEN && !online[i]) { sendReport(p,i); return; }
  cmdSeq[i] = p.seq;
  lastFromC[i] = millis();
  if (!online[i]) Serial.printf("[ONLINE] %s\n", valveName[i]);
  online[i] = true;

  if (p.kind == OPEN) {
    setValve(i, true);
  } else if (p.kind == CLOSE) {
    setValve(i, false);
  }

  sendReport(p, i);
}

// ================= SETUP =================

void setup() {

  Serial.begin(115200);

  pinMode(FLOAT_PIN, INPUT_PULLUP);
  pinMode(SOIL_PIN, INPUT);
  analogReadResolution(12);

  // ปิดวาล์วก่อนทุกอย่าง
  for (uint8_t i = 0; i < 2; i++) {
    digitalWrite(valvePin[i], RELAY_OFF_LEVEL);
    pinMode(valvePin[i], OUTPUT);
    digitalWrite(valvePin[i], RELAY_OFF_LEVEL);
  }

  rxQueue = xQueueCreate(16, sizeof(RxMessage));

  if (!rxQueue) {
    Serial.println("[ERROR] QUEUE FAILED");
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  WiFi.setSleep(false);

  delay(300);

  if (esp_wifi_set_channel(
        WIFI_CHANNEL,
        WIFI_SECOND_CHAN_NONE
      ) != ESP_OK) {

    Serial.println("[ERROR] CHANNEL FAILED");
    return;
  }

  Serial.println();
  Serial.println("===== SMART FARM NODE B =====");

  Serial.print("MAC B: ");
  uint8_t actual[6];
  if (esp_wifi_get_mac(WIFI_IF_STA, actual) != ESP_OK) { Serial.println("[ERROR] MAC READ"); return; }
  Serial.printf("%02X:%02X:%02X:%02X:%02X:%02X\n",actual[0],actual[1],actual[2],actual[3],actual[4],actual[5]);
  if (memcmp(actual,macB,6)) { Serial.println("[ERROR] NODE B MAC MISMATCH"); return; }

  Serial.print("CHANNEL: ");
  Serial.println(WIFI_CHANNEL);

  if (esp_now_init() != ESP_OK) {
    Serial.println("[ERROR] ESP-NOW INIT FAILED");
    return;
  }

  if (esp_now_register_send_cb(onSent) != ESP_OK) {
    Serial.println("[ERROR] SEND CALLBACK FAILED");
    return;
  }

  if (esp_now_register_recv_cb(onReceive) != ESP_OK) {
    Serial.println("[ERROR] RECV CALLBACK FAILED");
    return;
  }

  if (!addPeer(macC)) {
    Serial.println("[ERROR] NODE C PAIRING FAILED");
    return;
  }

  Serial.println("[PEER] NODE C ADDED");
  if (!addPeer(macA)) { Serial.println("[ERROR] NODE A PAIRING FAILED"); return; }
  Serial.println("[PEER] NODE A ADDED");

  do {
    sessionB = esp_random();
  } while (sessionB == 0);

  sequenceB = 0;
  radioReady = true;

  rawFull = digitalRead(FLOAT_PIN) == FLOAT_FULL_STATE;
  floatChangedAt = millis();
  sendLevel();
  Serial.println("[SYSTEM] NODE B READY");
}

// ================= LOOP =================

void loop() {

  if (!radioReady) {
    delay(100);
    return;
  }

  // ---- ปิดก่อนรับคำสั่งใหม่เมื่อหมดเวลา ----
  for (int i=0;i<2;i++) {
    if (online[i] && millis()-lastFromC[i]>=COMMS_TIMEOUT) {
      setValve(i,false); online[i]=false;
      Serial.printf("[OFFLINE] %s\n",valveName[i]);
    }
  }

  // ---- รับคำสั่งจาก Node C ----
  RxMessage m;

  for (uint8_t i = 0; i < 8; i++) {
    if (xQueueReceive(rxQueue, &m, 0) != pdTRUE) break;
    processPacket(m);
  }

  // ---- ปิดวาล์วถ้าขาดการติดต่อกับ C ----
  for (int i=0;i<2;i++) {
    if (online[i] && millis()-lastFromC[i]>=COMMS_TIMEOUT) {
      setValve(i,false); online[i]=false;
      Serial.printf("[OFFLINE] %s\n",valveName[i]);
    }
  }
  bool current = digitalRead(FLOAT_PIN) == FLOAT_FULL_STATE;
  if (current != rawFull) { rawFull=current; floatChangedAt=millis(); }
  if ((rawFull && !tankFull) || (!rawFull && tankFull && millis()-floatChangedAt>=200)) {
    tankFull=rawFull; sendLevel();
  }
  if (millis()-lastLevel>=SEND_INTERVAL) sendLevel();
  if (linkA != linkAPrinted) {
    linkAPrinted=linkA;
    Serial.printf("[ESP-NOW] NODE A: %s\n",linkA==1?"SEND OK":"SEND FAILED");
  }

  // ---- แสดงสถานะ link เมื่อเปลี่ยน ----
  if (linkC != linkPrinted) {
    linkPrinted = linkC;
    Serial.printf("[ESP-NOW] NODE C: %s\n",
                  linkC == 1 ? "SEND OK" : "SEND FAILED");
  }

  // ---- อ่านเซนเซอร์และส่งไป C ----
  if (millis() - lastSend >= SEND_INTERVAL) {

    lastSend = millis();

    soilRaw = 0;
    if (SOIL_INSTALLED) {
      uint32_t sum = 0;
      for (int i = 0; i < 10; i++) sum += analogRead(SOIL_PIN);
      soilRaw = sum / 10;
    }

    long m100 = map((long)soilRaw, 3000, 1200, 0, 100);
    m100 = constrain(m100, 0, 100);
    moisture = (uint8_t)m100;

    // ค่า 0 หรือ 4095 มักแปลว่าสายหลุด/เซนเซอร์ไม่ต่อ
    soilValid = SOIL_INSTALLED && (soilRaw > 0 && soilRaw < 4095);



    Serial.println();
    Serial.println("===== NODE B SENSOR =====");
    Serial.printf("Soil Raw: %u\n", soilRaw);
    if (soilValid) Serial.printf("Soil Moisture: %u%%\n", moisture);
    else Serial.println("Soil Moisture: UNKNOWN");
    Serial.printf("[FLOAT] GPIO32=%d | WATER=%s | FLAGS=%u\n", digitalRead(FLOAT_PIN), tankFull ? "FULL" : "NOT FULL", tankFull ? FLAG_FULL : 0);
    Serial.printf("Sprinkler: %s | Mist: %s\n",
                  valveOpen[0] ? "OPEN" : "CLOSED",
                  valveOpen[1] ? "OPEN" : "CLOSED");
    Serial.println("=========================");

    sendSoil();
  }

  delay(1);
}
