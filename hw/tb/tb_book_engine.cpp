// tb_book_engine: the book engine RTL (hw/rtl/book_engine.sv, via Verilator)
// against its specification, hwmodel::BookEngine
// (include/obl/hwmodel/book_engine.hpp): the same configuration and event
// stream go into both, and the snapshot streams (every field, in order) and
// all counters must be identical.
//
// Event streams:
//   directed   every rule of the spec once (levels in and out of the top N,
//              refill, Modify, side mismatch, market and odd-lot orders,
//              unsubscribed / out-of-range codes, bad prices, tick range,
//              unknown and duplicate orders, Sequence Reset, DR 1 / 2, gaps,
//              malformed packets, ignored ops)
//   synthetic  OMD-C sessions from the repo's flow generator through
//              omdc::Arbiter + hwmodel::OmdcEventSink (one line; two lines
//              with losses on A), depth 1 / 3 / 5 / 10
//   random     dense random order traffic on a few securities with the
//              multi-band Part A spread table and a wide uniform table:
//              prices across band edges and far apart (bitmap search over
//              many words), small order tables (cuckoo kicks, stash, stash
//              drain, table full), bad / out-of-range prices, unknown and
//              duplicate orders, side mismatches, clears and stale marks
//
//   tb_book_engine [--quick]

#include <verilated.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "../../tools/omdc_synth.hpp"
#include "Vbook_engine.h"
#include "obl/hwmodel/book_engine.hpp"
#include "obl/hwmodel/omdc_events.hpp"
#include "obl/omdc/decoder.hpp"
#include "obl/sim/generator.hpp"

using namespace obl;
using hwmodel::BookEngine;
using hwmodel::Event;
using hwmodel::Op;
using hwmodel::Snapshot;

namespace {

// RTL parameters (CMakeLists.txt passes the defaults)
constexpr std::uint32_t kSlots = 32;     // 2^SLOT_W
constexpr int kTickBits = 15;            // TB
constexpr int kDmax = 10;                // DMAX
constexpr std::uint32_t kStash = 16;     // NSTASH

int g_failures = 0;

#define TB_CHECK(cond)                                                              \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      ++g_failures;                                                                 \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                               \
  } while (0)

// ---------------------------------------------------------------- configuration shared by RTL and model

struct SecCfg {
  std::uint32_t slot, sec;
  int table;
  std::uint32_t ch;
};

struct EngineCfg {
  int depth = 5;
  int bucket_bits = 12;
  std::map<int, hwmodel::HwSpread> tables;
  std::vector<SecCfg> secs;
};

hwmodel::Config model_cfg(const EngineCfg& c) {
  hwmodel::Config m;
  m.depth = c.depth;
  m.slots = kSlots;
  m.tick_bits = kTickBits;
  m.bucket_bits = c.bucket_bits;
  m.stash = kStash;
  return m;
}

// ---------------------------------------------------------------- RTL driver

template <std::size_t N>
std::uint64_t field(const VlWide<N>& w, int lsb, int width) {  // up to 64 bits from a wide port
  std::uint64_t v = 0;
  for (int i = 0; i < width; ++i) {
    const int b = lsb + i;
    if ((w[static_cast<std::size_t>(b / 32)] >> (b % 32)) & 1u) v |= std::uint64_t{1} << i;
  }
  return v;
}

struct Rtl {
  std::unique_ptr<VerilatedContext> ctx;
  std::unique_ptr<Vbook_engine> t;
  std::vector<Snapshot> out;
  std::uint64_t cycles = 0;
  bool stuck = false;

  Rtl() : ctx(std::make_unique<VerilatedContext>()), t(std::make_unique<Vbook_engine>(ctx.get())) {}

  void tick() {
    t->clk = 0;
    t->eval();
    t->clk = 1;
    t->eval();
    ++cycles;
    if (t->snap_valid) out.push_back(snapshot());
  }

  Snapshot snapshot() const {
    Snapshot s;
    s.slot = t->snap_slot;
    s.odd = t->snap_odd;
    s.sec = t->snap_sec;
    s.ch = t->snap_ch;
    s.seq = t->snap_seq;
    s.op = static_cast<Op>(t->snap_op);
    s.stale = t->snap_stale;
    s.ts = t->snap_ts;
    s.nb = t->snap_nb;
    s.na = t->snap_na;
    for (int i = 0; i < kDmax; ++i) {
      const auto k = static_cast<std::size_t>(i);
      s.bid[k].price = static_cast<std::int32_t>(t->snap_bid_price[k]);
      s.bid[k].qty = field(t->snap_bid_qty, 44 * i, 44);
      s.bid[k].count = static_cast<std::uint32_t>(field(t->snap_bid_cnt, 20 * i, 20));
      s.ask[k].price = static_cast<std::int32_t>(t->snap_ask_price[k]);
      s.ask[k].qty = field(t->snap_ask_qty, 44 * i, 44);
      s.ask[k].count = static_cast<std::uint32_t>(field(t->snap_ask_cnt, 20 * i, 20));
    }
    return s;
  }

