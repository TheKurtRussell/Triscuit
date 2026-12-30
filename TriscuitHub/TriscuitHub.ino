// Triscuit hub for the Seeed XIAO ESP32-C5: joins up to 16 Triscuit nodes
// into one, so a Biscuit manager (Tab5, Cardputer or phone) sees one device.
//
//   manager  <--Bluetooth-->  this hub  <--ESP-NOW-->  nodes
//
// The hub does no scanning. It stays on one channel so it always hears its
// nodes, and shares the channels and Bluetooth out between them.
// Listens only: attack and update commands are refused. MIT License.
//
// Unofficial. Not made or endorsed by Biscuit Shop.
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <esp_random.h>
#include <esp_system.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <atomic>
#include <Cluster.h>
#include <HubLink.h>

static const char* BUILD = "0.1.0";
static const char* INFO_MAKER = "Biscuit Shop";  // the phone app keeps reconnecting without these
static const char* INFO_MODEL = "Biscuit DIY";
static const char* INFO_VERSION = "v1.17.0";

static const int PAIR_RSSI = -60;            // only boards this close can join
static const uint32_t PAIR_MS = 120000;      // and only this long after power-up, or while there are none
static const int LED_PIN = 27;               // yellow user LED, on when LOW
static const int BUTTON = 28;              // hold 3 s to forget all nodes

#define SVC_UUID "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CMD_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define RSP_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a9"
#define STA_UUID "beb5483e-36e1-4688-b7f5-ea07361b26aa"
#define SET_UUID "beb5483e-36e1-4688-b7f5-ea07361b26ab"

// Radio callbacks only queue; loop() does the work.
enum EventType : uint8_t { EV_SUBSCRIBE, EV_DISCONNECT, EV_WRITE };
struct Event { EventType type; uint16_t len; char data[256]; };
struct Packet { uint8_t from[6]; int8_t rssi; uint16_t len; uint8_t data[ESP_NOW_MAX_DATA_LEN_V2]; };
static QueueHandle_t managerQ, nodeQ;
static std::atomic<uint32_t> packetsLost{0};

// ------------------------------------------------------------ manager side ----
static NimBLEServer* server;
static NimBLECharacteristic *rspChr, *staChr;
static std::atomic<uint16_t> manager{0xFFFF};

static void queueEvent(EventType type, const void* d, size_t n) {
  Event e;
  e.type = type;
  e.len = (uint16_t)(n > sizeof(e.data) ? sizeof(e.data) : n);
  if (e.len) memcpy(e.data, d, e.len);
  xQueueSend(managerQ, &e, 0);
}

struct EspPort : bl::Port {
  uint32_t now() override { return millis(); }
  size_t room() override {
    const uint16_t mtu = manager == 0xFFFF ? 23 : server->getPeerMTU(manager);
    return mtu > 23 ? mtu - 3 : 20;
  }
  bool notify(const uint8_t* d, size_t n) override { return manager != 0xFFFF && rspChr->notify(d, n, manager); }
  void log(const char* s) override { Serial.printf("[%lu] %s\n", (unsigned long)millis(), s); }
};
static EspPort port;
static bl::Link app(port);

class ServerEvents : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* s, NimBLEConnInfo& info) override {
    manager = info.getConnHandle();
    s->updateConnParams(info.getConnHandle(), 24, 48, 0, 800);
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo& info, int) override {
    if (info.getConnHandle() != manager) return;
    manager = 0xFFFF;
    queueEvent(EV_DISCONNECT, nullptr, 0);
  }
} serverEvents;

class ChrEvents : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    const NimBLEAttValue v = c->getValue();
    queueEvent(EV_WRITE, v.data(), v.size());
  }
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t value) override {
    if (value) queueEvent(EV_SUBSCRIBE, nullptr, 0);
  }
} chrEvents;

// --------------------------------------------------------------- node side ----
static tri::Roster team;
static Preferences prefs;
static uint8_t me[6];
static uint16_t sessionBase;
static uint32_t pairUntil = 0;

static void onPacket(const esp_now_recv_info_t* i, const uint8_t* d, int n) {
  static Packet p;  // only the WiFi task runs this
  if (n < 4 || n > (int)sizeof(p.data) || d[0] != 'T' || d[1] != 'R') return;
  memcpy(p.from, i->src_addr, 6);
  p.rssi = (int8_t)i->rx_ctrl->rssi;
  p.len = (uint16_t)n;
  memcpy(p.data, d, n);
  if (xQueueSend(nodeQ, &p, 0) != pdTRUE) ++packetsLost;  // the node sends it again
}

