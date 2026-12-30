// The Triscuit cluster, without any radio code, so it can be tested on a PC
// (test/test_cluster.cpp): who scans what, the packets between hub and nodes,
// and delivery that survives lost packets. MIT License.
#pragma once
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>

namespace tri {

static const uint8_t HOME_CHANNEL = 1;      // where the hub listens, all the time
static const int MAX_NODES = 16;            // ESP-NOW allows 20 paired boards
static const size_t MAX_PACKET = 1400;      // ESP-NOW v2 allows 1470
static const uint32_t NODE_GONE_MS = 6000;  // silent this long: others take over its work
static const uint32_t HUB_GONE_MS = 10000;  // no answer this long: the node waits for the hub

// ------------------------------------------------------------- channels ----
// "Hot" channels hold most networks and are visited every round. The others take turns.
struct Channel { uint8_t number; bool hot; };
static const Channel CHANNELS[] = {
    {1, true},    {6, true},    {11, true},   {3, false},   {9, false},   {4, false},
    {8, false},   {2, false},   {10, false},  {5, false},   {7, false},
    {36, true},   {149, true},  {44, true},   {157, true},  {40, true},   {153, true},
    {48, true},   {161, true},  {165, true},
    {52, false},  {100, false}, {56, false},  {104, false}, {60, false},  {108, false},
    {64, false},  {112, false}, {116, false}, {120, false}, {124, false}, {128, false},
    {132, false}, {136, false}, {140, false}, {144, false}};
static const int CHANNEL_COUNT = sizeof(CHANNELS) / sizeof(CHANNELS[0]);
static const int LOW_COUNT = 11;  // the first 11 are 2.4 GHz

struct Job {
  uint64_t channels = 0;  // bit i = CHANNELS[i]
  bool ble = false;
  bool idle() const { return !channels && !ble; }
  bool operator==(const Job& o) const { return channels == o.channels && ble == o.ble; }
};

// Shares list[] over k nodes, one each in turn. With more nodes than channels, some double up.
inline void deal(const std::vector<int>& list, Job* const* to, int k) {
  if (k <= 0 || list.empty()) return;
  const int n = (int)list.size(), turns = n > k ? n : k;
  for (int i = 0; i < turns; ++i) to[i % k]->channels |= 1ull << list[i % n];
}

inline void share(int from, int to, Job* const* nodes, int k) {
  std::vector<int> hot, cold, all;
  for (int i = from; i < to; ++i) { (CHANNELS[i].hot ? hot : cold).push_back(i); all.push_back(i); }
  if (k < 2) { deal(all, nodes, k); return; }
  // 2.4 GHz has only three hot channels, so one node covers those until there are plenty.
  int hotNodes = from == 0 ? (k + 2) / 4 : k - k / 2;
  if (hotNodes < 1) hotNodes = 1;
  deal(hot, nodes, hotNodes);
  deal(cold, nodes + hotNodes, k - hotNodes);
}

// Splits the work over n nodes. Order in which nodes are added: 2.4 GHz, 5 GHz,
// Bluetooth, then mostly 5 GHz, which has the most channels to get through.
inline void plan(int n, bool w24, bool w5, bool ble, Job* out) {
  for (int i = 0; i < n; ++i) out[i] = Job();
  if (n <= 0 || (!w24 && !w5 && !ble)) return;
  std::vector<Job*> a, b, c;
  if (n == 1) {
    if (w24) a.push_back(&out[0]);
    if (w5) b.push_back(&out[0]);
    out[0].ble = ble;
  } else if (n == 2 && w24 && w5 && ble) {
    a.push_back(&out[0]);
    out[0].ble = true;
    b.push_back(&out[1]);
  } else {
    static const char ORDER[] = {'a', 'b', 'c', 'b', 'b', 'a', 'b', 'a', 'b', 'c'};
    for (int i = 0, k = 0; i < n; ++k) {
      const char r = ORDER[k % (int)sizeof(ORDER)];
      if (r == 'a' ? !w24 : r == 'b' ? !w5 : !ble) continue;
      if (r == 'a') a.push_back(&out[i]);
      else if (r == 'b') b.push_back(&out[i]);
      else out[i].ble = true;
      ++i;
    }
  }
  share(0, LOW_COUNT, a.data(), (int)a.size());
  share(LOW_COUNT, CHANNEL_COUNT, b.data(), (int)b.size());
}

// "2.4 GHz x3, 5 GHz x9, BLE" for the log.
inline std::string describe(const Job& j) {
  int low = 0, high = 0;
  for (int i = 0; i < CHANNEL_COUNT; ++i) if (j.channels >> i & 1) ++(i < LOW_COUNT ? low : high);
  std::string s;
  if (low) s += "2.4 GHz x" + std::to_string(low);
  if (high) s += (s.empty() ? "" : ", ") + std::string("5 GHz x") + std::to_string(high);
  if (j.ble) s += s.empty() ? "BLE" : ", BLE";
  return s.empty() ? "idle" : s;
}

// Picks the next channel to listen on: every hot one each round, plus a few others.
class Tour {
 public:
  void set(const Job& j) {
    hot_.clear(); cold_.clear();
    for (int i = 0; i < CHANNEL_COUNT; ++i)
      if (j.channels >> i & 1) (CHANNELS[i].hot ? hot_ : cold_).push_back(CHANNELS[i].number);
    h_ = c_ = extra_ = 0;
  }
  uint8_t next() {  // 0 = nothing to do
    if (hot_.empty()) return cold_.empty() ? 0 : cold_[c_++ % cold_.size()];
    if (h_ < hot_.size()) return hot_[h_++];
    if (!cold_.empty() && extra_ < (hot_.size() + 1) / 2) { ++extra_; return cold_[c_++ % cold_.size()]; }
    h_ = 1;
    extra_ = 0;
    return hot_[0];
  }
 private:
  std::vector<uint8_t> hot_, cold_;
  size_t h_ = 0, c_ = 0, extra_ = 0;
};

// -------------------------------------------------------------- repeats ----
// Skips repeats: a device is passed on again if clearly stronger, or after a while.
template <int SETS> class Recent {
 public:
  bool shouldSend(const uint8_t mac[6], bool ble, int rssi, uint32_t now) {
    uint32_t h = ble ? 2166136261u : 2166136263u;
    for (int i = 0; i < 6; ++i) h = (h ^ mac[i]) * 16777619u;
    Entry* s = e_[(h ^ h >> 15) % SETS];
    Entry* spot = s;
    for (int i = 0; i < 4; ++i) {
      Entry& e = s[i];
      if (e.used && e.ble == ble && !memcmp(e.mac, mac, 6)) {
        if (rssi < e.rssi + 6 && now - e.at < 30000) return false;
        e.rssi = (int8_t)rssi; e.at = now;
        return true;
      }
      if (!e.used) { if (spot->used) spot = &e; }
      else if (spot->used && now - e.at > now - spot->at) spot = &e;
    }
    memcpy(spot->mac, mac, 6);
    spot->rssi = (int8_t)rssi; spot->ble = ble; spot->used = true; spot->at = now;
    return true;
  }
  void clear() { memset(e_, 0, sizeof(e_)); }
 private:
  struct Entry { uint8_t mac[6]; int8_t rssi; bool used : 1; bool ble : 1; uint32_t at; };
  Entry e_[SETS][4] = {};
};

// -------------------------------------------------------------- packets ----
struct Record {
  bool ble = false;
  uint8_t mac[6] = {};
  uint8_t channel = 0;
  int8_t rssi = 0;
  uint8_t auth = 0;
  char name[33] = "";
};

inline const char* authLabel(uint8_t a) {
  static const char* const L[] = {"[UNDEFINED]", "[OPEN]", "[WEP]", "[WPA_PSK]", "[WPA2_PSK]", "[WPA_WPA2_PSK]",
                                  "[WPA2_ENTERPRISE]", "[WPA3_PSK]", "[WPA2_WPA3_PSK]", "[OWE]"};
  return a < sizeof(L) / sizeof(L[0]) ? L[a] : L[0];
}

enum Type : uint8_t { HELLO = 1, ANSWER = 2, REPORT = 3 };
static const uint8_t VERSION = 1;

class Writer {
 public:
  explicit Writer(Type t) { b.reserve(MAX_PACKET); u8('T'); u8('R'); u8(VERSION); u8(t); }
  void u8(uint8_t v) { b.push_back(v); }
  void u16(uint16_t v) { num(v, 2); }
  void u32(uint32_t v) { num(v, 4); }
  void u64(uint64_t v) { num(v, 8); }
  void raw(const void* d, size_t n) { const uint8_t* p = (const uint8_t*)d; b.insert(b.end(), p, p + n); }
  std::vector<uint8_t> b;
 private:
  void num(uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
};

class Reader {
 public:
  Reader(const uint8_t* d, size_t n) : p_(d), n_(n) {
    if (u8() != 'T' || u8() != 'R' || u8() != VERSION) ok_ = false;
    type = u8();
  }
  uint8_t type = 0;
  bool ok() const { return ok_; }
  size_t left() const { return ok_ ? n_ : 0; }
  uint8_t u8() { return (uint8_t)num(1); }
  uint16_t u16() { return (uint16_t)num(2); }
  uint32_t u32() { return (uint32_t)num(4); }
  uint64_t u64() { return num(8); }
  bool raw(void* d, size_t n) {
    if (!ok_ || n > n_) return ok_ = false;
    memcpy(d, p_, n);
    p_ += n; n_ -= n;
    return true;
  }
 private:
  uint64_t num(size_t n) {
    uint8_t t[8] = {};
    raw(t, n);
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= (uint64_t)t[i] << (8 * i);
    return ok_ ? v : 0;
  }
  const uint8_t* p_;
  size_t n_;
  bool ok_ = true;
};

inline void pack(std::vector<uint8_t>& to, const Record& r) {
  const size_t n = strnlen(r.name, 32);
  to.push_back(r.ble);
  to.insert(to.end(), r.mac, r.mac + 6);
  to.push_back(r.channel);
  to.push_back((uint8_t)r.rssi);
  to.push_back(r.auth);
  to.push_back((uint8_t)n);
  to.insert(to.end(), r.name, r.name + n);
}

inline bool unpack(Reader& in, Record& r) {
  const uint8_t kind = in.u8();
  in.raw(r.mac, 6);
  r.channel = in.u8();
  r.rssi = (int8_t)in.u8();
  r.auth = in.u8();
  const uint8_t n = in.u8();
  if (n > 32 || kind > 1 || !in.raw(r.name, n)) return false;
  r.name[n] = '\0';
  r.ble = kind == 1;
  if (r.ble) return true;
  for (const Channel& c : CHANNELS) if (c.number == r.channel) return true;
  return r.channel >= 1 && r.channel <= 177;
}

// ----------------------------------------------------------------- node ----
// A node's memory: what it still has to hand over, and what the hub asked for.
class Courier {
 public:
  explicit Courier(uint16_t boot, size_t space = 30000) : boot_(boot), space_(space) {}