  void wait_idle(std::uint64_t limit = 400'000) {
    std::uint64_t n = 0;
    while (!t->idle && !stuck) {
      tick();
      if (++n > limit) stuck = true;
    }
    tick();  // stash high-water mark settles one cycle later
  }

  void reset(const EngineCfg& c) {
    t->rst = 1;
    t->in_valid = 0;
    t->cfg_sec_we = t->cfg_slot_we = t->cfg_band_we = 0;
    t->cfg_depth = static_cast<std::uint8_t>(c.depth);
    t->cfg_bucket_bits = static_cast<std::uint8_t>(c.bucket_bits);
    tick();
    tick();
    t->rst = 0;
    wait_idle();
    for (const auto& [idx, h] : c.tables)
      for (int b = 0; b < hwmodel::kMaxBands; ++b) {
        const auto& d = h.band[static_cast<std::size_t>(b)];
        t->cfg_band_we = 1;
        t->cfg_band_tab = static_cast<std::uint8_t>(idx);
        t->cfg_band_idx = static_cast<std::uint8_t>(b);
        t->cfg_band_valid = b < h.nbands;
        t->cfg_band_lo = static_cast<std::uint32_t>(b == 0 ? h.min : d.lo);
        t->cfg_band_upper = static_cast<std::uint32_t>(d.upper);
        t->cfg_band_step = static_cast<std::uint32_t>(d.step);
        t->cfg_band_base = d.base;
        t->cfg_band_recip = d.recip;
        tick();
      }
    t->cfg_band_we = 0;
    for (const auto& s : c.secs) {
      t->cfg_sec_we = 1;
      t->cfg_sec_addr = s.sec;
      t->cfg_sec_valid = 1;
      t->cfg_sec_slot = static_cast<std::uint8_t>(s.slot);
      t->cfg_slot_we = 1;
      t->cfg_slot_idx = static_cast<std::uint8_t>(s.slot);
      t->cfg_slot_valid = 1;
      t->cfg_slot_sec = s.sec;
      t->cfg_slot_tab = static_cast<std::uint8_t>(s.table);
      t->cfg_slot_ch = static_cast<std::uint8_t>(s.ch);
      tick();
    }
    t->cfg_sec_we = t->cfg_slot_we = 0;
    tick();
    cycles = 0;
  }

  // Offers the event until the engine takes it (in_ready at a rising edge).
  void push(const Event& e) {
    t->in_op = static_cast<std::uint8_t>(e.op);
    t->in_ch = static_cast<std::uint8_t>(e.ch);
    t->in_seq = e.seq;
    t->in_sec = e.sec;
    t->in_id = e.id;
    t->in_price = static_cast<std::uint32_t>(e.price);
    t->in_qty = e.qty;
    t->in_side = e.side;
    t->in_aux = e.aux;
    t->in_ts = e.ts;
    t->in_valid = 1;
    std::uint64_t n = 0;
    for (;;) {
      t->clk = 0;
      t->eval();
      const bool take = t->in_ready;
      tick();
      if (take) break;
      if (++n > 400'000) {
        stuck = true;
        break;
      }
    }
    t->in_valid = 0;
  }

  hwmodel::Counters counters() const {
    hwmodel::Counters c;
    c.unsubscribed = t->cnt_unsubscribed;
    c.adds = t->cnt_adds;
    c.modifies = t->cnt_modifies;
    c.deletes = t->cnt_deletes;
    c.unknown_order = t->cnt_unknown_order;
    c.duplicate_add = t->cnt_duplicate_add;
    c.side_mismatch = t->cnt_side_mismatch;
    c.bad_price = t->cnt_bad_price;
    c.market_orders = t->cnt_market_orders;
    c.table_full = t->cnt_table_full;
    c.book_clears = t->cnt_book_clears;
    c.snapshots = t->cnt_snapshots;
    c.stash_used = t->cnt_stash_used;
    c.stash_high = t->cnt_stash_high;
    c.kicks = t->cnt_kicks;
    return c;
  }
};

