// tb_omdc_frontend: the OMD-C front-end RTL (hw/rtl/omdc_frontend.sv, via
// Verilator) against the C++ reference model (omdc::Arbiter +
// dispatch_messages), event by event.
//
// Every datagram becomes an Ethernet frame (some with an 802.1Q tag, short ones
// padded to 60 bytes) on MAC port A or B according to its line. In serial mode
// one frame is sent at a time and the RTL is allowed to go idle before the
// next, so packets are processed in capture order, exactly like the model; the
// event streams (per channel) and all counters must then be identical. The
// concurrent mode drives both ports at line rate with the real time offsets
// and checks the delivered messages only (which line delivered a message first
// depends on timing there).
//
// Scenarios: synthetic sessions from the repo's flow generator translated to
// OMD-C (lossless, one line lossy, both lines lossy = real gaps, a refresh
// channel as a second arbitration channel), random two-line framings, and
// hand-built cases for every arbitration rule (heartbeat placeholders, reset
// numbering and dedup, held-copy upgrade, overflow, late join, end of input,
// time advance without packets), message types, malformed packets and frame
// filtering.

#include <verilated.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../../tools/omdc_synth.hpp"
#include "Vomdc_frontend.h"
#include "obl/omdc/decoder.hpp"
#include "obl/sim/generator.hpp"

using namespace obl;
using namespace obl::omdc;

namespace {

constexpr std::size_t kMaxHeld = 7;  // RTL parameter MAXH
int g_failures = 0;

#define TB_CHECK(cond)                                                              \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      ++g_failures;                                                                 \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                               \
  } while (0)

// ---------------------------------------------------------------- normalized events

enum Op : std::uint32_t {
  kOpAdd = 1, kOpModify, kOpDelete, kOpAddOdd, kOpDeleteOdd, kOpTrade, kOpTradeCxl,
  kOpSeqReset, kOpDr, kOpRefreshEnd, kOpOther, kOpGap, kOpMalformed
};

struct Ev {
  std::uint32_t op = 0, ch = 0, line = 0, seq = 0, type = 0, size = 0, sec = 0;
  std::uint64_t id = 0;
  std::uint32_t price = 0, qty = 0, side = 0, aux = 0;
  std::uint64_t aux64 = 0, ts = 0;
  bool operator==(const Ev&) const = default;
  bool same_message(const Ev& o) const {  // ignoring which line / when
    Ev a = *this, b = o;
    a.line = b.line = 0;
    a.ts = b.ts = 0;
    return a == b;
  }
};

std::string str(const Ev& e) {
  char b[256];
  std::snprintf(b, sizeof(b), "op=%u ch=%u L%u seq=%u type=%u size=%u sec=%u id=%llu px=%u qty=%u side=%u aux=%u aux64=%llu ts=%llu",
                e.op, e.ch, e.line, e.seq, e.type, e.size, e.sec, static_cast<unsigned long long>(e.id), e.price, e.qty,
                e.side, e.aux, static_cast<unsigned long long>(e.aux64), static_cast<unsigned long long>(e.ts));
  return b;
}

// Reference: the C++ model's view of a dispatched message, in the RTL's event format.
Ev from_message(const MsgContext& c, std::uint16_t type, const std::uint8_t* p, std::uint16_t size) {
  Ev e;
  e.ch = c.channel;
  e.line = c.line;
  e.seq = c.seq;
  e.type = type;
  e.size = size;
  e.ts = c.rx_ns;
  switch (type) {
    case kAddOrder: {
      const auto m = decode_add_order(p);
      e.op = kOpAdd;
      e.sec = m.security_code;
      e.id = m.order_id;
      e.price = static_cast<std::uint32_t>(m.price);
      e.qty = m.quantity;
      e.side = m.side_raw;
      e.aux = static_cast<std::uint8_t>(m.order_type);
      e.aux64 = static_cast<std::uint32_t>(m.order_book_position);
      break;
    }
    case kModifyOrder: {
      const auto m = decode_modify_order(p);
      e.op = kOpModify;
      e.sec = m.security_code;
      e.id = m.order_id;
      e.qty = m.quantity;
      e.side = m.side_raw;
      e.aux64 = static_cast<std::uint32_t>(m.order_book_position);
      break;
    }
    case kDeleteOrder: {
      const auto m = decode_delete_order(p);
      e.op = kOpDelete;
      e.sec = m.security_code;
      e.id = m.order_id;
      e.side = m.side_raw;
      break;
    }
    case kAddOddLotOrder: {
      const auto m = decode_add_odd_lot_order(p);
      e.op = kOpAddOdd;
      e.sec = m.security_code;
      e.id = m.order_id;
      e.price = static_cast<std::uint32_t>(m.price);
      e.qty = m.quantity;
      e.aux = m.broker_id;
      e.side = m.side_raw;
      break;
    }
    case kDeleteOddLotOrder: {
      const auto m = decode_delete_odd_lot_order(p);
      e.op = kOpDeleteOdd;
      e.sec = m.security_code;
      e.id = m.order_id;
      e.aux = m.broker_id;
      e.side = m.side_raw;
      break;
    }
    case kTrade: {
      const auto m = decode_trade(p);
      e.op = kOpTrade;
      e.sec = m.security_code;
      e.id = m.trade_id;
      e.price = static_cast<std::uint32_t>(m.price);
      e.qty = m.quantity;
      e.aux = static_cast<std::uint16_t>(m.trd_type);
      e.aux64 = m.trade_time;
      break;
    }
    case kTradeCancel: {
      const auto m = decode_trade_cancel(p);
      e.op = kOpTradeCxl;
      e.sec = m.security_code;
      e.id = m.trade_id;
      break;
    }
    case kSequenceReset: e.op = kOpSeqReset; e.aux = decode_sequence_reset(p).new_seq_no; break;
    case kDisasterRecoverySignal: e.op = kOpDr; e.aux = decode_disaster_recovery_signal(p).dr_status; break;
    case kRefreshComplete: e.op = kOpRefreshEnd; e.aux = decode_refresh_complete(p).last_seq_num; break;
    default: e.op = kOpOther; break;
  }
  return e;
}

