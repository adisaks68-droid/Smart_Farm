
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>

// ================= CONFIG =================

#define RELAY_PIN 26
#define RELAY_ON LOW
#define RELAY_OFF HIGH

#define WIFI_CHANNEL 6
#define LEVEL_TIMEOUT 4500
#define CONTROL_TIMEOUT 7500

// ================= MAC ADDRESS =================

// Node B
uint8_t macB[] = {
  0x68, 0x09, 0x47, 0xA0, 0xBA, 0xDC
};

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

static_assert(sizeof(Packet) == 16,
              "Packet size error");

struct RxMessage {
  uint8_t mac[6];
  Packet packet;
};

QueueHandle_t rxQueue;

// ================= SYSTEM STATE =================

bool radioReady = false;

bool valveOpen = false;
bool tankFull = false;
bool levelKnown = false;
bool levelSimulated = false;

bool nodeCOnline = false;
bool hasRequest = false;

uint32_t lastLevel = 0;
uint32_t lastControl = 0;

uint32_t sessionB = 0;
uint32_t seqB = 0;

uint32_t sessionC = 0;
uint32_t seqC = 0;

Packet lastRequest = {};

// ================= PRINT MAC =================

void printMAC(const uint8_t* mac) {

  Serial.printf(
    "%02X:%02X:%02X:%02X:%02X:%02X\n",
    mac[0], mac[1], mac[2],
    mac[3], mac[4], mac[5]
  );
}

// ================= SAFETY =================

bool canOpen() {

  if (!radioReady) return false;

  if (!nodeCOnline) return false;

  if (!levelKnown) return false;

  if (tankFull) return false;

  if (levelSimulated) return false;

  if (millis() - lastLevel > LEVEL_TIMEOUT)
    return false;

  if (millis() - lastControl > CONTROL_TIMEOUT)
    return false;

  return true;
}

// ================= RELAY CONTROL =================

void setValve(bool open) {

  if (open && !canOpen()) {

    open = false;

    Serial.println(
      "[BLOCKED] OPEN NOT ALLOWED"
    );
  }

  bool changed = valveOpen != open;

  valveOpen = open;

  digitalWrite(
    RELAY_PIN,
    valveOpen ? RELAY_ON : RELAY_OFF
  );

  if (changed) {

    Serial.printf(
      "[VALVE] %s | GPIO26=%s\n",
      valveOpen ? "OPEN" : "CLOSED",
      valveOpen ? "LOW" : "HIGH"
    );
  }
}

// ================= SEND REPORT =================

void sendStatus(const Packet &request) {

  if (!radioReady) return;

  uint8_t flags = 0;

  if (valveOpen)
    flags |= FLAG_OPEN;

  if (levelKnown && tankFull)
    flags |= FLAG_FULL;

  if (levelKnown && levelSimulated)
    flags |= FLAG_SIMULATED;

  if (!levelKnown ||
      levelSimulated ||
      millis() - lastLevel > LEVEL_TIMEOUT) {

    flags |= FLAG_UNKNOWN;
  }

  Packet response = {
    0x4346,
    1,
    REPORT,
    request.session,
    request.seq,
    flags,
    0,
    {0, 0}
  };

  esp_now_send(
    macC,
    (uint8_t*)&response,
    sizeof(response)
  );

  // Silent REPORT
}

// ================= REPORT CHANGE =================

void reportChange() {

  if (hasRequest) {

    sendStatus(lastRequest);
  }
}

// ================= RECEIVE CALLBACK =================