  const Job& job() const { return job_; }
  uint8_t number() const { return number_; }
  uint8_t team() const { return team_; }
  uint32_t lost() const { return lost_; }
  uint32_t delivered() const { return delivered_; }
  size_t waiting() const { return box_.size(); }
  uint32_t lastAnswer() const { return heard_; }
  bool hubThere(uint32_t now) const { return answered_ && now - heard_ < HUB_GONE_MS; }

  void add(const Record& r, uint32_t now) {
    if (!(r.ble ? job_.ble : job_.channels != 0)) return;
    if (box_.size() + 11 + 32 > space_) { ++lost_; return; }  // not marked as seen, so it can come again
    if (!recent_.shouldSend(r.mac, r.ble, r.rssi, now)) return;
    pack(box_, r);
  }

  static std::vector<uint8_t> hello(uint16_t boot, const uint8_t hub[6]) {
    Writer w(HELLO);
    w.u16(boot);
    w.raw(hub, 6);  // zeros = not paired yet
    return w.b;
  }

  // The next packet to send. Unanswered packets are repeated exactly, so none count twice.
  const std::vector<uint8_t>& report() {
    if (!out_.empty()) return out_;
    Writer w(REPORT);
    w.u16(boot_); w.u16(seq_); w.u16(session_); w.u32(lost_);
    size_t n = 0;
    while (n < box_.size()) {
      const size_t one = 11 + box_[n + 10];
      if (w.b.size() + n + one > MAX_PACKET) break;
      n += one;
    }
    w.raw(box_.data(), n);
    taken_ = n;
    out_ = w.b;
    return out_;
  }