struct Golden : NullVisitor {
  std::vector<Ev> ev;
  bool intercept(const MsgContext& c, std::uint16_t type, const std::uint8_t* p, std::uint16_t size) {
    ev.push_back(from_message(c, type, p, size));
    return true;
  }
  void on_gap(std::uint32_t ch, std::uint32_t first, std::uint32_t last, GapCause cause) {
    Ev e;
    e.op = kOpGap;
    e.ch = ch;
    e.seq = first;
    e.sec = last;
    e.aux = static_cast<std::uint32_t>(cause);
    ev.push_back(e);
  }
};

// ---------------------------------------------------------------- datagrams and frames

struct Dg {
  std::uint64_t ts = 0;
  std::uint32_t ch = 0;   // arbitration channel
  std::uint8_t line = 0;  // 0 = A (MAC port A), 1 = B
  std::vector<std::uint8_t> payload;
  bool vlan = false;
  int noise = 0;          // != 0: a frame the parser must drop (1 wrong port, 2 not UDP, 3 IP options, 4 fragment)
  bool frame_err = false; // MAC error flag on the last beat
  std::size_t truncate = 0;  // cut the frame to this many bytes (0 = whole)
};

std::uint32_t group_of(std::uint32_t ch, std::uint8_t line) { return 0xE9EE0101u + ((ch * 2 + line) << 8); }
std::uint16_t port_of(std::uint32_t ch) { return static_cast<std::uint16_t>(51000 + 100 * ch); }

std::vector<std::uint8_t> make_frame(const Dg& d) {
  std::vector<std::uint8_t> f;
  const std::uint32_t dst = group_of(d.ch, d.line);
  const auto put8 = [&](unsigned v) { f.push_back(static_cast<std::uint8_t>(v)); };
  const auto put16 = [&](unsigned v) { put8(v >> 8); put8(v); };
  const auto put32 = [&](std::uint32_t v) { put16(v >> 16); put16(v & 0xFFFF); };
  put8(0x01); put8(0x00); put8(0x5e); put8((dst >> 16) & 0x7F); put8((dst >> 8) & 0xFF); put8(dst & 0xFF);
  put8(0x02); put8(0); put8(0); put8(0); put8(0); put8(1);
  if (d.vlan) { put16(0x8100); put16(0x0064); }
  put16(0x0800);
  const bool options = d.noise == 3;
  const std::size_t ip_len = (options ? 24 : 20) + 8 + d.payload.size();
  const std::size_t ip_start = f.size();
  put8(options ? 0x46 : 0x45); put8(0);
  put16(static_cast<unsigned>(ip_len));
  put16(0x1234);
  put16(d.noise == 4 ? 0x2000 : 0x4000);  // MF (fragment) or DF
  put8(32);
  put8(d.noise == 2 ? 6 : 17);
  put16(0);  // checksum (not checked by the parser)
  put32(0x0A000001);
  put32(dst);
  if (options) put32(0);
  (void)ip_start;
  const std::uint16_t port = d.noise == 1 ? 40000 : port_of(d.ch);
  put16(port); put16(port);
  put16(static_cast<unsigned>(8 + d.payload.size()));
  put16(0);
  f.insert(f.end(), d.payload.begin(), d.payload.end());
  while (f.size() < 60) f.push_back(0);
  if (d.truncate && d.truncate < f.size()) f.resize(d.truncate);
  return f;
}

// ---------------------------------------------------------------- RTL driver

struct Rtl {
  std::unique_ptr<VerilatedContext> ctx = std::make_unique<VerilatedContext>();
  std::unique_ptr<Vomdc_frontend> t;
  std::vector<Ev> ev;
  std::vector<std::uint64_t> ev_cycle;
  std::uint64_t cycles = 0;

  struct Beat { bool valid; std::uint32_t data; std::uint8_t keep; bool last, err; std::uint64_t ts; };
  std::vector<Beat> q[2];
  std::size_t qi[2] = {0, 0};

  Rtl(std::uint64_t hold_ns, std::uint64_t dedup_ns, std::uint32_t channels) {
    t = std::make_unique<Vomdc_frontend>(ctx.get());
    t->rst = 1;
    t->a_valid = t->b_valid = 0;
    t->tab_we = 0;
    t->flush = 0;
    t->now_ns = 0;
    t->cfg_hold_ns = hold_ns;
    t->cfg_dedup_ns = dedup_ns;
    for (int i = 0; i < 4; ++i) tick();
    t->rst = 0;
    unsigned idx = 0;
    for (std::uint32_t ch = 0; ch < channels; ++ch)
      for (std::uint8_t line = 0; line < 2; ++line) {
        t->tab_we = 1;
        t->tab_idx = idx++;
        t->tab_valid = 1;
        t->tab_ip = group_of(ch, line);
        t->tab_port = port_of(ch);
        t->tab_ch = ch;
        t->tab_line = line;
        tick();
      }
    t->tab_we = 0;
    tick();
  }