static void addPeer(const uint8_t mac[6]) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.ifidx = WIFI_IF_STA;
  if (esp_now_add_peer(&p) != ESP_OK) { Serial.println("Could not add a radio peer"); return; }
  esp_now_rate_config_t r = {};
  r.phymode = WIFI_PHY_MODE_11G;
  r.rate = WIFI_PHY_RATE_12M;
  const esp_err_t e = esp_now_set_peer_rate_config(mac, &r);
  if (e != ESP_OK) Serial.printf("Radio speed not set (%s)\n", esp_err_to_name(e));
}

static void saveTeam() {
  uint8_t b[tri::MAX_NODES * 6];
  size_t n = 0;
  for (const auto& x : team.nodes) if (x.used) { memcpy(b + n, x.mac, 6); n += 6; }
  if (n) prefs.putBytes("nodes", b, n);
  else prefs.remove("nodes");
}

static void loadTeam() {
  uint8_t b[tri::MAX_NODES * 6];
  const size_t n = prefs.getBytes("nodes", b, sizeof(b));
  for (size_t i = 0; i + 6 <= n; i += 6) { team.add(b + i); addPeer(b + i); }
}

static bool pairing() { return !team.known() || (int32_t)(pairUntil - millis()) > 0; }

static void fromNode(const Packet& p) {
  int id = team.find(p.from);
  const uint16_t session = (uint16_t)(sessionBase + app.epoch());
  std::vector<uint8_t> a;
  if (p.data[3] == tri::HELLO) {
    uint16_t boot;
    if (!tri::helloFor(p.data, p.len, me, boot)) return;
    if (id < 0) {
      if (!pairing() || p.rssi < PAIR_RSSI) return;
      const bool first = !team.known();
      id = team.add(p.from);
      if (id < 0) return;  // full
      if (first) pairUntil = millis() + PAIR_MS;  // time to switch on the rest
      saveTeam();
      Serial.printf("[%lu] Node %d joined: %02X:%02X:%02X:%02X:%02X:%02X, signal %d\n", (unsigned long)millis(), id + 1,
                    p.from[0], p.from[1], p.from[2], p.from[3], p.from[4], p.from[5], p.rssi);
    }
    a = team.welcome(id, boot, p.rssi, session, millis());
  } else if (p.data[3] == tri::REPORT && id >= 0) {
    a = team.report(id, p.data, p.len, p.rssi, session, app.room(), millis(), [](const tri::Record& r) {
      if (r.ble) app.bt(r.mac, r.name, r.rssi);
      else app.ap(r.mac, r.name, r.channel, r.rssi, tri::authLabel(r.auth));
    });
  }
  if (a.empty()) return;
  addPeer(p.from);
  esp_now_send(p.from, a.data(), a.size());
}

// ------------------------------------------------------------------- loop ----
static void ledAndButton() {
  const uint32_t t = millis();
  bool on;
  if (!team.up()) on = (t / 150) % 2;               // fast blink: no nodes
  else if (!app.subscribed()) on = (t / 700) % 2;   // slow blink: nodes, waiting for the manager
  else on = true;                                   // solid: nodes and manager
  digitalWrite(LED_PIN, on ? LOW : HIGH);

  static uint32_t since = 0;
  if (digitalRead(BUTTON) == HIGH) since = 0;
  else if (!since) since = t | 1;
  else if (t - since > 3000) {
    since = t | 1;
    for (const auto& n : team.nodes) if (n.used) esp_now_del_peer(n.mac);
    team.clear();
    saveTeam();
    pairUntil = millis() + PAIR_MS;
    Serial.println("All nodes forgotten, pairing again");
  }
}

