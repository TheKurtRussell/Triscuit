// The manager side of the hub: the Biscuit Manager text protocol. No radio
// code, so it can be tested on a PC (test/test_hub.cpp). MIT License.
// Started as BridgeLink.h in TheKurtRussell/biscuit-diy-esp32.
// Source: Biscuit Wiki > 3rd-Party Integration (GATT Reference, Commands, Wardrive).
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "Cluster.h"

namespace bl {

struct Port {
  virtual ~Port() {}
  virtual uint32_t now() = 0;
  virtual bool notify(const uint8_t* data, size_t len) = 0;  // false = try again later
  virtual size_t room() = 0;                                 // bytes per notification
  virtual void log(const char* line) = 0;
};

class Link {
 public:
  explicit Link(Port& p) : p_(p) {}

  bool wifi24() const { return w24_; }
  bool wifi5() const { return w5_; }
  bool wifi() const { return w24_ || w5_; }
  bool ble() const { return ble_; }
  bool scanning() const { return w24_ || w5_ || ble_; }
  bool subscribed() const { return sub_; }
  uint32_t sent() const { return sent_; }
  uint32_t dropped() const { return dropped_; }
  uint16_t epoch() const { return epoch_; }        // changes with every new drive
  bool room() const { return out_.size() < 8000; }  // false = the manager is behind: let nodes wait

  std::string status() const {
    return std::string("{\"status\":") + (scanning() ? "2" : "1") + ",\"battery\":-1,\"sd\":false}";
  }

  void onSubscribe() {
    reset();
    sub_ = true;
    lastTime_ = p_.now();
    line("TIME:REQUEST:");
    line("STATUS:1:Ready");
  }
  void onDisconnect() { reset(); }

  // Raw bytes from the Command characteristic; may hold several lines.
  void onWrite(const char* data, size_t len) {
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i) {
      if (i < len && data[i] != '\n') continue;
      size_t end = i;
      while (end > start && (data[end - 1] == '\r' || data[end - 1] == '\0')) --end;
      if (end > start) command(std::string(data + start, end - start));
      start = i + 1;
    }
  }

  void ap(const uint8_t mac[6], const char* ssid, int ch, int rssi, const char* auth) {
    if (!sub_ || !(ch > 14 ? w5_ : w24_) || !recent_.shouldSend(mac, false, rssi, p_.now())) return;
    char b[128];
    snprintf(b, sizeof(b), "DATA:AP:%s,%s,%d,%d,%s", clean(ssid).c_str(), addr(mac).c_str(), ch, rssi, auth);
    data(b);
  }
  void bt(const uint8_t mac[6], const char* name, int rssi) {
    if (!sub_ || !ble_ || !recent_.shouldSend(mac, true, rssi, p_.now())) return;
    char b[128];
    snprintf(b, sizeof(b), "DATA:BT:%s,%s,%d,BLE", clean(name).c_str(), addr(mac).c_str(), rssi);
    data(b);
  }

  // Call often: sends queued text and repeats the time request until answered.
  void tick() {
    if (!sub_) return;
    const uint32_t t = p_.now();
    if (!timed_ && t - lastTime_ >= 5000) { lastTime_ = t; line("TIME:REQUEST:"); }
    flush();
  }

 private:
  void reset() {
    sub_ = w24_ = w5_ = ble_ = timed_ = false;
    out_.clear();
    fresh();
  }

  static std::string addr(const uint8_t m[6]) {
    char b[18];
    snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
  }
  static std::string clean(const char* s) {
    std::string r;
    for (size_t i = 0; s && s[i] && i < 32; ++i) {
      const uint8_t c = (uint8_t)s[i];
      r += (c == ',' || c < 0x20 || c == 0x7F) ? '_' : (char)c;
    }
    return r;
  }

  void command(const std::string& s) {
    if (s.compare(0, 10, "TIME:SYNC:") == 0) { timed_ = true; return; }
    if (s.compare(0, 4, "CMD:") != 0) return;
    const size_t colon = s.find(':', 4);
    const std::string cmd = s.substr(4, colon == std::string::npos ? std::string::npos : colon - 4);
    const std::string arg = colon == std::string::npos ? "" : s.substr(colon + 1);
    if (cmd.empty() || cmd.size() > 24) return;
    p_.log(("App: " + cmd).c_str());  // arguments are not logged: some carry WiFi passwords

    if (cmd == "stopscan") {
      w24_ = w5_ = ble_ = false;
      line("RSP:stopscan:OK");
      line("STATUS:1:Ready");
    } else if (cmd == "wardriveall") {
      start(cmd, true, true, true, "Scan started: wardriveall");
    } else if (cmd == "wardrive") {
      start(cmd, true, false, false, "Scan started: wardrive");
    } else if (cmd == "wardrive5g") {
      start(cmd, false, true, false, "Scan started: wardrive5g");
    } else if (cmd == "scanap" || cmd == "scanall") {
      start(cmd, true, true, false, "Scanning...");  // access points only, no stations
    } else if (cmd == "btwardrive") {
      start(cmd, false, false, true, "Scan started: btwardrive");
    } else if (cmd == "sniffbt" && (arg.empty() || arg == "type=all")) {
      start(cmd, false, false, true, "Scan started: all");
    } else {
      line("RSP:" + cmd + ":ERROR:unsupported");
    }
  }

  void start(const std::string& cmd, bool w24, bool w5, bool b, const char* text) {
    if (w24 != w24_ || w5 != w5_ || b != ble_) fresh();  // the app may repeat a command
    w24_ = w24;
    w5_ = w5;
    ble_ = b;
    line("RSP:" + cmd + ":OK");
    line(std::string("STATUS:2:") + text);
  }

  void fresh() { recent_.clear(); ++epoch_; }
  void data(const char* s) {
    if (out_.size() > 20000) { ++dropped_; return; }  // phone too slow: drop, keep replies flowing
    ++sent_;
    line(s);
  }
  void line(const std::string& s) { out_ += s; out_ += '\n'; }

  void flush() {
    size_t room = p_.room();
    if (room > 240) room = 240;
    for (int i = 0; i < 6 && !out_.empty(); ++i) {
      size_t n = out_.size();
      if (n > room) {
        const size_t cut = out_.rfind('\n', room - 1);
        n = cut == std::string::npos ? room : cut + 1;  // whole lines when they fit
      }
      if (!p_.notify((const uint8_t*)out_.data(), n)) return;
      out_.erase(0, n);
    }
  }

  Port& p_;
  tri::Recent<1024> recent_;
  std::string out_;
  bool sub_ = false, w24_ = false, w5_ = false, ble_ = false, timed_ = false;
  uint16_t epoch_ = 0;
  uint32_t lastTime_ = 0, sent_ = 0, dropped_ = 0;
};

}  // namespace bl