// ---------------------------------------------------------------- comparison

std::string str(const Snapshot& s) {
  std::string r;
  char b[160];
  std::snprintf(b, sizeof(b), "slot=%u odd=%d sec=%u ch=%u seq=%u op=%u stale=%d ts=%llu nb=%u na=%u", s.slot, s.odd,
                s.sec, s.ch, s.seq, static_cast<unsigned>(s.op), s.stale, static_cast<unsigned long long>(s.ts), s.nb,
                s.na);
  r = b;
  for (int side = 0; side < 2; ++side) {
    r += side ? " | ask" : " | bid";
    for (int i = 0; i < kDmax; ++i) {
      const auto& l = (side ? s.ask : s.bid)[static_cast<std::size_t>(i)];
      if (l.price == 0 && l.qty == 0 && l.count == 0) continue;
      std::snprintf(b, sizeof(b), " %d:%llu/%u", l.price, static_cast<unsigned long long>(l.qty), l.count);
      r += b;
    }
  }
  return r;
}

std::string str(const hwmodel::Counters& c) {
  char b[512];
  std::snprintf(b, sizeof(b),
                "unsub=%llu adds=%llu mod=%llu del=%llu unknown=%llu dup=%llu side=%llu badpx=%llu market=%llu "
                "full=%llu clears=%llu snaps=%llu stash=%llu/%llu kicks=%llu",
                (unsigned long long)c.unsubscribed, (unsigned long long)c.adds, (unsigned long long)c.modifies,
                (unsigned long long)c.deletes, (unsigned long long)c.unknown_order,
                (unsigned long long)c.duplicate_add, (unsigned long long)c.side_mismatch,
                (unsigned long long)c.bad_price, (unsigned long long)c.market_orders, (unsigned long long)c.table_full,
                (unsigned long long)c.book_clears, (unsigned long long)c.snapshots, (unsigned long long)c.stash_used,
                (unsigned long long)c.stash_high, (unsigned long long)c.kicks);
  return b;
}

hwmodel::Counters low32(hwmodel::Counters c) {  // the RTL's counters are 32 bits
  for (auto* p : {&c.unsubscribed, &c.adds, &c.modifies, &c.deletes, &c.unknown_order, &c.duplicate_add,
                  &c.side_mismatch, &c.bad_price, &c.market_orders, &c.table_full, &c.book_clears, &c.snapshots,
                  &c.stash_used, &c.stash_high, &c.kicks})
    *p &= 0xFFFFFFFFu;
  return c;
}

struct RunStats {
  std::size_t events = 0, snapshots = 0;
  hwmodel::Counters c;
  double cycles_per_event = 0;
};

// Runs `events` through both and compares. Returns the model's counters.
RunStats run(const char* name, const EngineCfg& cfg, const std::vector<Event>& events) {
  BookEngine model(model_cfg(cfg));
  for (const auto& [idx, h] : cfg.tables) model.set_spread_table(idx, h);
  for (const auto& s : cfg.secs) model.set_security(s.slot, s.sec, s.table, s.ch);
  std::vector<Snapshot> want;
  for (const auto& e : events) model.on_event(e, [&](const Snapshot& s) { want.push_back(s); });

  Rtl rtl;
  rtl.reset(cfg);
  for (const auto& e : events) {
    rtl.push(e);
    if (rtl.stuck) break;
  }
  rtl.wait_idle();
  const std::uint64_t busy = rtl.t->cnt_busy_cycles;

  bool ok = !rtl.stuck;
  if (rtl.stuck) std::fprintf(stderr, "%s: RTL stuck\n", name);
  if (want.size() != rtl.out.size()) {
    std::fprintf(stderr, "%s: %zu snapshots expected, RTL emitted %zu\n", name, want.size(), rtl.out.size());
    ok = false;
  }
  std::size_t diff = 0;
  for (std::size_t i = 0; i < std::min(want.size(), rtl.out.size()); ++i)
    if (!(want[i] == rtl.out[i])) {
      if (diff < 3)
        std::fprintf(stderr, "%s: snapshot %zu differs\n  want %s\n  got  %s\n", name, i, str(want[i]).c_str(),
                     str(rtl.out[i]).c_str());
      ++diff;
    }
  if (diff) ok = false;
  const hwmodel::Counters mc = low32(model.counters());
  const hwmodel::Counters rc = rtl.counters();
  if (!(mc == rc)) {
    std::fprintf(stderr, "%s: counters differ\n  want %s\n  got  %s\n", name, str(mc).c_str(), str(rc).c_str());
    ok = false;
  }
  if (!ok) ++g_failures;
  RunStats st;
  st.events = events.size();
  st.snapshots = want.size();
  st.c = model.counters();
  st.cycles_per_event = events.empty() ? 0 : static_cast<double>(busy) / static_cast<double>(events.size());
  std::printf("  %-34s %s: %7zu events, %6zu snapshots, %.2f busy cycles/event\n", name, ok ? "ok  " : "FAIL",
              st.events, st.snapshots, st.cycles_per_event);
  return st;
}