  // Returns true if this answers the last packet.
  bool answer(const uint8_t* d, size_t len, uint32_t now) {
    Reader in(d, len);
    const uint16_t boot = in.u16(), seq = in.u16(), session = in.u16();
    const bool taken = in.u8() != 0;
    Job j;
    j.channels = in.u64() & ((1ull << CHANNEL_COUNT) - 1);
    j.ble = in.u8() != 0;
    const uint8_t number = in.u8(), team = in.u8();
    if (!in.ok() || in.type != ANSWER || boot != boot_) return false;
    const bool mine = !out_.empty() && seq == seq_;
    if (!mine && answered_) return false;  // a late repeat: its orders may be old
    if (mine && taken) {
      for (size_t i = 0; i < taken_; i += 11 + box_[i + 10]) ++delivered_;
      box_.erase(box_.begin(), box_.begin() + taken_);
      out_.clear();
      ++seq_;
    }
    if (session != session_) {  // a new drive: start clean
      session_ = session;
      box_.clear(); recent_.clear();
      if (!out_.empty()) { out_.clear(); ++seq_; }
    }
    job_ = j;
    number_ = number;
    team_ = team;
    heard_ = now;
    answered_ = true;
    return mine;
  }

 private:
  uint16_t boot_, seq_ = 1, session_ = 0;
  size_t space_, taken_ = 0;
  std::vector<uint8_t> box_, out_;
  Recent<256> recent_;
  Job job_;
  uint8_t number_ = 0, team_ = 0;
  uint32_t lost_ = 0, delivered_ = 0, heard_ = 0;
  bool answered_ = false;
};

// ------------------------------------------------------------------ hub ----
class Roster {
 public:
  struct Node {
    bool used = false, up = false, met = false;
    uint8_t mac[6] = {};
    uint16_t boot = 0, seq = 0;
    uint32_t heard = 0, records = 0, lost = 0, packets = 0, repeats = 0;
    int8_t rssi = 0;
    Job job;
  };
  Node nodes[MAX_NODES];