  void tick() {
    // apply queued beats
    for (int p = 0; p < 2; ++p) {
      const bool have = qi[p] < q[p].size();
      const Beat b = have ? q[p][qi[p]] : Beat{false, 0, 0, false, false, 0};
      const bool v = b.valid;
      if (p == 0) {
        t->a_valid = v; t->a_data = b.data; t->a_keep = b.keep; t->a_last = b.last; t->a_err = b.err; t->a_ts = b.ts;
      } else {
        t->b_valid = v; t->b_data = b.data; t->b_keep = b.keep; t->b_last = b.last; t->b_err = b.err; t->b_ts = b.ts;
      }
      if (have) ++qi[p];
    }
    t->clk = 0;
    t->eval();
    t->clk = 1;
    t->eval();
    ++cycles;
    if (t->ev_valid) {
      Ev e;
      e.op = t->ev_op; e.ch = t->ev_ch; e.line = t->ev_line; e.seq = t->ev_seq; e.type = t->ev_type;
      e.size = t->ev_size; e.sec = t->ev_sec; e.id = t->ev_id; e.price = t->ev_price; e.qty = t->ev_qty;
      e.side = t->ev_side; e.aux = t->ev_aux; e.aux64 = t->ev_aux64; e.ts = t->ev_ts;
      ev.push_back(e);
      ev_cycle.push_back(cycles);
    }
  }

  // Queue a frame on a port, starting no earlier than `gap` idle beats after the previous one.
  void queue(int port, const std::vector<std::uint8_t>& f, std::uint64_t ts, bool err, std::size_t gap = 3) {
    if (qi[port] == q[port].size()) {
      q[port].clear();
      qi[port] = 0;
    }
    for (std::size_t i = 0; i < gap; ++i) q[port].push_back({false, 0, 0, false, false, 0});  // inter-frame gap
    for (std::size_t i = 0; i < f.size(); i += 4) {
      Beat b{true, 0, 0, false, false, ts};
      for (std::size_t k = 0; k < 4 && i + k < f.size(); ++k) {
        b.data |= std::uint32_t(f[i + k]) << (8 * k);
        b.keep |= 1u << k;
      }
      b.last = i + 4 >= f.size();
      b.err = b.last && err;
      q[port].push_back(b);
    }
  }

  bool busy() const { return qi[0] < q[0].size() || qi[1] < q[1].size(); }

  // After a hang the instance is abandoned: later calls return at once and
  // the remaining queued beats are discarded.
  bool stuck = false;

  void run_until_idle(std::uint64_t limit = 200'000) {
    int quiet = 0;
    std::uint64_t n = 0;
    while (quiet < 4 && !stuck) {
      tick();
      quiet = (!busy() && t->idle) ? quiet + 1 : 0;
      if (++n > limit) {
        std::fprintf(stderr, "RTL did not go idle\n");
        ++g_failures;
        stuck = true;
        qi[0] = q[0].size();
        qi[1] = q[1].size();
      }
    }
  }
};

// ---------------------------------------------------------------- comparison

bool compare_events(const char* name, const std::vector<Ev>& want, const std::vector<Ev>& got, bool messages_only) {
  std::map<std::uint32_t, std::vector<Ev>> w, g;
  for (const auto& e : want) w[e.ch].push_back(e);
  for (const auto& e : got) g[e.ch].push_back(e);
  bool ok = true;
  std::set<std::uint32_t> chans;
  for (const auto& [c, v] : w) chans.insert(c);
  for (const auto& [c, v] : g) chans.insert(c);
  for (const std::uint32_t c : chans) {
    const auto& a = w[c];
    const auto& b = g[c];
    const std::size_t n = std::min(a.size(), b.size());
    std::size_t i = 0;
    for (; i < n; ++i)
      if (messages_only ? !a[i].same_message(b[i]) : !(a[i] == b[i])) break;
    if (i == n && a.size() == b.size()) continue;
    ok = false;
    std::fprintf(stderr, "[%s] channel %u: first difference at event %zu (model %zu events, RTL %zu)\n", name, c, i,
                 a.size(), b.size());
    for (std::size_t k = i > 2 ? i - 2 : 0; k < std::min(i + 3, std::max(a.size(), b.size())); ++k) {
      std::fprintf(stderr, "  %4zu model: %s\n", k, k < a.size() ? str(a[k]).c_str() : "-");
      std::fprintf(stderr, "  %4zu RTL:   %s\n", k, k < b.size() ? str(b[k]).c_str() : "-");
    }
  }
  if (!ok) ++g_failures;
  return ok;
}

bool compare_stats(const char* name, const DecodeStats& s, Vomdc_frontend& t) {
  struct Row { const char* n; std::uint64_t model; std::uint32_t rtl; };
  const Row rows[] = {
    {"packets", s.packets, t.cnt_packets},          {"heartbeats", s.heartbeats, t.cnt_heartbeats},
    {"malformed", s.malformed_packets, t.cnt_malformed}, {"duplicates", s.duplicate_packets, t.cnt_duplicate},
    {"partial", s.partial_overlaps, t.cnt_partial}, {"held", s.held_packets, t.cnt_held},
    {"filled", s.filled_holes, t.cnt_filled},       {"gaps", s.gaps, t.cnt_gaps},
    {"missing", s.missing_messages, t.cnt_missing}, {"heartbeat gaps", s.heartbeat_gaps, t.cnt_hb_gaps},
    {"resets", s.resets, t.cnt_resets},             {"duplicate resets", s.duplicate_resets, t.cnt_dup_resets},
    {"reset+1", s.reset_plus_one, t.cnt_reset_plus_one}, {"late joins", s.late_joins, t.cnt_late_joins},
    {"dropped held", s.dropped_held, t.cnt_dropped_held}, {"messages", s.messages, t.cnt_messages},
    {"short", s.short_messages, t.cnt_short},       {"bad side", s.bad_side, t.cnt_bad_side},
  };
  bool ok = true;
  for (const auto& r : rows)
    if (static_cast<std::uint32_t>(r.model) != r.rtl) {
      std::fprintf(stderr, "[%s] counter %s: model %llu, RTL %u\n", name, r.n, static_cast<unsigned long long>(r.model),
                   r.rtl);
      ok = false;
    }
  if (t.cnt_pool_exhausted || t.cnt_fifo_overflows || t.cnt_store_errors) {
    std::fprintf(stderr, "[%s] pool exhausted %u, FIFO overflows %u, store errors %u\n", name, t.cnt_pool_exhausted,
                 t.cnt_fifo_overflows, t.cnt_store_errors);
    ok = false;
  }
  if (!ok) ++g_failures;
  return ok;
}