void onReceive(
  const esp_now_recv_info_t *info,
  const uint8_t *data,
  int len
) {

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

  if (p.target != 0) return;

  if (p.reserved[0] || p.reserved[1])
    return;

  bool fromB =
    memcmp(message.mac, macB, 6) == 0;

  bool fromC =
    memcmp(message.mac, macC, 6) == 0;

  // ================= LEVEL FROM NODE B =================

  if (fromB && p.kind == LEVEL) {

    if (p.flags & ~(FLAG_FULL | FLAG_SIMULATED))
      return;

    bool oldValve = valveOpen;
    bool oldFull = tankFull;
    bool oldKnown = levelKnown;
    bool oldSimulated = levelSimulated;

    // Detect Node B restart

    if (sessionB != p.session) {

      sessionB = p.session;
      seqB = 0;

      setValve(false);

      Serial.println("[NODE B] NEW SESSION");
    }

    if (p.seq <= seqB) return;

    seqB = p.seq;

    tankFull =
      (p.flags & FLAG_FULL) != 0;

    levelSimulated =
      (p.flags & FLAG_SIMULATED) != 0;

    levelKnown = true;
    lastLevel = millis();

    if (!oldKnown) {

      Serial.println("[ONLINE] NODE B");
    }

    // Print only when level changes

    if (!oldKnown ||
        oldFull != tankFull ||
        oldSimulated != levelSimulated) {

      Serial.printf(
        "[WATER] %s%s\n",
        tankFull ? "FULL" : "NOT FULL",
        levelSimulated ? " (SIMULATED)" : ""
      );
    }

    // Safety: close valve

    if (tankFull || levelSimulated) {

      setValve(false);
    }

    if (oldValve != valveOpen ||
        oldFull != tankFull ||
        oldKnown != levelKnown ||
        oldSimulated != levelSimulated) {

      reportChange();
    }

    return;
  }

  // ================= COMMAND FROM NODE C =================

  if (!fromC) return;

  if (p.kind != QUERY &&
      p.kind != OPEN &&
      p.kind != CLOSE)
    return;

  if (p.flags != 0) return;

  // Detect Node C restart

  if (sessionC != p.session) {

    setValve(false);

    // New session must start with QUERY or CLOSE

    if (p.kind == OPEN) return;

    sessionC = p.session;
    seqC = 0;

    Serial.println("[NODE C] NEW SESSION");
  }

  // Ignore old packets

  if (p.seq < seqC) return;

  // Duplicate packet

  if (p.seq == seqC) {

    sendStatus(p);

    return;
  }

  seqC = p.seq;

  lastControl = millis();

  lastRequest = p;
  hasRequest = true;

  if (!nodeCOnline) {

    nodeCOnline = true;

    Serial.println("[ONLINE] NODE C");
  }

  // ================= EXECUTE COMMAND =================

  switch (p.kind) {

    case QUERY:

      // No Serial Monitor output

      break;

    case OPEN:

      if (!valveOpen) {

        Serial.println("[CMD] OPEN");
      }

      setValve(true);

      break;

    case CLOSE:

      if (valveOpen) {

        Serial.println("[CMD] CLOSE");
      }

      setValve(false);

      break;
  }

  // Send current status to Node C

  sendStatus(p);
}

// ================= SAFETY MONITOR =================

void updateSafety() {

  // Node B timeout

  if (levelKnown &&
      millis() - lastLevel > LEVEL_TIMEOUT) {

    levelKnown = false;

    setValve(false);

    Serial.println(
      "[OFFLINE] NODE B - LEVEL LOST"
    );

    Serial.println(
      "[SAFETY] WATER VALVE CLOSED"
    );

    reportChange();
  }

  // Node C timeout

  if (nodeCOnline &&
      millis() - lastControl > CONTROL_TIMEOUT) {

    nodeCOnline = false;

    setValve(false);

    Serial.println(
      "[OFFLINE] NODE C - CONTROL LOST"
    );

    Serial.println(
      "[SAFETY] WATER VALVE CLOSED"
    );

    reportChange();
  }
}

// ================= ESP-NOW PEER =================

bool addPeer(const uint8_t* mac) {

  esp_now_peer_info_t peer = {};

  memcpy(peer.peer_addr, mac, 6);

  peer.channel = WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;

  if (esp_now_is_peer_exist(mac))
    return true;

  return esp_now_add_peer(&peer) == ESP_OK;
}