// ---------------------------------------------------------------- spread tables

const omdc::SpreadTable kUniformCent(10, {{10 + 10 * 32'767, 10}});        // 32768 ticks: all of TB = 15
const omdc::SpreadTable kWideCent(10, {{10 + 10 * 40'000, 10}});           // ticks >= 2^15 exist: bad price

// ---------------------------------------------------------------- directed

Event ev(Op op, std::uint32_t ch, std::uint32_t sec, std::uint64_t id, std::int32_t price, std::uint32_t qty,
         std::uint16_t side) {
  Event e;
  e.op = op;
  e.ch = ch;
  e.sec = sec;
  e.id = id;
  e.price = price;
  e.qty = qty;
  e.side = side;
  return e;
}

void directed() {
  EngineCfg cfg;
  cfg.depth = 3;
  cfg.bucket_bits = 12;
  cfg.tables[1] = hwmodel::HwSpread::from(omdc::part_a_pre_2025());
  cfg.tables[2] = hwmodel::HwSpread::from(kWideCent);
  cfg.secs = {{1, 5, 1, 0}, {2, 7, 1, 1}, {3, 9, 2, 0}, {31, 131'071, 1, 2}};
  std::vector<Event> v;
  const auto add = [&](Event e) { v.push_back(e); };
  // levels in and out of the top 3, refill from deeper levels
  add(ev(Op::Add, 0, 5, 1, 9990, 100, 0));
  add(ev(Op::Add, 0, 5, 2, 9990, 50, 2));       // side raw 2 = bid
  add(ev(Op::Add, 0, 5, 3, 9980, 10, 0));
  add(ev(Op::Add, 0, 5, 4, 9970, 10, 0));
  add(ev(Op::Add, 0, 5, 5, 9960, 10, 0));       // fourth level: invisible
  add(ev(Op::Add, 0, 5, 50, 9000, 10, 0));      // far below: another L0 word
  add(ev(Op::Modify, 0, 5, 5, 0, 30, 0));
  add(ev(Op::Add, 0, 5, 6, 10'000, 5, 1));      // ask
  add(ev(Op::Add, 0, 5, 7, 10'020, 5, 1));
  add(ev(Op::Add, 0, 5, 8, 10'010, 6, 1));      // between: inserted in the middle
  add(ev(Op::Add, 0, 5, 9, 9'995, 6, 1));       // off grid below 10.000 (step 10): bad price
  add(ev(Op::Add, 0, 5, 10, 10'040, 7, 1));     // fourth ask level
  add(ev(Op::Add, 0, 5, 11, 99'500, 7, 1));     // far above (other band)
  add(ev(Op::Delete, 0, 5, 3, 0, 0, 0));        // 9.960 comes into view
  add(ev(Op::Delete, 0, 5, 1, 0, 0, 0));
  add(ev(Op::Delete, 0, 5, 2, 0, 0, 0));        // 9.990 gone
  add(ev(Op::Delete, 0, 5, 4, 0, 0, 0));        // 9.000 comes from the far word
  add(ev(Op::Delete, 0, 5, 6, 0, 0, 1));
  add(ev(Op::Delete, 0, 5, 8, 0, 0, 1));
  add(ev(Op::Delete, 0, 5, 7, 0, 0, 1));        // 10.040, 99.500 in view
  add(ev(Op::Modify, 0, 5, 50, 0, 70, 1));      // side mismatch, stored side used
  add(ev(Op::Modify, 0, 5, 5, 0, 0, 0));        // to zero: removed
  add(ev(Op::Modify, 0, 5, 77, 0, 1, 0));       // unknown: stale
  add(ev(Op::Add, 0, 5, 50, 9000, 1, 0));       // duplicate
  add(ev(Op::Add, 0, 5, 60, 0, 1000, 0));       // market order
  add(ev(Op::Modify, 0, 5, 60, 0, 500, 0));
  add(ev(Op::Delete, 0, 5, 60, 0, 0, 0));
  add(ev(Op::AddOdd, 0, 5, 1, 9900, 7, 0));     // odd lot: own book, own key space
  add(ev(Op::AddOdd, 0, 5, 1, 9900, 7, 0));     // duplicate in the odd-lot book
  add(ev(Op::DeleteOdd, 0, 5, 1, 0, 0, 0));
  add(ev(Op::DeleteOdd, 0, 5, 1, 0, 0, 0));     // unknown
  add(ev(Op::Add, 0, 6, 1, 9990, 1, 0));        // unsubscribed
  add(ev(Op::Add, 0, 5 + (1u << 17), 1, 9990, 1, 0));  // code >= 2^17 aliasing a subscribed one
  add(ev(Op::Add, 0, 0, 1, 9990, 1, 0));        // code 0
  add(ev(Op::Add, 1, 7, 1, 10, 1, 0));          // minimum price
  add(ev(Op::Add, 1, 7, 2, 9'995'000, 1, 1));   // maximum price
  add(ev(Op::Add, 1, 7, 3, 9'995'001, 1, 1));   // above the table
  add(ev(Op::Add, 1, 7, 4, 9, 1, 0));           // below the table
  add(ev(Op::Add, 1, 7, 5, -10, 1, 0));         // negative
  add(ev(Op::Add, 1, 7, 6, 250, 1, 0));         // band edge 0.250
  add(ev(Op::Add, 1, 7, 7, 251, 1, 0));         // off grid
  add(ev(Op::Add, 0, 9, 1, 10 + 10 * 32'767, 1, 1));  // last tick of TB = 15
  add(ev(Op::Add, 0, 9, 2, 10 + 10 * 32'768, 1, 1));  // tick 2^15: bad price
  add(ev(Op::Add, 2, 131'071, 1, 500, 3, 0));
  add(ev(Op::Trade, 0, 5, 1, 9990, 1, 0));      // ignored ops
  add(ev(Op::Other, 0, 5, 1, 9990, 1, 0));
  add(ev(Op::RefreshEnd, 0, 0, 0, 0, 0, 0));
  Event g;
  g.op = Op::Gap;  // channel 0 stale
  g.ch = 0;
  add(g);
  add(ev(Op::Add, 0, 5, 70, 9000, 1, 0));       // stale book still updates
  g.op = Op::Malformed;
  g.ch = 1;
  add(g);
  Event r;
  r.op = Op::SeqReset;  // clear channel 0
  r.ch = 0;
  add(r);
  add(ev(Op::Delete, 0, 5, 50, 0, 0, 0));       // order gone with the clear
  add(ev(Op::Delete, 1, 7, 1, 0, 0, 0));        // channel 1 untouched
  add(ev(Op::Add, 0, 5, 50, 9000, 5, 0));       // same order again: not a duplicate
  Event d;
  d.op = Op::Dr;
  d.aux = 3;  // ignored status
  add(d);
  d.aux = 2;
  add(d);
  d.aux = 2;  // already stale: nothing
  add(d);
  d.aux = 1;
  add(d);
  add(ev(Op::Add, 0, 5, 50, 9000, 5, 0));
  Event rc;
  rc.op = Op::Recovery;  // channel 0: stale, then quiet
  rc.ch = 0;
  rc.aux = hwmodel::kRecBegin;
  add(rc);
  add(ev(Op::Add, 0, 5, 51, 9010, 5, 0));       // quiet: updated, not published
  add(ev(Op::Add, 1, 7, 8, 500, 2, 0));         // channel 1 still publishes
  rc.aux = hwmodel::kRecClear;                           // generation step: orders gone without a scrub
  add(rc);
  add(ev(Op::Add, 0, 5, 50, 9000, 6, 0));       // same id again: not a duplicate
  add(ev(Op::Delete, 0, 5, 51, 0, 0, 0));       // gone with the clear: unknown
  add(ev(Op::AddOdd, 0, 5, 2, 9900, 3, 0));
  add(rc);                                      // a second clear while quiet
  add(ev(Op::Add, 0, 5, 52, 9020, 4, 1));
  rc.aux = hwmodel::kRecLive;                            // publish every book of channel 0
  add(rc);
  add(rc);                                      // live again: published again
  rc.aux = 7;                                   // unknown recovery op: ignored
  add(rc);
  rc.aux = hwmodel::kRecClear;                           // clear while live: published
  add(rc);
  add(ev(Op::Add, 0, 5, 50, 9000, 5, 0));
  r.ch = 3;  // channel without books
  add(r);
  std::uint32_t seq = 1;
  for (auto& e : v) {
    e.seq = seq++;
    e.ts = 1000 + 7 * e.seq;
  }
  const RunStats st = run("directed", cfg, v);
  TB_CHECK(st.c.bad_price == 7 && st.c.unsubscribed == 3 && st.c.duplicate_add == 2 && st.c.unknown_order == 5 &&
           st.c.side_mismatch == 1 && st.c.market_orders == 1 && st.c.book_clears == 4 + 8 + 3 * 4);
}

// ---------------------------------------------------------------- synthetic sessions

struct CaptureOut {
  struct P {
    int line;
    std::uint64_t ts;
    std::vector<std::uint8_t> bytes;
  };
  std::vector<P> packets;
  void packet(int line, std::uint64_t ts, const std::uint8_t* p, std::size_t n) {
    packets.push_back({line, ts, std::vector<std::uint8_t>(p, p + n)});
  }
};

struct XdpCapture {
  std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> packets;
  void packet(std::uint64_t ts, const std::uint8_t* p, std::size_t n) { packets.push_back({ts, {p, p + n}}); }
};

struct SecDefs : omdc::NullVisitor {
  std::vector<std::uint32_t> secs;
  void on_security_definition(const omdc::MsgContext&, const omdc::SecurityDefinition& m) {
    secs.push_back(m.security_code);
  }
};

void synthetic(bool quick) {
  sim::GenConfig gc;
  gc.symbols = 40;
  gc.messages = quick ? 30'000 : 120'000;
  gc.target_orders = 400;
  gc.symbol_clear_prob = 0.0005;
  gc.seed = 11;
  XdpCapture xdp;
  {
    sim::PacketBuilder<XdpCapture> pb(xdp, gc.max_msgs_per_packet, gc.seed);
    sim::FlowGenerator<sim::PacketBuilder<XdpCapture>> gen(gc, pb);
    gen.run();
  }
  for (const int scenario : {0, 1}) {
    tools::OmdcLineConfig lc;
    lc.line_b = scenario == 1;
    lc.drop_a = scenario == 1 ? 0.03 : 0;
    lc.drop_both = scenario == 1 ? 0.002 : 0;  // a few real gaps
    lc.skew_ns = 2'000;
    CaptureOut cap;
    tools::OmdcLines<CaptureOut> lines(cap, lc);
    tools::XdpToOmdc<tools::OmdcLines<CaptureOut>> tr(lines);
    for (const auto& [ts, b] : xdp.packets) tr.packet(ts, b.data(), b.size());
    tr.finish();
    std::stable_sort(cap.packets.begin(), cap.packets.end(),
                     [](const CaptureOut::P& a, const CaptureOut::P& b) { return a.ts < b.ts; });
    omdc::ArbiterConfig acfg;
    acfg.hold_ns = 50'000;
    const auto feed = [&](auto& visitor) {
      omdc::Arbiter arb(acfg);
      for (const auto& p : cap.packets)
        arb.on_datagram(0, static_cast<std::uint8_t>(p.line), p.ts, p.bytes.data(), p.bytes.size(), visitor);
      arb.finish(visitor);
    };
    SecDefs defs;
    feed(defs);
    std::vector<Event> events;
    auto sink = [&](const Event& e) { events.push_back(e); };
    hwmodel::OmdcEventSink<decltype(sink)> es(sink);
    feed(es);

    for (const int depth : quick ? std::vector<int>{1, 5, 10} : std::vector<int>{1, 3, 5, 10}) {
      EngineCfg cfg;
      cfg.depth = depth;
      cfg.bucket_bits = 12;
      cfg.tables[0] = hwmodel::HwSpread::from(kUniformCent);  // synthetic prices: uniform HK$0.01 grid
      std::uint32_t slot = 0, k = 0;
      for (const auto sec : defs.secs)
        if (k++ % 2 == 0 && slot < kSlots) cfg.secs.push_back({slot++, sec, 0, 0});
      char name[64];
      std::snprintf(name, sizeof(name), "synthetic %s depth %d", scenario ? "A+B lossy" : "line A", depth);
      const RunStats st = run(name, cfg, events);
      TB_CHECK(st.c.adds > 1000 && st.c.unsubscribed > 0);
      if (scenario == 1) TB_CHECK(st.snapshots > 0);
    }
  }
}

// ---------------------------------------------------------------- random

struct RandomCfg {
  std::uint64_t seed = 1;
  std::size_t events = 50'000;
  int depth = 5;
  int bucket_bits = 4;       // 2 x 16 buckets x 4 ways + 16 stash = 144 orders
  std::size_t live_target = 120;
  int price_spread = 40;     // ticks around the mid
  double far_prob = 0.05;    // a price anywhere in the table
  double clear_prob = 0.0005;
};

std::vector<Event> random_events(const RandomCfg& rc, const EngineCfg& cfg, std::uint64_t& seed_out) {
  std::mt19937_64 rng(rc.seed);
  seed_out = rc.seed;
  const auto u = [&](std::uint64_t n) { return n ? rng() % n : 0; };
  const auto p = [&](double x) { return std::uniform_real_distribution<double>(0, 1)(rng) < x; };
  const omdc::SpreadTable part_a = omdc::part_a_pre_2025();
  struct Live {
    std::uint32_t sec;
    bool odd;
    std::uint64_t id;
    std::uint16_t side;
  };
  std::vector<Live> live;
  std::map<std::uint32_t, std::int32_t> mid;  // per security: mid tick
  std::map<std::uint32_t, const omdc::SpreadTable*> tab;
  for (const auto& s : cfg.secs) {
    const omdc::SpreadTable* t = s.table == 1 ? &part_a : &kWideCent;
    tab[s.sec] = t;
    mid[s.sec] = static_cast<std::int32_t>(u(static_cast<std::uint64_t>(std::min(t->ticks(), 1 << kTickBits))));
  }
  std::vector<Event> v;
  std::uint64_t next_id = 1;
  std::uint32_t seq = 1;
  for (std::size_t n = 0; n < rc.events; ++n) {
    Event e;
    e.seq = seq++;
    e.ts = 1'000'000 + 13 * n;
    const SecCfg& sc = cfg.secs[u(cfg.secs.size())];
    e.ch = sc.ch;
    const double r = std::uniform_real_distribution<double>(0, 1)(rng);
    const bool want_add = live.size() < rc.live_target ? r < 0.6 : r < 0.4;
    if (p(rc.clear_prob)) {
      const auto k = u(6);
      if (k >= 4) {  // recovery op on a channel: begin (stale + quiet), clear, live (force publish)
        e.op = Op::Recovery;
        e.ch = static_cast<std::uint32_t>(u(4));
        e.aux = static_cast<std::uint32_t>(1 + u(3));
      } else if (k == 0) {
        e.op = Op::SeqReset;
        e.ch = static_cast<std::uint32_t>(u(3));
      } else if (k == 1) {
        e.op = Op::Dr;
        e.aux = static_cast<std::uint32_t>(1 + u(3));
      } else {
        e.op = k == 2 ? Op::Gap : Op::Malformed;
        e.ch = static_cast<std::uint32_t>(u(3));
        e.sec = e.seq + 5;
      }
      if (e.op == Op::SeqReset || (e.op == Op::Dr && e.aux == 1) || (e.op == Op::Recovery && e.aux == hwmodel::kRecClear)) {  // orders of cleared books are gone
        std::set<std::uint32_t> gone;
        for (const auto& s : cfg.secs)
          if (e.op == Op::Dr || s.ch == e.ch) gone.insert(s.sec);
        std::erase_if(live, [&](const Live& l) { return gone.count(l.sec) != 0; });
      }
    } else if (want_add || live.empty()) {
      const bool odd = p(0.1);
      e.op = odd ? Op::AddOdd : Op::Add;
      e.sec = sc.sec;
      if (p(0.003)) e.sec = 1000 + static_cast<std::uint32_t>(u(5));  // unsubscribed
      if (p(0.002)) e.sec = sc.sec + (1u << 17);
      e.id = p(0.5) ? next_id++ : (rng() | 1);  // sequential and random 64-bit ids
      if (p(0.003) && !live.empty()) e.id = live[u(live.size())].id;  // likely duplicate
      e.side = static_cast<std::uint16_t>(p(0.5) ? 1 : (p(0.9) ? 0 : 2));
      e.qty = static_cast<std::uint32_t>(p(0.01) ? rng() : 1 + u(5000));
      const omdc::SpreadTable& t = *tab[sc.sec];
      const std::int32_t ticks = std::min(t.ticks(), (1 << kTickBits) + 50);
      std::int32_t ti;
      if (p(rc.far_prob)) {
        ti = static_cast<std::int32_t>(u(static_cast<std::uint64_t>(ticks)));
      } else {
        const std::int32_t m = mid[sc.sec];
        const std::int32_t off = 1 + static_cast<std::int32_t>(u(static_cast<std::uint64_t>(rc.price_spread)));
        ti = e.side == 1 ? m + off : m - off;
        if (p(0.01)) mid[sc.sec] = std::clamp(m + static_cast<std::int32_t>(u(5)) - 2, 0, ticks - 1);
      }
      ti = std::clamp(ti, 0, t.ticks() - 1);
      e.price = t.price_at(ti);
      if (p(0.005)) e.price = 0;                  // market
      else if (p(0.005)) e.price += 1;            // off grid (or on grid where the step is 1)
      else if (p(0.002)) e.price = t.max_price() + 10 * static_cast<std::int32_t>(1 + u(3));
      else if (p(0.002)) e.price = -static_cast<std::int32_t>(u(100));
      if (e.sec == sc.sec) live.push_back({e.sec, odd, e.id, e.side});
    } else {
      const std::size_t i = u(live.size());
      const Live l = live[i];
      e.sec = l.sec;
      e.id = l.id;
      e.side = l.side;
      if (p(0.01)) e.side = static_cast<std::uint16_t>(l.side == 1 ? 0 : 1);  // mismatch
      if (p(0.01)) e.id ^= 0x100000000ull;                                     // unknown
      bool removed = true;
      if (l.odd) {
        e.op = Op::DeleteOdd;
      } else if (p(0.4)) {
        e.op = Op::Modify;
        e.qty = p(0.1) ? 0 : static_cast<std::uint32_t>(1 + u(5000));
        removed = e.qty == 0;
      } else {
        e.op = Op::Delete;
      }
      if (p(0.002)) e.op = Op::Trade;
      if (removed && e.op != Op::Trade) {
        live[i] = live.back();
        live.pop_back();
      }
    }
    v.push_back(e);
  }
  return v;
}

void random_runs(bool quick) {
  struct Case {
    const char* name;
    RandomCfg rc;
  };
  std::vector<Case> cases;
  {
    RandomCfg rc;
    rc.seed = 101;
    cases.push_back({"random small table", rc});
  }
  {
    RandomCfg rc;
    rc.seed = 202;
    rc.bucket_bits = 3;      // 64 + 16: heavy kicks and table full
    rc.live_target = 90;
    rc.depth = 10;
    cases.push_back({"random overfull table depth 10", rc});
  }
  {
    RandomCfg rc;
    rc.seed = 303;
    rc.bucket_bits = 12;
    rc.live_target = 2000;
    rc.depth = 3;
    rc.price_spread = 400;   // levels spread over many bitmap words
    rc.far_prob = 0.2;
    cases.push_back({"random wide prices depth 3", rc});
  }
  {
    RandomCfg rc;
    rc.seed = 404;
    rc.bucket_bits = 5;
    rc.live_target = 230;
    rc.depth = 1;
    rc.price_spread = 6;     // few levels: tops empty and refill constantly
    rc.clear_prob = 0.002;
    cases.push_back({"random narrow depth 1", rc});
  }
  for (auto& c : cases) {
    if (quick) c.rc.events /= 2;
    EngineCfg cfg;
    cfg.depth = c.rc.depth;
    cfg.bucket_bits = c.rc.bucket_bits;
    cfg.tables[1] = hwmodel::HwSpread::from(omdc::part_a_pre_2025());
    cfg.tables[2] = hwmodel::HwSpread::from(kWideCent);
    std::uint32_t sec = 3;
    for (std::uint32_t s = 0; s < 6; ++s) {
      cfg.secs.push_back({s * 5 + 1, sec, s % 2 == 0 ? 1 : 2, s % 3});
      sec += 17'389;
    }
    std::uint64_t seed = 0;
    const auto events = random_events(c.rc, cfg, seed);
    const RunStats st = run(c.name, cfg, events);
    std::printf("      %s\n", str(st.c).c_str());
  }
}

}  // namespace

int main(int argc, char** argv) {
  Verilated::commandArgs(argc, argv);
  bool quick = false;
  for (int i = 1; i < argc; ++i)
    if (std::strcmp(argv[i], "--quick") == 0) quick = true;
  std::printf("tb_book_engine%s\n", quick ? " (quick)" : "");
  directed();
  random_runs(quick);
  synthetic(quick);
  if (g_failures) {
    std::printf("tb_book_engine: %d FAILURE(S)\n", g_failures);
    return 1;
  }
  std::printf("tb_book_engine: all checks passed\n");
  return 0;
}
