// Triscuit node for the Seeed XIAO ESP32-C5. Every node runs this same file.
// The hub tells it which channels to listen on; it hands back what it hears.
//
// Listens only: it never sends to other people's devices. Its only
// transmissions are short messages to its own hub. MIT License.
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <esp_random.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <atomic>
#include <Cluster.h>

static const char* BUILD = "0.1.0";
static const int LED_PIN = 27;       // yellow user LED, on when LOW
static const int BUTTON = 28;      // hold 3 s to forget the hub
static const int PAIR_RSSI = -60;    // the hub must be this close when pairing
static const uint32_t DWELL_MS = 120;       // networks announce themselves every 102 ms
static const uint32_t DWELL_BLE_MS = 160;   // longer when the radio is shared with Bluetooth
static const uint8_t EVERYONE[6] = {255, 255, 255, 255, 255, 255};

struct Answer { uint8_t from[6]; int8_t rssi; uint8_t len; uint8_t data[48]; };

static QueueHandle_t answers, seen;
static std::atomic<uint32_t> bleLost{0};
static Preferences prefs;
static tri::Courier* courier;
static tri::Tour tour;
static tri::Job job;
static uint8_t hub[6] = {};
static bool paired = false;
static uint16_t boot;
static uint32_t talkedAt = 0, unanswered = 0, sendErrors = 0, scans = 0, failedScans = 0;

// ------------------------------------------------------------------ radio ----
static void onPacket(const esp_now_recv_info_t* i, const uint8_t* d, int n) {
  Answer a;
  if (n < 4 || n > (int)sizeof(a.data) || d[3] != tri::ANSWER) return;
  memcpy(a.from, i->src_addr, 6);
  a.rssi = (int8_t)i->rx_ctrl->rssi;
  a.len = (uint8_t)n;
  memcpy(a.data, d, n);
  xQueueSend(answers, &a, 0);
}

static void addPeer(const uint8_t mac[6], bool fast) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.ifidx = WIFI_IF_STA;  // channel 0 = whichever the radio is on
  if (esp_now_add_peer(&p) != ESP_OK) { Serial.println("Could not add a radio peer"); return; }
  if (!fast) return;
  esp_now_rate_config_t r = {};  // the default 1 Mbit/s would hold up the channel
  r.phymode = WIFI_PHY_MODE_11G;
  r.rate = WIFI_PHY_RATE_12M;
  const esp_err_t e = esp_now_set_peer_rate_config(mac, &r);
  if (e != ESP_OK) Serial.printf("Radio speed not set (%s)\n", esp_err_to_name(e));
}

class BleSeen : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* d) override {
    tri::Record r;
    r.ble = true;
    r.rssi = d->getRSSI();
    const uint8_t* v = d->getAddress().getVal();
    for (int k = 0; k < 6; ++k) r.mac[k] = v[5 - k];
    if (d->haveName()) strlcpy(r.name, d->getName().c_str(), sizeof(r.name));
    if (xQueueSend(seen, &r, 0) != pdTRUE) ++bleLost;
  }
} bleSeen;

static void drainBle() {
  tri::Record r;
  while (xQueueReceive(seen, &r, 0) == pdTRUE) courier->add(r, millis());
}

static void keepBleRunning() {
  NimBLEScan* s = NimBLEDevice::getScan();
  if (!job.ble) { if (s->isScanning()) s->stop(); return; }
  if (s->isScanning()) return;
  s->setInterval(100);
  s->setWindow(job.channels ? 50 : 85);  // leave air time for WiFi and for the hub
  s->start(0, false, true);
}

// ----------------------------------------------------------------- the hub ----
static void applyJob() {
  if (courier->job() == job) return;
  const bool ble = job.ble != courier->job().ble || (job.channels != 0) != (courier->job().channels != 0);
  job = courier->job();
  tour.set(job);
  if (ble) { NimBLEDevice::getScan()->stop(); xQueueReset(seen); }
  Serial.printf("[%lu] Node %d of %d now scans: %s\n", (unsigned long)millis(), courier->number(), courier->team(),
                tri::describe(job).c_str());
}

static bool waitAnswer(uint32_t ms) {
  Answer a;
  const uint32_t from = millis();
  for (uint32_t gone = 0; gone < ms; gone = millis() - from) {
    if (xQueueReceive(answers, &a, pdMS_TO_TICKS(ms - gone)) != pdTRUE) return false;
    if (paired) {
      if (memcmp(a.from, hub, 6)) continue;
      if (courier->answer(a.data, a.len, millis())) return true;
      continue;
    }
    if (a.rssi < PAIR_RSSI) { Serial.printf("A hub answered, but too far away (%d dBm)\n", a.rssi); continue; }
    courier->answer(a.data, a.len, millis());
    if (!courier->hubThere(millis())) continue;  // not a proper answer to us
    memcpy(hub, a.from, 6);
    prefs.putBytes("hub", hub, 6);
    paired = true;
    addPeer(hub, true);
    Serial.printf("Paired with hub %02X:%02X:%02X:%02X:%02X:%02X\n", hub[0], hub[1], hub[2], hub[3], hub[4], hub[5]);
    return true;
  }
  return false;
}