static void report() {
  static uint32_t last = 0;
  if (millis() - last < 10000) return;
  last = millis();
  Serial.printf("[%lu] manager=%s scanning=%s nodes=%d/%d%s sent=%lu dropped=%lu missed=%lu free=%u low=%u\n",
                (unsigned long)last, app.subscribed() ? "connected" : "no", app.scanning() ? "yes" : "no", team.up(),
                team.known(), pairing() ? " (pairing open)" : "", (unsigned long)app.sent(), (unsigned long)app.dropped(),
                (unsigned long)packetsLost, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
  for (int i = 0; i < tri::MAX_NODES; ++i) {
    const auto& n = team.nodes[i];
    if (!n.used) continue;
    Serial.printf("  node %d %02X:%02X:%02X %s, found=%lu lost=%lu repeats=%lu signal=%d, %s\n", i + 1, n.mac[3], n.mac[4],
                  n.mac[5], n.up ? "here" : "AWAY", (unsigned long)n.records, (unsigned long)n.lost,
                  (unsigned long)n.repeats, n.rssi, tri::describe(n.job).c_str());
  }
}

static void readOnly(NimBLEService* s, uint16_t uuid, const char* text) {
  s->createCharacteristic(NimBLEUUID(uuid), NIMBLE_PROPERTY::READ)->setValue(text);
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never wait for a computer that is not there
  delay(300);
  Serial.printf("\n=== Triscuit hub %s (reset reason %d) ===\n", BUILD, (int)esp_reset_reason());
  pinMode(LED_PIN, OUTPUT);
  pinMode(BUTTON, INPUT_PULLUP);
  managerQ = xQueueCreate(10, sizeof(Event));
  nodeQ = xQueueCreate(16, sizeof(Packet));
  sessionBase = (uint16_t)esp_random();
  pairUntil = millis() + PAIR_MS;

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setBandMode(WIFI_BAND_MODE_AUTO);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  esp_wifi_get_mac(WIFI_IF_STA, me);
  const esp_err_t ch = esp_wifi_set_channel(tri::HOME_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (ch != ESP_OK) Serial.printf("Home channel failed (%s)\n", esp_err_to_name(ch));
  if (esp_now_init() != ESP_OK) Serial.println("ESP-NOW failed to start");
  esp_now_set_wake_window(65535);  // keep listening
  prefs.begin("triscuit");
  loadTeam();
  esp_now_register_recv_cb(onPacket);

  NimBLEDevice::init("Biscuit");
  NimBLEDevice::setMTU(517);
  server = NimBLEDevice::createServer();
  server->setCallbacks(&serverEvents, false);
  server->advertiseOnDisconnect(true);
  NimBLEService* svc = server->createService(SVC_UUID);
  svc->createCharacteristic(CMD_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)->setCallbacks(&chrEvents);
  rspChr = svc->createCharacteristic(RSP_UUID, NIMBLE_PROPERTY::NOTIFY);
  rspChr->setCallbacks(&chrEvents);
  staChr = svc->createCharacteristic(STA_UUID, NIMBLE_PROPERTY::READ);
  staChr->setValue(app.status());
  svc->createCharacteristic(SET_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY)
      ->setValue("{}");
  NimBLEService* info = server->createService(NimBLEUUID((uint16_t)0x180A));
  readOnly(info, 0x2A29, INFO_MAKER);
  readOnly(info, 0x2A24, INFO_MODEL);
  readOnly(info, 0x2A26, INFO_VERSION);
  server->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData ad, sr;
  ad.setFlags(0x06);
  ad.addServiceUUID(SVC_UUID);
  sr.setName("Biscuit");
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(sr);
  Serial.println(adv->start() ? "Ready" : "Bluetooth advertising failed");

  Serial.printf("Bluetooth address: %s, saved nodes: %d\n", NimBLEDevice::getAddress().toString().c_str(), team.known());
}

void loop() {
  static Packet p;
  for (int i = 0; i < 8 && xQueueReceive(nodeQ, &p, i ? 0 : pdMS_TO_TICKS(2)) == pdTRUE; ++i) fromNode(p);

  static Event e;
  while (xQueueReceive(managerQ, &e, 0) == pdTRUE) {
    if (e.type == EV_SUBSCRIBE) { app.onSubscribe(); port.log("Manager connected"); }
    else if (e.type == EV_DISCONNECT) { app.onDisconnect(); port.log("Manager disconnected"); }
    else app.onWrite(e.data, e.len);
    staChr->setValue(app.status());
  }
  if (team.update(app.wifi24(), app.wifi5(), app.ble(), millis()))
    Serial.printf("[%lu] Work shared out over %d nodes\n", (unsigned long)millis(), team.up());
  app.tick();
  ledAndButton();
  report();
}