  int find(const uint8_t mac[6]) const {
    for (int i = 0; i < MAX_NODES; ++i) if (nodes[i].used && !memcmp(nodes[i].mac, mac, 6)) return i;
    return -1;
  }
  int add(const uint8_t mac[6]) {
    const int have = find(mac);
    if (have >= 0) return have;
    for (int i = 0; i < MAX_NODES; ++i) {
      if (nodes[i].used) continue;
      nodes[i] = Node();
      nodes[i].used = true;
      memcpy(nodes[i].mac, mac, 6);
      return i;
    }
    return -1;
  }
  void clear() { for (Node& n : nodes) n = Node(); }
  int known() const { int k = 0; for (const Node& n : nodes) k += n.used; return k; }
  int up() const { int k = 0; for (const Node& n : nodes) k += n.up; return k; }

  // Call often. Shares the work out again when a node comes or goes or the wish changes.
  bool update(bool w24, bool w5, bool ble, uint32_t now) {
    bool changed = w24 != w24_ || w5 != w5_ || ble != ble_ || dirty_;
    for (Node& n : nodes)
      if (n.up && now - n.heard > NODE_GONE_MS) { n.up = false; changed = true; }
    if (!changed) return false;
    dirty_ = false;
    w24_ = w24; w5_ = w5; ble_ = ble;
    Job jobs[MAX_NODES];
    plan(up(), w24, w5, ble, jobs);
    int k = 0;
    for (Node& n : nodes) n.job = n.up ? jobs[k++] : Job();
    return true;
  }

  // One packet from a known node. Gives each new record to take(record) and
  // returns the answer to send back. room = false leaves the records with the node.
  template <class F>
  std::vector<uint8_t> report(int id, const uint8_t* d, size_t len, int rssi, uint16_t session, bool room, uint32_t now, F take) {
    Node& n = nodes[id];
    Reader in(d, len);
    const uint16_t boot = in.u16(), seq = in.u16(), theirs = in.u16();
    const uint32_t lost = in.u32();
    if (!in.ok() || in.type != REPORT) return {};
    seen(n, rssi, now);
    ++n.packets;
    const bool again = n.met && boot == n.boot && seq == n.seq;
    const bool taken = again || room || !in.left();
    if (again) {
      ++n.repeats;
    } else if (taken) {
      n.met = true;
      n.boot = boot;
      n.seq = seq;
      n.lost = lost;
      Record r;
      while (in.left() && unpack(in, r)) {
        if (theirs != session) continue;  // from before this drive
        ++n.records;
        take(r);
      }
    }
    return answer(id, boot, seq, session, taken);
  }

  std::vector<uint8_t> welcome(int id, uint16_t boot, int rssi, uint16_t session, uint32_t now) {
    seen(nodes[id], rssi, now);
    return answer(id, boot, 0, session, false);
  }

 private:
  void seen(Node& n, int rssi, uint32_t now) {
    if (!n.up) { n.up = true; dirty_ = true; }
    n.heard = now;
    n.rssi = (int8_t)rssi;
  }
  std::vector<uint8_t> answer(int id, uint16_t boot, uint16_t seq, uint16_t session, bool taken) {
    if (dirty_) update(w24_, w5_, ble_, nodes[id].heard);
    Writer w(ANSWER);
    w.u16(boot); w.u16(seq); w.u16(session);
    w.u8(taken);
    w.u64(nodes[id].job.channels);
    w.u8(nodes[id].job.ble);
    w.u8((uint8_t)(id + 1));
    w.u8((uint8_t)up());
    return w.b;
  }
  bool w24_ = false, w5_ = false, ble_ = false, dirty_ = false;
};

// What a HELLO asks: true if it is for this hub or for any hub.
inline bool helloFor(const uint8_t* d, size_t len, const uint8_t me[6], uint16_t& boot) {
  Reader in(d, len);
  boot = in.u16();
  uint8_t hub[6];
  static const uint8_t none[6] = {};
  return in.raw(hub, 6) && in.type == HELLO && (!memcmp(hub, me, 6) || !memcmp(hub, none, 6));
}

}  // namespace tri