static void goHome() {
  const esp_err_t e = esp_wifi_set_channel(tri::HOME_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (e != ESP_OK) Serial.printf("Home channel failed (%s)\n", esp_err_to_name(e));
}

static void sayHello() {
  const std::vector<uint8_t> h = tri::Courier::hello(boot, hub);
  goHome();
  if (esp_now_send(EVERYONE, h.data(), h.size()) != ESP_OK) ++sendErrors;
}

// Hands over what was found. Whatever is not confirmed is kept and sent again.
static void talk() {
  goHome();
  talkedAt = millis();
  for (int packets = 0; packets < 4; ++packets) {
    bool ok = false;
    for (int tries = 0; tries < 2 && !ok; ++tries) {
      const std::vector<uint8_t>& p = courier->report();
      if (esp_now_send(hub, p.data(), p.size()) != ESP_OK) ++sendErrors;
      ok = waitAnswer(40);
      if (!ok) ++unanswered;
    }
    if (!ok || courier->waiting() < tri::MAX_PACKET) break;
  }
  applyJob();
}

// ----------------------------------------------------------------- scanning ----
static uint8_t authCode(wifi_auth_mode_t m) {  // numbers of tri::authLabel
  switch (m) {
    case WIFI_AUTH_OPEN:            return 1;
    case WIFI_AUTH_WEP:             return 2;
    case WIFI_AUTH_WPA_PSK:         return 3;
    case WIFI_AUTH_WPA2_PSK:        return 4;
    case WIFI_AUTH_WPA_WPA2_PSK:    return 5;
    case WIFI_AUTH_WPA2_ENTERPRISE: return 6;
    case WIFI_AUTH_WPA3_PSK:        return 7;
    case WIFI_AUTH_WPA2_WPA3_PSK:   return 8;
    case WIFI_AUTH_OWE:             return 9;
    default:                        return 0;
  }
}

static void scanChannel(uint8_t ch) {
  ++scans;
  if (WiFi.scanNetworks(true, true, true, job.ble ? DWELL_BLE_MS : DWELL_MS, ch) == WIFI_SCAN_FAILED) {
    ++failedScans;
    delay(10);
    return;
  }
  int found;
  while ((found = WiFi.scanComplete()) == WIFI_SCAN_RUNNING) { drainBle(); delay(2); }
  for (int i = 0; i < found; ++i) {
    tri::Record r;
    if (!WiFi.BSSID(i, r.mac)) continue;
    r.channel = (uint8_t)WiFi.channel(i);
    r.rssi = (int8_t)WiFi.RSSI(i);
    r.auth = authCode(WiFi.encryptionType(i));
    strlcpy(r.name, WiFi.SSID(i).c_str(), sizeof(r.name));
    courier->add(r, millis());
  }
  WiFi.scanDelete();
}

// -------------------------------------------------------------------- rest ----
static void ledAndButton(bool there) {
  const uint32_t t = millis();
  bool on;
  if (!there) on = (t / 150) % 2;          // fast blink: looking for the hub
  else if (job.idle()) on = t % 2000 < 100;  // short blip: ready, nothing to do
  else on = true;                          // solid: scanning
  digitalWrite(LED_PIN, on ? LOW : HIGH);

  static uint32_t since = 0;
  if (digitalRead(BUTTON) == HIGH) since = 0;
  else if (!since) since = t | 1;
  else if (t - since > 3000) {
    Serial.println("Hub forgotten, restarting");
    prefs.remove("hub");
    delay(200);
    ESP.restart();
  }
}

static void report() {
  static uint32_t last = 0;
  if (millis() - last < 10000) return;
  last = millis();
  Serial.printf("[%lu] %s, node %d of %d, job: %s, delivered=%lu waiting=%u bytes lost=%lu scans=%lu failed=%lu "
                "unanswered=%lu senderr=%lu free=%u\n",
                (unsigned long)last, !paired ? "looking for a hub" : courier->hubThere(last) ? "hub ok" : "hub away",
                courier->number(), courier->team(), tri::describe(job).c_str(), (unsigned long)courier->delivered(),
                (unsigned)courier->waiting(), (unsigned long)(courier->lost() + bleLost), (unsigned long)scans,
                (unsigned long)failedScans, (unsigned long)unanswered, (unsigned long)sendErrors,
                (unsigned)ESP.getFreeHeap());
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never wait for a computer that is not there
  delay(300);
  Serial.printf("\n=== Triscuit node %s ===\n", BUILD);
  pinMode(LED_PIN, OUTPUT);
  pinMode(BUTTON, INPUT_PULLUP);
  answers = xQueueCreate(6, sizeof(Answer));
  seen = xQueueCreate(100, sizeof(tri::Record));
  boot = (uint16_t)esp_random();
  courier = new tri::Courier(boot);
  prefs.begin("triscuit");
  paired = prefs.getBytes("hub", hub, 6) == 6;

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setBandMode(WIFI_BAND_MODE_AUTO);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  if (esp_now_init() != ESP_OK) Serial.println("ESP-NOW failed to start");
  esp_now_set_wake_window(65535);  // keep listening
  esp_now_register_recv_cb(onPacket);
  addPeer(EVERYONE, false);
  if (paired) addPeer(hub, true);

  NimBLEDevice::init("");
  NimBLEScan* s = NimBLEDevice::getScan();
  s->setScanCallbacks(&bleSeen, true);  // true: hear a device again when it is closer
  s->setActiveScan(false);
  s->setMaxResults(0);
  Serial.printf("This node: %s\n", WiFi.macAddress().c_str());
}

void loop() {
  const bool there = paired && courier->hubThere(millis());
  ledAndButton(there);
  report();
  if (!there) {  // wait on the home channel; whatever was found so far is kept
    static uint32_t called = 0;
    if (NimBLEDevice::getScan()->isScanning()) NimBLEDevice::getScan()->stop();
    if (millis() - called > 300) {
      called = millis();
      sayHello();
      if (!waitAnswer(60) && paired) talk();
    }
    delay(5);
    return;
  }
  keepBleRunning();
  drainBle();
  if (job.channels) scanChannel(tour.next());
  else delay(5);
  drainBle();
  const uint32_t quiet = millis() - talkedAt;
  if ((courier->waiting() && quiet > 250) || quiet > 800) talk();
}