// Overload check. Per channel: messages and gaps follow each other without
// overlap or hole (every sequence number delivered once or reported lost), in
// order, and every message delivered is the model's message of that number.
bool check_conservation(const char* name, const std::vector<Ev>& golden, const std::vector<Ev>& ev) {
  std::map<std::pair<std::uint32_t, std::uint32_t>, const Ev*> ref;
  for (const Ev& e : golden)
    if (e.op != kOpGap && e.op != kOpMalformed) ref[{e.ch, e.seq}] = &e;
  std::map<std::uint32_t, std::uint32_t> expect;
  std::uint64_t bad = 0;
  for (const Ev& e : ev) {
    auto it = expect.find(e.ch);
    if (it != expect.end() && e.seq != it->second) {
      if (bad++ < 5) std::fprintf(stderr, "[%s] ch %u: expected seq %u, got %s\n", name, e.ch, it->second, str(e).c_str());
    }
    if (e.op != kOpGap && e.op != kOpMalformed) {
      auto r = ref.find({e.ch, e.seq});
      if (r == ref.end() || !r->second->same_message(e)) {
        if (bad++ < 5) std::fprintf(stderr, "[%s] not the model's message: %s\n", name, str(e).c_str());
      }
    }
    if (e.op == kOpSeqReset) expect.erase(e.ch);  // numbering restarts
    else expect[e.ch] = (e.op == kOpGap || e.op == kOpMalformed) ? e.sec + 1 : e.seq + 1;
  }
  if (bad) ++g_failures;
  return bad == 0;
}

// ---------------------------------------------------------------- runs

struct RunCfg {
  std::uint64_t hold_ns = 50'000;
  std::uint64_t dedup_ns = 1'000'000'000;
  std::uint32_t channels = 2;
  bool flush = true;
  // advance time without packets after the last datagram (model: Arbiter::advance)
  std::uint64_t advance_to = 0;
};

// Serial mode: model and RTL see the datagrams in the same order; results must be identical.
bool run_serial(const char* name, const std::vector<Dg>& dgs, const RunCfg& rc, std::vector<Ev>* rtl_out = nullptr) {
  Golden g;
  ArbiterConfig ac;
  ac.hold_ns = rc.hold_ns;
  ac.max_held_packets = kMaxHeld;
  ac.reset_dedup_ns = rc.dedup_ns;
  Arbiter arb(ac);
  Rtl rtl(rc.hold_ns, rc.dedup_ns, rc.channels);
  for (const Dg& d : dgs) {
    if (!d.noise) arb.on_datagram(d.ch, d.line, d.ts, d.payload.data(), d.payload.size(), g);
    rtl.queue(d.line, make_frame(d), d.ts, d.frame_err);
    rtl.run_until_idle();
  }
  if (rc.advance_to) {
    arb.advance(rc.advance_to, g);
    rtl.t->now_ns = rc.advance_to;
    rtl.run_until_idle();
  }
  if (rc.flush) {
    arb.finish(g);
    rtl.t->flush = 1;
    rtl.run_until_idle();
    rtl.t->flush = 0;
    rtl.tick();
  }
  const bool ev_ok = compare_events(name, g.ev, rtl.ev, false);
  const bool st_ok = compare_stats(name, arb.stats(), *rtl.t);
  std::printf("  %-34s %6zu datagrams, %7zu events, gaps %llu, held %llu, %9llu cycles: %s\n", name, dgs.size(),
              g.ev.size(), static_cast<unsigned long long>(arb.stats().gaps),
              static_cast<unsigned long long>(arb.stats().held_packets), static_cast<unsigned long long>(rtl.cycles),
              ev_ok && st_ok ? "identical" : "DIFFERENT");
  if (rtl_out) *rtl_out = rtl.ev;
  return ev_ok && st_ok;
}

