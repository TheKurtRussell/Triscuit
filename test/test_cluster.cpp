// A whole cluster on a PC: real hub and node logic, with a radio that loses packets.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>
#include <memory>
#include "Cluster.h"
using namespace tri;

static uint64_t ALL = (1ull << CHANNEL_COUNT) - 1, LOW = (1ull << LOW_COUNT) - 1;
static void mac(uint8_t* m, uint32_t v) { m[0] = 0x02; m[1] = 7; memcpy(m + 2, &v, 4); }

static void testPlan() {
  for (int n = 1; n <= MAX_NODES; ++n)
    for (int mode = 0; mode < 8; ++mode) {
      const bool a = mode & 1, b = mode & 2, c = mode & 4;
      Job j[MAX_NODES];
      plan(n, a, b, c, j);
      uint64_t ch = 0;
      bool ble = false;
      for (int i = 0; i < n; ++i) {
        ch |= j[i].channels;
        ble |= j[i].ble;
        assert(mode ? !j[i].idle() : j[i].idle());  // nobody sits around during a drive
      }
      assert(ch == ((a ? LOW : 0) | (b ? ALL & ~LOW : 0)) && ble == c);  // nothing is missed
    }
  Job j[MAX_NODES];
  for (int n : {1, 2, 3, 4, 5, 10}) {
    plan(n, true, true, true, j);
    printf("%2d scanning:", n);
    for (int i = 0; i < n; ++i) printf(" [%s]", describe(j[i]).c_str());
    puts("");
  }
}

// How long until every channel has been listened to, at 125 ms each.
static int visits(const Job& j) {
  Tour t;
  t.set(j);
  std::map<int, int> seen;
  const int want = __builtin_popcountll(j.channels);
  int k = 0;
  while ((int)seen.size() < want) { const int c = t.next(); assert(c); seen[c] = 1; ++k; assert(k < 500); }
  return k;
}
static void testTour() {
  Tour t;
  t.set(Job());
  assert(t.next() == 0);
  for (int n : {1, 2, 3, 4, 5, 10}) {
    Job j[MAX_NODES];
    plan(n, true, true, true, j);
    int worst = 0;
    for (int i = 0; i < n; ++i) if (j[i].channels) worst = std::max(worst, visits(j[i]));
    printf("%2d scanning: every channel heard within %.1f s\n", n, worst * 0.125);
  }
  Job one;  // hot channels come round far more often than the rest
  one.channels = ALL;
  t.set(one);
  std::map<int, int> c;
  for (int i = 0; i < 1000; ++i) ++c[t.next()];
  assert(c[36] > 40 && c[6] == c[36] && c[144] > 5 && c[36] > 3 * c[144]);
}

struct Sim {
  Roster hub;
  std::vector<std::unique_ptr<Courier>> node;
  std::vector<bool> on;
  std::map<uint32_t, int> got;
  uint32_t t = 1000, made = 0;
  uint16_t session = 77;
  int loss = 0;
  bool room = true, w24 = true, w5 = true, ble = true;

  explicit Sim(int n) {
    for (int i = 0; i < n; ++i) {
      uint8_t m[6];
      mac(m, 0xAA0000 + i);
      hub.add(m);
      node.emplace_back(new Courier((uint16_t)(100 + i)));
      on.push_back(true);
    }
  }
  bool lost() { return rand() % 100 < loss; }
  void talk(int i) {
    const std::vector<uint8_t> p = node[i]->report();
    assert(p.size() <= MAX_PACKET);
    for (int k = 0; k < 2; ++k) {
      if (lost()) continue;
      const auto a = hub.report(i, p.data(), p.size(), -40, session, room, t, [this](const Record& r) {
        uint32_t v; memcpy(&v, r.mac + 2, 4); ++got[v];
      });
      assert(!a.empty());
      if (lost()) continue;
      assert(node[i]->answer(a.data(), a.size(), t));
      return;
    }
  }
  void step(int perNode) {
    t += 250;
    hub.update(w24, w5, ble, t);
    for (size_t i = 0; i < node.size(); ++i) {
      if (!on[i]) continue;
      for (int k = 0; k < perNode; ++k) {
        if (node[i]->job().idle()) break;
        Record r;
        mac(r.mac, ++made);
        r.ble = node[i]->job().ble && (!node[i]->job().channels || k % 2);
        r.channel = r.ble ? 0 : 36;
        r.rssi = -70;
        snprintf(r.name, sizeof(r.name), "net %u", (unsigned)made);
        node[i]->add(r, t);
      }
      talk((int)i);
    }
  }
  uint64_t covered() { uint64_t c = 0; for (size_t i = 0; i < node.size(); ++i) if (on[i]) c |= node[i]->job().channels; return c; }
};

static void testDelivery() {
  for (int loss : {0, 30, 60}) {
    Sim s(10);
    s.loss = loss;
    for (int i = 0; i < 400; ++i) s.step(12);
    for (int i = 0; i < 400; ++i) { s.t += 250; for (int k = 0; k < 10; ++k) s.talk(k); }
    uint32_t lost = 0;
    for (auto& n : s.node) lost += n->lost();
    for (auto& g : s.got) assert(g.second == 1);  // never twice
    printf("%d%% of packets lost: %u found, %zu delivered, %u did not fit\n", loss, s.made, s.got.size(), lost);
    assert(s.got.size() + lost == s.made && s.made > 30000);
    if (loss <= 30) assert(lost == 0);
  }
}