// ================= SETUP =================

void setup() {

  // Relay OFF at startup

  digitalWrite(RELAY_PIN, RELAY_OFF);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_OFF);

  valveOpen = false;

  Serial.begin(115200);

  delay(500);

  rxQueue = xQueueCreate(
    32,
    sizeof(RxMessage)
  );

  if (rxQueue == nullptr) {

    Serial.println("[ERROR] QUEUE FAILED");

    return;
  }

  // Wi-Fi Station

  if (!WiFi.mode(WIFI_STA)) {

    Serial.println("[ERROR] WIFI MODE FAILED");

    return;
  }

  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  WiFi.setSleep(false);

  delay(300);

  // Set ESP-NOW channel

  if (esp_wifi_set_channel(
        WIFI_CHANNEL,
        WIFI_SECOND_CHAN_NONE
      ) != ESP_OK) {

    Serial.println("[ERROR] CHANNEL FAILED");

    return;
  }

  // Read actual MAC address

  uint8_t macA[6] = {};

  if (esp_wifi_get_mac(WIFI_IF_STA, macA) != ESP_OK) {

    if (esp_read_mac(macA, ESP_MAC_WIFI_STA) != ESP_OK) {

      Serial.println("[ERROR] READ MAC FAILED");

      return;
    }
  }

  const uint8_t emptyMac[6] = {};

  if (memcmp(macA, emptyMac, 6) == 0) {

    Serial.println("[ERROR] INVALID MAC A");

    return;
  }

  const uint8_t expectedMacA[6] = {
    0xC8, 0x85, 0x41, 0x2C, 0x7E, 0xC8
  };

  Serial.println();
  Serial.println("==========================");
  Serial.println(" SMART FARM - NODE A");
  Serial.println("==========================");

  Serial.print("MAC A   : ");
  printMAC(macA);

  Serial.print("MAC B   : ");
  printMAC(macB);

  Serial.print("MAC C   : ");
  printMAC(macC);

  Serial.print("CHANNEL : ");
  Serial.println(WiFi.channel());

  Serial.println("RELAY GPIO  : 26");
  Serial.println("RELAY TYPE  : ACTIVE LOW");
  Serial.println("ENCRYPTION  : OFF");
  Serial.println("SERIAL MODE : CHANGE ONLY");

  Serial.println("==========================");

  if (memcmp(macA, expectedMacA, 6) != 0) {

    Serial.println(
      "[WARNING] MAC A DOES NOT MATCH NODE C CONFIG"
    );
  }

  // Initialize ESP-NOW

  if (esp_now_init() != ESP_OK) {

    Serial.println("[ERROR] ESP-NOW INIT");

    return;
  }

  // Add Node B

  if (!addPeer(macB)) {

    Serial.println("[ERROR] NODE B PAIRING");

    return;
  }

  // Add Node C

  if (!addPeer(macC)) {

    Serial.println("[ERROR] NODE C PAIRING");

    return;
  }

  // Register callback

  if (esp_now_register_recv_cb(onReceive)
      != ESP_OK) {

    Serial.println("[ERROR] CALLBACK");

    return;
  }

  radioReady = true;

  Serial.println("[SYSTEM] NODE A READY");
  Serial.println("[VALVE] CLOSED");
  Serial.println("[WAITING] NODE B LEVEL");
  Serial.println("[WAITING] NODE C COMMAND");
}

// ================= LOOP =================

void loop() {

  if (!radioReady) {

    delay(100);

    return;
  }

  updateSafety();

  RxMessage message;

  for (uint8_t i = 0; i < 16; i++) {

    if (xQueueReceive(
          rxQueue,
          &message,
          0
        ) != pdTRUE) break;

    processPacket(message);
  }

  updateSafety();

  delay(1);
}