// Concurrent mode: both ports at 10GbE line rate (322 MHz x 32 bit), frames
// started at their capture time offsets. Only valid when every message reaches
// at least one line (no real gaps): the delivered message stream must equal the
// model's.
bool run_concurrent(const char* name, const std::vector<Dg>& dgs, const RunCfg& rc, bool expect_no_refusals = true) {
  // Wire schedule at 322 cycles/us: a frame starts at its capture time or when
  // its port is free (line rate, 20 bytes of preamble + IFG per frame). Its rx
  // timestamp is when its UDP payload reaches the FIFO, which is also what the
  // model is fed (in that order): frames delayed by the line rate thus keep a
  // consistent timeline. Two frames never become visible in the same cycle.
  const std::size_t n = dgs.size();
  const std::uint64_t t0 = dgs.empty() ? 0 : dgs.front().ts;
  std::vector<Dg> w = dgs;
  std::vector<std::uint64_t> start(n);
  std::uint64_t port_free[2] = {0, 0}, max_delay = 0;
  std::set<std::uint64_t> vis_used;
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t target = (dgs[i].ts - t0) * 322 / 1000;
    std::uint64_t st = std::max(target, port_free[dgs[i].line]);
    std::uint64_t vis = st + (dgs[i].vlan ? 1 : 0);
    while (vis_used.count(vis)) ++st, ++vis;
    vis_used.insert(vis);
    start[i] = st;
    port_free[dgs[i].line] = st + (make_frame(dgs[i]).size() + 3) / 4 + 5;
    max_delay = std::max(max_delay, st - target);
    w[i].ts = t0 + vis * 1000 / 322;
  }
  std::vector<std::size_t> by_ts(n), by_start(n);
  for (std::size_t i = 0; i < n; ++i) by_ts[i] = by_start[i] = i;
  std::stable_sort(by_ts.begin(), by_ts.end(), [&](std::size_t a, std::size_t b) { return w[a].ts < w[b].ts; });
  std::stable_sort(by_start.begin(), by_start.end(), [&](std::size_t a, std::size_t b) { return start[a] < start[b]; });

  Golden g;
  ArbiterConfig ac;
  ac.hold_ns = rc.hold_ns;
  ac.max_held_packets = kMaxHeld;
  Arbiter arb(ac);
  for (std::size_t i : by_ts) arb.on_datagram(w[i].ch, w[i].line, w[i].ts, w[i].payload.data(), w[i].payload.size(), g);
  arb.finish(g);

  Rtl rtl(rc.hold_ns, rc.dedup_ns, rc.channels);
  std::uint64_t c0 = rtl.cycles;  // quiet stretches are skipped
  std::size_t next = 0;
  while (next < n || rtl.busy()) {
    if (next < n && !rtl.busy() && rtl.t->idle && start[by_start[next]] > rtl.cycles - c0)
      c0 = rtl.cycles - start[by_start[next]];
    while (next < n && start[by_start[next]] <= rtl.cycles - c0) {
      const Dg& d = w[by_start[next++]];
      rtl.queue(d.line, make_frame(d), d.ts, false, 0);
    }
    rtl.tick();
  }
  rtl.run_until_idle();
  rtl.t->flush = 1;
  rtl.run_until_idle();
  rtl.t->flush = 0;
  const bool ok = expect_no_refusals ? compare_events(name, g.ev, rtl.ev, true) : check_conservation(name, g.ev, rtl.ev);
  std::printf("    RTL: %zu events, gaps %u, frames refused %u, frames A/B %u/%u, packets %u, duplicates %u, held %u\n",
              rtl.ev.size(), rtl.t->cnt_gaps, rtl.t->cnt_fifo_overflows, rtl.t->cnt_frames_a, rtl.t->cnt_frames_b,
              rtl.t->cnt_packets, rtl.t->cnt_duplicate, rtl.t->cnt_held);
  std::printf("    frames delayed by the line rate up to %.1f us\n", static_cast<double>(max_delay) / 322.0);
  if (expect_no_refusals) TB_CHECK(rtl.t->cnt_fifo_overflows == 0);
  std::printf("  %-34s %6zu datagrams, %7zu events, both ports concurrent, %9llu cycles: %s\n", name, dgs.size(),
              g.ev.size(), static_cast<unsigned long long>(rtl.cycles),
              ok ? (expect_no_refusals ? "same messages" : "conserved") : "DIFFERENT");
  return ok;
}

// ---------------------------------------------------------------- synthetic sessions

struct CaptureOut {
  std::vector<Dg>* out;
  void packet(int line, std::uint64_t ts, const std::uint8_t* p, std::size_t n) {
    Dg d;
    d.ts = ts;
    d.ch = static_cast<std::uint32_t>(line / 2);
    d.line = static_cast<std::uint8_t>(line % 2);
    d.payload.assign(p, p + n);
    out->push_back(std::move(d));
  }
};

struct XdpCapture {
  std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> packets;
  void packet(std::uint64_t ts, const std::uint8_t* p, std::size_t n) { packets.push_back({ts, {p, p + n}}); }
};

struct SynthCfg {
  std::uint64_t messages = 20'000;
  std::uint32_t symbols = 20;
  std::uint64_t seed = 5;
  tools::OmdcLineConfig lines;
  bool refresh = false;
  double refresh_drop = 0;
  double vlan = 0.3;
};

std::vector<Dg> synth(const SynthCfg& sc) {
  sim::GenConfig cfg;
  cfg.symbols = sc.symbols;
  cfg.messages = sc.messages;
  cfg.target_orders = 200;
  cfg.symbol_clear_prob = 0.0005;
  cfg.seed = sc.seed;
  XdpCapture xdp;
  {
    sim::PacketBuilder<XdpCapture> pb(xdp, cfg.max_msgs_per_packet, cfg.seed);
    sim::FlowGenerator<sim::PacketBuilder<XdpCapture>> gen(cfg, pb);
    gen.run();
  }
  std::vector<Dg> dgs;
  CaptureOut out{&dgs};
  tools::OmdcLines<CaptureOut> lines(out, sc.lines);
  tools::OmdcLineConfig rcfg = sc.lines;
  rcfg.first_line = 2;
  rcfg.drop_a = rcfg.drop_b = 0;
  rcfg.drop_both = sc.refresh_drop;
  rcfg.seed = sc.lines.seed + 77;
  tools::OmdcLines<CaptureOut> refresh(out, rcfg);
  tools::XdpToOmdc<tools::OmdcLines<CaptureOut>> tr(lines);
  if (sc.refresh) {
    tools::OmdcRefreshConfig r;
    r.every = 3'000;
    r.msgs_per_batch = 30;
    tr.enable_refresh(refresh, r);
  }
  for (const auto& [ts, b] : xdp.packets) tr.packet(ts, b.data(), b.size());
  tr.finish();
  std::stable_sort(dgs.begin(), dgs.end(), [](const Dg& a, const Dg& b) { return a.ts < b.ts; });
  sim::Rng rng(sc.seed * 31 + 1);
  for (auto& d : dgs) d.vlan = rng.chance(sc.vlan);
  return dgs;
}

// ---------------------------------------------------------------- hand-built packets