static void testDropout() {
  Sim s(5);
  s.loss = 10;
  for (int i = 0; i < 20; ++i) s.step(1);
  assert(s.covered() == ALL && s.hub.up() == 5);
  s.on[1] = false;
  for (int i = 0; i < 40; ++i) s.step(1);  // 10 s
  assert(s.hub.up() == 4 && s.covered() == ALL);
  s.on[1] = true;
  for (int i = 0; i < 12; ++i) s.step(1);
  assert(s.hub.up() == 5 && s.covered() == ALL);
  s.w24 = s.w5 = s.ble = false;  // stop
  for (int i = 0; i < 12; ++i) s.step(1);
  assert(s.covered() == 0);
}

static void testSlowManager() {
  Sim s(3);
  for (int i = 0; i < 10; ++i) s.step(5);
  s.room = false;
  const size_t before = s.got.size();
  for (int i = 0; i < 20; ++i) s.step(5);
  assert(s.got.size() == before && s.hub.up() == 3);  // the nodes keep them and stay in the team
  s.room = true;
  for (int i = 0; i < 40; ++i) s.step(0);
  assert(s.got.size() == s.made);
}

static void testNewDrive() {
  Sim s(2);
  for (int i = 0; i < 10; ++i) s.step(3);
  Record r;
  mac(r.mac, 999999999);
  r.channel = 6;
  r.rssi = -60;
  s.node[0]->add(r, s.t);
  s.session = 78;  // app reconnected before this was handed over
  s.step(0); s.step(0);
  assert(!s.got.count(999999999));
  s.node[0]->add(r, s.t);  // and it can be found again
  s.step(0);
  assert(s.got[999999999] == 1);
}

static void testPairing() {
  const uint8_t me[6] = {1, 2, 3, 4, 5, 6}, other[6] = {9, 9, 9, 9, 9, 9}, none[6] = {};
  uint16_t boot = 0;
  auto h = Courier::hello(55, none);
  assert(helloFor(h.data(), h.size(), me, boot) && boot == 55);
  h = Courier::hello(55, me);
  assert(helloFor(h.data(), h.size(), me, boot));
  h = Courier::hello(55, other);
  assert(!helloFor(h.data(), h.size(), me, boot));
  Roster hub;
  Courier c(55);
  const int id = hub.add(other);
  assert(hub.add(other) == id && hub.known() == 1);
  hub.update(true, true, true, 10);
  const auto w = hub.welcome(id, 55, -30, 5, 20);
  assert(!c.hubThere(20));
  c.answer(w.data(), w.size(), 20);
  assert(c.hubThere(20) && c.job().channels == ALL && c.job().ble && c.number() == 1);
  assert(!c.hubThere(20 + HUB_GONE_MS));
  uint8_t m[6];
  for (int i = 0; i < 40; ++i) { mac(m, i); hub.add(m); }
  assert(hub.known() == MAX_NODES);
}

static void testRubbish() {  // anyone nearby can send bytes at the radio
  Roster hub;
  const uint8_t m[6] = {1, 1, 1, 1, 1, 1};
  hub.add(m);
  Courier c(3);
  Record r;
  r.channel = 6;
  std::vector<uint8_t> good;
  { Writer w(REPORT); w.u16(3); w.u16(1); w.u16(0); w.u32(0); for (int i = 0; i < 20; ++i) { strcpy(r.name, "abc"); pack(w.b, r); } good = w.b; }
  for (int i = 0; i < 200000; ++i) {
    std::vector<uint8_t> b = good;
    for (int k = rand() % 6; k >= 0; --k) b[4 + rand() % (b.size() - 4)] = (uint8_t)rand();
    b.resize(rand() % (b.size() + 1));
    hub.report(0, b.data(), b.size(), -50, 0, true, i, [](const Record& x) {
      assert(strlen(x.name) <= 32 && (x.ble || (x.channel >= 1 && x.channel <= 177)));
    });
    uint16_t boot;
    helloFor(b.data(), b.size(), m, boot);
    if (b.size() > 3) b[3] = ANSWER;
    c.answer(b.data(), b.size(), i);
    if (i % 50 == 0) c.report();
  }
}

static void testRecent() {
  static Recent<16> r;
  uint8_t a[6];
  mac(a, 1);
  assert(r.shouldSend(a, false, -70, 0) && !r.shouldSend(a, false, -66, 100) && r.shouldSend(a, false, -64, 200));
  assert(r.shouldSend(a, true, -70, 200) && !r.shouldSend(a, false, -64, 30000) && r.shouldSend(a, false, -64, 30300));
  for (int i = 2; i < 5000; ++i) { mac(a, i); assert(r.shouldSend(a, false, -70, 31000 + i)); assert(!r.shouldSend(a, false, -70, 31000 + i)); }
}

int main() {
  srand(1);
  testPlan(); testTour(); testDelivery(); testDropout(); testSlowManager(); testNewDrive(); testPairing(); testRubbish(); testRecent();
  puts("Cluster tests passed");
}
