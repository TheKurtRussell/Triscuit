// A pretend manager talking to the hub.
#undef NDEBUG
#include <assert.h>
#include "HubLink.h"
struct Fake : bl::Port {
  uint32_t t = 0; std::string rx; bool stuck = false;
  uint32_t now() override { return t; }
  size_t room() override { return 240; }
  bool notify(const uint8_t* d, size_t n) override { if (stuck) return false; rx.append((const char*)d, n); return true; }
  void log(const char*) override {}
  std::string take() { std::string s; s.swap(rx); return s; }
};
static Fake p;
static bl::Link l(p);
static std::string w(const std::string& s) { l.onWrite(s.data(), s.size()); l.tick(); return p.take(); }
static std::string out() { l.tick(); return p.take(); }

int main() {
  const uint8_t a[6] = {0xAA, 0xBB, 0xCC, 1, 2, 3}, b[6] = {0xAA, 0xBB, 0xCC, 1, 2, 4};
  l.ap(a, "x", 6, -50, "[OPEN]"); assert(out().empty());  // nobody listening
  l.onSubscribe();
  assert(out() == "TIME:REQUEST:\nSTATUS:1:Ready\n");
  assert(w("TIME:SYNC:1").empty());
  uint16_t e = l.epoch();
  assert(w("CMD:wardriveall:\n") == "RSP:wardriveall:OK\nSTATUS:2:Scan started: wardriveall\n");
  assert(l.wifi24() && l.wifi5() && l.ble() && l.epoch() != e);
  e = l.epoch();
  w("CMD:wardriveall:"); assert(l.epoch() == e);  // a repeated command changes nothing
  l.ap(a, "Cafe, two", 149, -60, "[WPA2_PSK]");
  assert(out() == "DATA:AP:Cafe_ two,AA:BB:CC:01:02:03,149,-60,[WPA2_PSK]\n");
  l.ap(a, "Cafe, two", 149, -61, "[WPA2_PSK]"); assert(out().empty());   // another node heard it too
  l.ap(a, "Cafe, two", 149, -50, "[WPA2_PSK]"); assert(!out().empty());  // clearly closer
  l.bt(b, "", -80); assert(out() == "DATA:BT:,AA:BB:CC:01:02:04,-80,BLE\n");
  w("CMD:wardrive5g:"); l.bt(b, "", -20); l.ap(b, "low", 6, -20, "[OPEN]"); assert(out().empty());
  assert(w("CMD:attack:x") == "RSP:attack:ERROR:unsupported\n");
  p.stuck = true;  // manager too slow: ask the nodes to wait, long before anything is dropped
  int k = 0;
  for (; l.room(); ++k) { uint8_t m[6] = {2, 0, 0, 0, (uint8_t)(k >> 8), (uint8_t)k}; l.ap(m, "some network", 36, -60, "[OPEN]"); }
  for (int i = 0; i < 127; ++i, ++k) { uint8_t m[6] = {2, 0, 0, 0, (uint8_t)(k >> 8), (uint8_t)k}; l.ap(m, "some network", 36, -60, "[OPEN]"); }
  assert(l.dropped() == 0);
  p.stuck = false;
  std::string all;
  for (int i = 0; i < 100; ++i) all += out();
  size_t lines = 0;
  for (char c : all) lines += c == '\n';
  assert((int)lines == k && l.room());
  assert(w("CMD:stopscan:") == "RSP:stopscan:OK\nSTATUS:1:Ready\n" && !l.scanning());
  l.onDisconnect(); assert(!l.subscribed());
  puts("Hub tests passed");
}