struct Pkt {
  std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(kPacketHeaderSize);
  std::uint8_t n = 0;
  template <class M>
  Pkt& add(const M& m) {
    std::uint8_t tmp[kSecurityDefinitionSize];
    const std::size_t len = encode(tmp, m);
    bytes.insert(bytes.end(), tmp, tmp + len);
    ++n;
    return *this;
  }
  Pkt& raw(std::uint16_t type, std::uint16_t size, std::uint8_t fill = 0xAB) {
    std::vector<std::uint8_t> m(size, fill);
    store_le<std::uint16_t>(m.data(), size);
    store_le<std::uint16_t>(m.data() + 2, type);
    bytes.insert(bytes.end(), m.begin(), m.end());
    ++n;
    return *this;
  }
  std::vector<std::uint8_t> finish(std::uint32_t seq) {
    encode_packet_header(bytes.data(), {static_cast<std::uint16_t>(bytes.size()), n, seq, 1'700'000'000'000'000'000ull});
    return bytes;
  }
};

std::vector<std::uint8_t> adds(std::uint32_t seq, std::uint32_t count) {
  Pkt p;
  for (std::uint32_t i = 0; i < count; ++i)
    p.add(AddOrder{700 + i, seq + i, static_cast<std::int32_t>(10000 + i * 10), 100 + i, static_cast<std::uint16_t>(i & 1), '2', 0});
  return p.finish(seq);
}

std::vector<std::uint8_t> heartbeat(std::uint32_t seq) {
  std::vector<std::uint8_t> b(kPacketHeaderSize);
  encode_packet_header(b.data(), {static_cast<std::uint16_t>(kPacketHeaderSize), 0, seq, 0});
  return b;
}

std::vector<std::uint8_t> reset_pkt(std::uint32_t seq, std::uint32_t extra = 0) {
  Pkt p;
  p.add(SequenceReset{1});
  for (std::uint32_t i = 0; i < extra; ++i) p.add(AddOrder{5, 1000 + i, 5000, 10, 0, '2', 0});
  return p.finish(seq);
}

struct Script {
  std::vector<Dg> dgs;
  std::uint64_t t = 1'000'000;
  Script& at(std::uint64_t dt) { t += dt; return *this; }
  Script& send(std::uint8_t line, std::vector<std::uint8_t> payload, std::uint32_t ch = 0) {
    Dg d;
    d.ts = t;
    d.ch = ch;
    d.line = line;
    d.payload = std::move(payload);
    d.vlan = (dgs.size() % 3) == 1;
    dgs.push_back(std::move(d));
    t += 1'000;
    return *this;
  }
};

void directed() {
  RunCfg rc;
  rc.hold_ns = 50'000;

  {  // Sequence Reset: both numbering conventions, the other line's copy, a second reset
    Script s;
    s.send(0, reset_pkt(1)).send(1, reset_pkt(1));              // B copy deduplicated
    s.send(0, adds(2, 3)).send(1, adds(2, 3));                   // data numbered NewSeqNo + 1
    s.send(0, adds(5, 2));
    s.at(2'000'000'000).send(1, reset_pkt(1, 2));                // reset with more messages: next = SN + MC
    s.send(0, reset_pkt(1, 2));                                  // its A copy within the window
    s.send(0, adds(4, 2)).send(1, adds(3, 3));                   // partial overlap after the reset
    s.at(2'000'000'000).send(0, reset_pkt(1)).send(0, adds(1, 2));  // numbered from NewSeqNo
    run_serial("reset numbering / dedup", s.dgs, rc);
  }
  {  // Heartbeats: tail gap found by a heartbeat, ignored heartbeats, time advance without packets
    Script s;
    s.send(0, reset_pkt(1)).send(0, adds(2, 4));                 // next = 6
    s.send(0, heartbeat(5)).send(1, heartbeat(5));               // nothing missing
    s.send(0, heartbeat(9)).send(1, heartbeat(9));               // 6..9 missing: placeholder 10 (once)
    s.at(100'000).send(0, adds(20, 2));                          // hole expired -> gap 6..9 (heartbeat), 20 held
    RunCfg r2 = rc;
    r2.advance_to = s.t + 10'000'000;                            // expire 10..19 without a packet
    r2.flush = false;
    run_serial("heartbeat gaps + time advance", s.dgs, r2);
  }
  {  // Hold, fill from the other line, held-copy upgrade, placeholder replaced by data
    Script s;
    s.send(0, reset_pkt(1)).send(0, adds(2, 3));                 // next = 5
    s.send(0, adds(8, 2));                                       // held (8..9)
    s.send(1, adds(8, 4));                                       // B covers more: replaces (8..11)
    s.send(0, adds(8, 1));                                       // fewer: ignored
    s.send(0, heartbeat(13));                                    // placeholder 14
    s.send(1, adds(14, 2));                                      // data at the placeholder's key replaces it
    s.send(1, adds(4, 4));                                       // fills 5..7 (partial skip 1) -> drains 8..15
    s.send(0, adds(12, 2));                                      // already delivered: duplicate
    run_serial("hold / fill / upgrade", s.dgs, rc);
  }
  {  // Overflow: more held packets than MAXH
    Script s;
    s.send(0, reset_pkt(1)).send(0, adds(2, 2));
    for (std::uint32_t k = 0; k < 10; ++k) s.send(0, adds(10 + 4 * k, 2));  // holes between each
    s.send(1, adds(4, 6));
    run_serial("hold overflow", s.dgs, rc);
  }
  {  // Late join, message types, short messages, bad side, long messages
    Script s;
    SecurityDefinition sd{};
    sd.security_code = 5;
    sd.lot_size = 500;
    Pkt p;
    p.add(sd)                                                    // 544 bytes: type + size only
     .add(SecurityStatus{5, 2})
     .add(AddOrder{5, 77, 12340, 500, 1, '2', 0})
     .add(AddOrder{5, 78, 12350, 500, 7, '1', 3})               // bad side, market type, position 3
     .add(ModifyOrder{5, 77, 400, 1, 0})
     .add(DeleteOrder{5, 78, 7})
     .add(AddOddLotOrder{5, 90, 12300, 20, 4321, 0})
     .add(DeleteOddLotOrder{5, 90, 4321, 0})
     .add(Trade{5, 1234, 12340, 100, -1, 1'700'000'000'123'000'000ull})
     .add(TradeCancel{5, 1234})
     .add(DisasterRecoverySignal{2})
     .add(RefreshComplete{99})
     .raw(999, 12)                                               // unknown type
     .raw(kAddOrder, 20);                                        // shorter than an Add Order: counted, not emitted
    s.send(1, p.finish(100));                                    // first packet: late join
    s.send(0, adds(114, 2));
    run_serial("late join + message types", s.dgs, rc);
  }
  {  // Odd lengths: messages of 5..7 bytes put every later message off word
     // alignment; datagrams of every length mod 4, ending at the frame's end
     // (no padding) or padded; bytes after PktSize; with and without VLAN.
    Script s;
    s.send(0, reset_pkt(1));
    std::uint32_t seq = 2;
    for (int pad = 0; pad < 4; ++pad)
      for (int odd = 0; odd < 4; ++odd) {
        Pkt p;
        p.raw(999, static_cast<std::uint16_t>(4 + odd));
        if (pad != 3) p.add(AddOrder{9, seq + 1, 12345, 100, 0, '2', 0});
        auto b = p.finish(seq);
        for (int k = 0; k < pad; ++k) b.push_back(0xEE);  // trailing bytes, not part of the packet
        s.send(static_cast<std::uint8_t>(odd & 1), b);
        s.dgs.back().vlan = (pad + odd) & 1;
        seq += pad != 3 ? 2 : 1;
      }
    for (int k = 0; k < 8; ++k) {  // short datagrams: padded minimum-size frames, or just above
      auto hb = heartbeat(seq - 1);
      hb.resize(hb.size() + static_cast<std::size_t>(k >> 1), 0xEE);
      s.send(0, hb);
      s.dgs.back().vlan = k & 1;
    }
    s.send(1, adds(seq, 1));
    run_serial("odd lengths + trailing bytes", s.dgs, rc);
  }
  {  // Two channels interleaved, holes on both, end of input
    Script s;
    s.send(0, reset_pkt(1), 0).send(0, reset_pkt(1), 1);
    s.send(0, adds(2, 3), 0).send(0, adds(5, 2), 1);             // ch1 holds (next 2)
    s.send(1, adds(9, 2), 0).send(1, adds(2, 2), 1);             // ch0 holds; ch1 fills 2..3, 5..6 replayed
    s.send(0, adds(11, 1), 0);
    run_serial("two channels + end of input", s.dgs, rc);
  }
  {  // Malformed headers (dropped by both) and frames the parser must drop
    Script s;
    s.send(0, reset_pkt(1)).send(0, adds(2, 2));
    auto bad = adds(4, 2);
    store_le<std::uint16_t>(bad.data(), static_cast<std::uint16_t>(bad.size() + 4));  // PktSize > datagram
    s.send(0, bad);
    s.send(0, std::vector<std::uint8_t>(10, 0));                 // shorter than a packet header
    auto zero = adds(4, 1);
    store_le<std::uint16_t>(zero.data(), 12);                    // PktSize < 16
    s.send(0, zero);
    for (int kind = 1; kind <= 4; ++kind) {
      Dg d;
      d.ts = s.t;
      d.line = 1;
      d.payload = adds(4, 2);
      d.noise = kind;
      s.dgs.push_back(d);
    }
    s.send(1, adds(4, 2));
    run_serial("malformed headers + filtering", s.dgs, rc);
  }

  // ---- RTL-only behaviour (the model never sees these): expected events checked directly
  {  // A message crossing PktSize: delivered up to it, then MALFORMED for the rest
    Script s;
    s.send(0, reset_pkt(1));
    auto p = adds(2, 4);  // 4 x 32 bytes after the header
    store_le<std::uint16_t>(p.data() + 16 + 64, 200);  // third message claims 200 bytes
    s.send(0, p);
    Rtl rtl(rc.hold_ns, rc.dedup_ns, 1);
    for (const Dg& d : s.dgs) {
      rtl.queue(d.line, make_frame(d), d.ts, false);
      rtl.run_until_idle();
    }
    // reset, add 2, add 3, MALFORMED 4..5
    TB_CHECK(rtl.ev.size() == 4);
    if (rtl.ev.size() == 4) {
      TB_CHECK(rtl.ev[1].op == kOpAdd && rtl.ev[1].seq == 2);
      TB_CHECK(rtl.ev[2].op == kOpAdd && rtl.ev[2].seq == 3);
      TB_CHECK(rtl.ev[3].op == kOpMalformed && rtl.ev[3].seq == 4 && rtl.ev[3].sec == 5);
    }
    TB_CHECK(rtl.t->cnt_malformed_stream == 1);
    // Truncated frame (MAC error at the end of a short frame): the packet ends early
    Dg d;
    d.ts = s.t + 1000;
    d.payload = adds(6, 3);
    d.truncate = 42 + 16 + 40;  // header + first message + part of the second
    d.frame_err = true;
    rtl.queue(0, make_frame(d), d.ts, true);
    rtl.run_until_idle();
    TB_CHECK(rtl.ev.size() == 6);
    if (rtl.ev.size() == 6) {
      TB_CHECK(rtl.ev[4].op == kOpAdd && rtl.ev[4].seq == 6);
      TB_CHECK(rtl.ev[5].op == kOpMalformed && rtl.ev[5].seq == 7 && rtl.ev[5].sec == 8);
    }
    TB_CHECK(rtl.t->cnt_frame_errors == 1);
    std::printf("  %-34s cut-through structure errors reported as MALFORMED: %s\n", "malformed in-stream (RTL only)",
                rtl.ev.size() == 6 ? "ok" : "WRONG");
  }
}

}  // namespace

int main(int argc, char** argv) {
  Verilated::commandArgs(argc, argv);
  const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
  std::puts("directed:");
  directed();

  std::puts("latency, idle system (322 MHz cycles from a frame's last beat to its last event):");
  for (std::uint32_t n : {1u, 4u, 16u, 40u}) {
    Script s;
    s.send(0, reset_pkt(1)).send(0, adds(2, n));
    Rtl rtl(50'000, 1'000'000'000, 1);
    rtl.queue(0, make_frame(s.dgs[0]), s.dgs[0].ts, false);
    rtl.run_until_idle();
    const auto f = make_frame(s.dgs[1]);
    const std::size_t e0 = rtl.ev.size();
    rtl.queue(0, f, s.dgs[1].ts, false);
    while (rtl.busy()) rtl.tick();
    const std::uint64_t last_beat = rtl.cycles;  // cut-through: earlier messages are already out
    rtl.run_until_idle();
    TB_CHECK(rtl.ev.size() == e0 + n);
    if (rtl.ev.size() == e0) continue;
    std::printf("  %2u Add Orders, %4zu-byte frame: %llu cycles\n", n, f.size(),
                static_cast<unsigned long long>(rtl.ev_cycle.back() - last_beat));
  }

  std::puts("synthetic sessions (serial, exact):");
  {
    SynthCfg sc;
    sc.messages = quick ? 8'000 : 30'000;
    run_serial("line A only", synth(sc), RunCfg{});
    sc.lines.line_b = true;
    sc.lines.drop_a = 0.05;
    sc.lines.seed = 21;
    run_serial("A drops 5%, B fills", synth(sc), RunCfg{});
    sc.lines.drop_a = 0;
    sc.lines.drop_b = 0.05;
    run_serial("B drops 5%", synth(sc), RunCfg{});
    sc.lines.drop_a = 0.03;
    sc.lines.drop_b = 0.03;
    sc.lines.drop_both = 0.003;
    run_serial("both lines lossy (real gaps)", synth(sc), RunCfg{});
    sc.refresh = true;
    sc.refresh_drop = 0.003;
    run_serial("+ refresh channel (2 channels)", synth(sc), RunCfg{});
  }

  std::puts("random two-line framings (serial, exact):");
  for (int round = 0; round < (quick ? 4 : 16); ++round) {
    SynthCfg sc;
    sc.messages = 3'000;
    sc.symbols = 8;
    sc.seed = 100 + round;
    sc.lines.line_b = true;
    sc.lines.skew_ns = 500 + 3'000 * (round % 4);
    sc.lines.drop_a = 0.02 * (round % 3);
    sc.lines.drop_b = 0.02 * ((round + 1) % 3);
    sc.lines.drop_both = round % 2 ? 0.01 : 0;
    sc.lines.seed = 1000 + round;
    RunCfg rc;
    rc.hold_ns = round % 4 == 3 ? 1'000 : 50'000;  // short hold: holes expire before B arrives
    char name[64];
    std::snprintf(name, sizeof(name), "round %d", round);
    run_serial(name, synth(sc), rc);
  }

  std::puts("concurrent ports (line rate, messages only):");
  {
    SynthCfg sc;
    sc.messages = quick ? 8'000 : 30'000;
    sc.lines.line_b = true;
    sc.lines.skew_ns = 300;
    sc.lines.drop_a = 0.04;
    sc.lines.drop_b = 0.04;
    sc.lines.seed = 77;
    // The real feed: both lines carry the same packets. Bursts at full line
    // rate on both ports must be absorbed (duplicates cost a header read).
    sc.lines.b_same_framing = true;
    run_concurrent("same framing, line rate", synth(sc), RunCfg{}, true);
    for (int round = 0; round < 3; ++round) {
      SynthCfg rs = sc;
      rs.messages = quick ? 3'000 : 10'000;
      rs.seed = 300 + round;
      rs.lines.seed = 3000 + round;
      rs.lines.skew_ns = std::array<std::uint64_t, 3>{0, 1'000, 20'000}[round];
      rs.lines.drop_a = 0.02 * (round + 1);
      rs.lines.drop_b = 0.03;
      rs.lines.drop_both = 0.002 * round;
      char name[64];
      std::snprintf(name, sizeof(name), "same framing, skew %llu ns", static_cast<unsigned long long>(rs.lines.skew_ns));
      run_concurrent(name, synth(rs), RunCfg{}, true);
    }
    // Line B re-framed: most B packets overlap partially and must be walked
    // word by word, so the arbiter has up to twice the line rate of work. In
    // overload frames are refused whole; nothing may hang, be duplicated or be
    // reordered, and every loss must be reported as a gap.
    sc.lines.b_same_framing = false;
    auto dgs = synth(sc);
    run_concurrent("B re-framed, line rate", dgs, RunCfg{}, true);
    // Overload: line A loses 15%, line B is 20 us late, so many packets are
    // held (stored, then replayed: their words cost twice), at 8x density.
    sc.lines.drop_a = 0.15;
    sc.lines.skew_ns = 20'000;
    dgs = synth(sc);
    for (Dg& d : dgs) d.ts = dgs.front().ts + (d.ts - dgs.front().ts) / 8;
    run_concurrent("overload: holds, 8x denser", dgs, RunCfg{}, false);
  }

  if (g_failures) {
    std::fprintf(stderr, "tb_omdc_frontend: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("tb_omdc_frontend: all checks passed");
  return 0;
}
