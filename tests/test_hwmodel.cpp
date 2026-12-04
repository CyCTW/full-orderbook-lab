// hwmodel::BookEngine: price -> tick arithmetic, directed book cases, the
// order table's capacity behaviour, and a differential test against the
// software L3 book (MapStdBook via omdc::BookAdapter) on synthetic OMD-C
// sessions: every snapshot the model publishes must be exactly the software
// book's top-N after the same message, and nothing else.
//
// Recovery (hwmodel::Recovery in front of the engine): directed rules, and
// lossy sessions with a refresh channel against the lossless session -- no
// valid (non-stale) snapshot may differ from the lossless book at the same
// sequence number, and every book must end up live and equal to it.

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

#include "../tools/omdc_synth.hpp"
#include "check.hpp"
#include "obl/book/variants.hpp"
#include "obl/hwmodel/book_engine.hpp"
#include "obl/hwmodel/omdc_events.hpp"
#include "obl/hwmodel/recovery.hpp"
#include "obl/omdc/book_adapter.hpp"

using namespace obl;
using hwmodel::BookEngine;
using hwmodel::Event;
using hwmodel::Op;
using hwmodel::Snapshot;

namespace {

// ---------------------------------------------------------------- price <-> tick

void test_spread_ticks() {
  const omdc::SpreadTable t = omdc::part_a_pre_2025();
  const hwmodel::HwSpread h = hwmodel::HwSpread::from(t);
  std::uint64_t on_grid = 0;
  for (std::int32_t p = t.min_price() - 20; p <= t.max_price() + 20; ++p) {
    std::uint32_t tick = 0;
    const bool ok = h.tick_of(p, tick);
    const auto want = t.index_of(p);
    CHECK_EQ(ok, want.has_value());
    if (ok && want) {
      CHECK_EQ(static_cast<std::int32_t>(tick), *want);
      CHECK_EQ(h.price_of(tick), p);
      ++on_grid;
    }
  }
  CHECK_EQ(on_grid, static_cast<std::uint64_t>(t.ticks()));
  for (std::int32_t i = 0; i < t.ticks(); ++i) CHECK_EQ(h.price_of(static_cast<std::uint32_t>(i)), t.price_at(i));
  std::uint32_t tick = 0;
  CHECK(!h.tick_of(0, tick));
  CHECK(!h.tick_of(-10, tick));
}

// ---------------------------------------------------------------- directed

struct Rec {
  std::vector<Snapshot> s;
  void operator()(const Snapshot& x) { s.push_back(x); }
};

Event order(Op op, std::uint32_t sec, std::uint64_t id, std::int32_t price, std::uint32_t qty, std::uint16_t side,
            std::uint32_t seq) {
  Event e;
  e.op = op;
  e.sec = sec;
  e.id = id;
  e.price = price;
  e.qty = qty;
  e.side = side;
  e.seq = seq;
  return e;
}

void test_directed() {
  hwmodel::Config cfg;
  cfg.depth = 3;
  cfg.slots = 4;
  BookEngine eng(cfg);
  eng.set_spread_table(1, hwmodel::HwSpread::from(omdc::part_a_pre_2025()));
  eng.set_security(1, 5, 1, 0);  // sec 5 on slot 1, channel 0
  eng.set_security(2, 7, 1, 1);  // sec 7 on slot 2, channel 1
  Rec r;
  std::uint32_t seq = 1;
  const auto ev = [&](Event e) {
    e.seq = seq++;
    const std::size_t n = r.s.size();
    eng.on_event(e, r);
    return r.s.size() - n;
  };
  const auto& last = [&]() -> const Snapshot& { return r.s.back(); };

  // Bids 9.990 / 9.980 / 9.970 / 9.960: the fourth is below the depth.
  CHECK_EQ(ev(order(Op::Add, 5, 1, 9990, 100, 0, 0)), 1u);
  CHECK(last().slot == 1 && !last().odd && last().sec == 5 && last().nb == 1 && last().na == 0);
  CHECK(last().bid[0] == (hwmodel::SnapLevel{9990, 100, 1}));
  CHECK_EQ(ev(order(Op::Add, 5, 2, 9990, 50, 0, 0)), 1u);  // same level: qty 150, 2 orders
  CHECK(last().bid[0] == (hwmodel::SnapLevel{9990, 150, 2}));
  CHECK_EQ(ev(order(Op::Add, 5, 3, 9980, 10, 0, 0)), 1u);
  CHECK_EQ(ev(order(Op::Add, 5, 4, 9970, 10, 0, 0)), 1u);
  CHECK_EQ(ev(order(Op::Add, 5, 5, 9960, 10, 0, 0)), 0u);  // fourth level: top 3 unchanged
  CHECK_EQ(ev(order(Op::Modify, 5, 5, 0, 30, 0, 0)), 0u);  // still invisible
  CHECK_EQ(ev(order(Op::Add, 5, 6, 10'000, 5, 1, 0)), 1u);  // ask 10.000
  CHECK(last().na == 1 && last().ask[0] == (hwmodel::SnapLevel{10'000, 5, 1}));
  // Deleting a top level brings the fourth into view.
  CHECK_EQ(ev(order(Op::Delete, 5, 3, 0, 0, 0, 0)), 1u);
  CHECK(last().nb == 3 && last().bid[2] == (hwmodel::SnapLevel{9960, 30, 1}));
  CHECK(last().op == Op::Delete && !last().stale);
  // Modify: quantity change in view; to zero removes the order.
  CHECK_EQ(ev(order(Op::Modify, 5, 1, 0, 60, 0, 0)), 1u);
  CHECK(last().bid[0] == (hwmodel::SnapLevel{9990, 110, 2}));
  CHECK_EQ(ev(order(Op::Modify, 5, 2, 0, 0, 0, 0)), 1u);
  CHECK(last().bid[0] == (hwmodel::SnapLevel{9990, 60, 1}));
  CHECK_EQ(eng.counters().modifies, 3u);
  // Side on Modify/Delete differs: the stored side is used.
  CHECK_EQ(ev(order(Op::Modify, 5, 1, 0, 70, 1, 0)), 1u);
  CHECK(last().bid[0].qty == 70);
  CHECK_EQ(eng.counters().side_mismatch, 1u);
  // Market order: stored, never on a level.
  CHECK_EQ(ev(order(Op::Add, 5, 9, 0, 1000, 0, 0)), 0u);
  CHECK_EQ(ev(order(Op::Modify, 5, 9, 0, 500, 0, 0)), 0u);
  CHECK_EQ(ev(order(Op::Delete, 5, 9, 0, 0, 0, 0)), 0u);
  CHECK_EQ(eng.counters().market_orders, 1u);
  // Odd lot: its own book; the board-lot key space is separate.
  CHECK_EQ(ev(order(Op::AddOdd, 5, 1, 9900, 7, 0, 0)), 1u);
  CHECK(last().odd && last().nb == 1 && last().bid[0] == (hwmodel::SnapLevel{9900, 7, 1}));
  CHECK_EQ(ev(order(Op::DeleteOdd, 5, 1, 0, 0, 0, 0)), 1u);
  CHECK(last().odd && last().nb == 0);
  // Unsubscribed security: counted, nothing published.
  CHECK_EQ(ev(order(Op::Add, 6, 1, 9990, 1, 0, 0)), 0u);
  CHECK_EQ(eng.counters().unsubscribed, 1u);
  // Off-grid price (step 10 below 10.000): bad price, stale.
  CHECK_EQ(ev(order(Op::Add, 7, 1, 9995, 1, 0, 0)), 1u);
  CHECK(last().slot == 2 && last().stale && last().nb == 0);
  CHECK_EQ(ev(order(Op::Add, 7, 2, 9990, 1, 0, 0)), 1u);  // still stale, but the levels changed
  CHECK(last().stale && last().nb == 1);
  CHECK_EQ(eng.counters().bad_price, 1u);
  // Unknown order and duplicate add mark the book stale (once published).
  CHECK_EQ(ev(order(Op::Delete, 5, 77, 0, 0, 0, 0)), 1u);
  CHECK(last().slot == 1 && last().stale);
  CHECK_EQ(ev(order(Op::Add, 5, 1, 9990, 5, 0, 0)), 0u);  // duplicate: already stale
  CHECK_EQ(eng.counters().unknown_order, 1u);
  CHECK_EQ(eng.counters().duplicate_add, 1u);
  // Sequence Reset on channel 1 clears slot 2 only (both books published: board had levels, odd none).
  Event rst;
  rst.op = Op::SeqReset;
  rst.ch = 1;
  CHECK_EQ(ev(rst), 1u);
  CHECK(last().slot == 2 && !last().odd && !last().stale && last().nb == 0);
  CHECK(eng.top(1, false).nb == 3);
  // Gap on channel 0: slot 1's books stale (board already is; odd lot newly).
  Event gap;
  gap.op = Op::Gap;
  gap.ch = 0;
  CHECK_EQ(ev(gap), 1u);
  CHECK(last().slot == 1 && last().odd && last().stale);
  // DR 1 clears everything; the orders are gone.
  Event dr;
  dr.op = Op::Dr;
  dr.aux = 1;
  CHECK_EQ(ev(dr), 2u);  // slot 1 board (levels, stale) and odd (stale)
  CHECK_EQ(ev(order(Op::Delete, 5, 1, 0, 0, 0, 0)), 1u);  // unknown now -> stale again
  CHECK_EQ(eng.counters().unknown_order, 2u);
  CHECK_EQ(eng.counters().book_clears, 2u + 4u);  // reset: slot 2; DR: slots 1, 2 (two books each)
  CHECK_EQ(eng.counters().snapshots, r.s.size());
}

// ---------------------------------------------------------------- order table capacity

void test_table_capacity() {
  hwmodel::Config cfg;
  cfg.slots = 2;
  cfg.bucket_bits = 2;  // 2 x 4 buckets x 4 ways = 32 entries
  cfg.stash = 4;
  BookEngine eng(cfg);
  eng.set_spread_table(0, hwmodel::HwSpread::from(omdc::part_a_pre_2025()));
  eng.set_security(0, 11, 0, 0);
  Rec r;
  for (std::uint64_t id = 1; id <= 40; ++id) eng.on_event(order(Op::Add, 11, id * 7919, 9000, 1, 0, 0), r);
  CHECK_EQ(eng.counters().adds, 36u);
  CHECK_EQ(eng.counters().table_full, 4u);
  CHECK_EQ(eng.counters().stash_used, 4u);
  CHECK_EQ(eng.counters().stash_high, 4u);
  CHECK(r.s.back().stale);
  CHECK_EQ(eng.top(0, false).bid[0].count, 36u);
  for (std::uint64_t id = 1; id <= 40; ++id) eng.on_event(order(Op::Delete, 11, id * 7919, 0, 0, 0, 0), r);
  CHECK_EQ(eng.counters().deletes, 36u);
  CHECK_EQ(eng.counters().unknown_order, 4u);  // the four never stored
  CHECK_EQ(eng.counters().stash_used, 0u);
  CHECK_EQ(eng.top(0, false).nb, 0);

  // Churn at a fixed number of live orders: fill to `live`, then replace a
  // random order 200,000 times. Every live order must stay findable.
  std::printf("  order table churn (2 x 1024 buckets x 4 ways = 8192 entries, stash 16):\n");
  for (const double load : {0.5, 0.7, 0.8, 0.9, 0.95}) {
    cfg.bucket_bits = 10;
    cfg.stash = 16;
    BookEngine big(cfg);
    big.set_spread_table(0, hwmodel::HwSpread::from(omdc::part_a_pre_2025()));
    big.set_security(0, 11, 0, 0);
    std::vector<std::uint64_t> live;
    std::uint64_t next = 1, rng = 12345;
    const auto step = [&]() {
      rng = rng * 6364136223846793005ull + 1442695040888963407ull;
      return rng >> 24;
    };
    const auto add = [&]() {
      const std::uint64_t id = next++ * 2654435761ull;
      const std::uint64_t x = step();
      big.on_event(order(Op::Add, 11, id, 5000 + 10 * static_cast<std::int32_t>(x % 100), 1,
                         static_cast<std::uint16_t>((x >> 8) & 1), 0), r);
      live.push_back(id);
    };
    const auto target = static_cast<std::size_t>(load * 8192);
    while (live.size() < target) add();
    for (int i = 0; i < 200'000; ++i) {
      const std::size_t k = step() % live.size();
      big.on_event(order(Op::Delete, 11, live[k], 0, 0, 0, 0), r);
      live[k] = live.back();
      live.pop_back();
      add();
    }
    std::printf("    load %.2f: stash high-water %2llu, orders not stored %5llu, kicks per add %.3f\n", load,
                static_cast<unsigned long long>(big.counters().stash_high),
                static_cast<unsigned long long>(big.counters().table_full),
                static_cast<double>(big.counters().kicks) / static_cast<double>(big.counters().adds));
    if (load <= 0.8) {  // the design point (plan 4.7: load 0.8)
      CHECK_EQ(big.counters().table_full, 0u);
      CHECK_EQ(big.counters().unknown_order, 0u);
    }
  }
}

// ---------------------------------------------------------------- differential vs the software book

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

using RefBook = book::MapStdBook;

// Software reference: BookAdapter on an L3 book; after every message that
// touches a subscribed book, publish its top-N if it changed.
struct RefVisitor : omdc::NullVisitor {
  omdc::BookAdapter<RefBook>& ad;
  const RefBook& bk;
  const std::map<std::uint32_t, std::uint32_t>& slot_of;  // SecurityCode -> slot
  int depth;
  std::vector<Snapshot> out;
  std::map<std::uint32_t, Snapshot> last;  // by book symbol

  RefVisitor(omdc::BookAdapter<RefBook>& a, const RefBook& b, const std::map<std::uint32_t, std::uint32_t>& s, int d)
      : ad(a), bk(b), slot_of(s), depth(d) {}

  Snapshot top(SymbolId sym) const {
    Snapshot s;
    if (const auto* b = bk.book(sym)) {
      b->bids.for_each([&](const book::Level& l) {
        s.bid[s.nb++] = {static_cast<std::int32_t>(l.price), l.qty, l.count};
        return s.nb < depth;
      });
      b->asks.for_each([&](const book::Level& l) {
        s.ask[s.na++] = {static_cast<std::int32_t>(l.price), l.qty, l.count};
        return s.na < depth;
      });
    }
    return s;
  }
  void publish(const omdc::MsgContext& c, std::uint32_t sec, bool odd, Op op) {
    const auto it = slot_of.find(sec);
    if (it == slot_of.end()) return;
    const SymbolId sym = sec + (odd ? omdc::kOddLotOffset : 0);
    Snapshot s = top(sym);
    Snapshot& l = last[sym];
    if (s.nb == l.nb && s.na == l.na && s.bid == l.bid && s.ask == l.ask) return;
    s.slot = it->second;
    s.odd = odd;
    s.sec = sec;
    s.ch = c.channel;
    s.seq = c.seq;
    s.op = op;
    s.ts = c.rx_ns;
    l = s;
    out.push_back(s);
  }

  void on_security_definition(const omdc::MsgContext& c, const omdc::SecurityDefinition& m) { ad.on_security_definition(c, m); }
  void on_add(const omdc::MsgContext& c, const omdc::AddOrder& m) {
    ad.on_add(c, m);
    publish(c, m.security_code, false, Op::Add);
  }
  void on_modify(const omdc::MsgContext& c, const omdc::ModifyOrder& m) {
    ad.on_modify(c, m);
    publish(c, m.security_code, false, Op::Modify);
  }
  void on_delete(const omdc::MsgContext& c, const omdc::DeleteOrder& m) {
    ad.on_delete(c, m);
    publish(c, m.security_code, false, Op::Delete);
  }
  void on_add_odd_lot(const omdc::MsgContext& c, const omdc::AddOddLotOrder& m) {
    ad.on_add_odd_lot(c, m);
    publish(c, m.security_code, true, Op::AddOdd);
  }
  void on_delete_odd_lot(const omdc::MsgContext& c, const omdc::DeleteOddLotOrder& m) {
    ad.on_delete_odd_lot(c, m);
    publish(c, m.security_code, true, Op::DeleteOdd);
  }
  void on_sequence_reset(const omdc::MsgContext& c, const omdc::SequenceReset& m) {
    ad.on_sequence_reset(c, m);
    for (const auto& [sec, slot] : slot_of) {
      publish(c, sec, false, Op::SeqReset);
      publish(c, sec, true, Op::SeqReset);
    }
  }
  void on_gap(std::uint32_t ch, std::uint32_t f, std::uint32_t l, omdc::GapCause g) { ad.on_gap(ch, f, l, g); }
};

struct SecDefs : omdc::NullVisitor {
  std::map<std::uint32_t, int> spread;  // SecurityCode -> spread table code
  void on_security_definition(const omdc::MsgContext&, const omdc::SecurityDefinition& m) {
    spread[m.security_code] = m.spread_table();
  }
};

const omdc::SpreadTable kUniformCent(10, {{10 + 10 * 32'767, 10}});  // HK$0.01 .. 327.68, 32768 ticks

bool same_snapshot(const Snapshot& a, const Snapshot& b) {
  return a.slot == b.slot && a.odd == b.odd && a.sec == b.sec && a.ch == b.ch && a.seq == b.seq && a.op == b.op &&
         a.ts == b.ts && a.stale == b.stale && a.nb == b.nb && a.na == b.na && a.bid == b.bid && a.ask == b.ask;
}

void test_differential() {
  sim::GenConfig gc;
  gc.symbols = 40;
  gc.messages = 120'000;
  gc.target_orders = 400;
  gc.symbol_clear_prob = 0.0005;
  gc.seed = 7;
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
    const auto run = [&](auto& visitor) {
      omdc::Arbiter arb(acfg);
      for (const auto& p : cap.packets)
        arb.on_datagram(0, static_cast<std::uint8_t>(p.line), p.ts, p.bytes.data(), p.bytes.size(), visitor);
      arb.finish(visitor);
    };
    SecDefs defs;
    run(defs);
    CHECK(defs.spread.size() == 40);

    for (const int depth : {5, 10}) {
      // Every other security subscribed; the rest must not disturb anything.
      std::map<std::uint32_t, std::uint32_t> slot_of;
      hwmodel::Config cfg;
      cfg.depth = depth;
      cfg.slots = 32;
      cfg.bucket_bits = 12;
      cfg.tick_bits = 15;
      BookEngine eng(cfg);
      // Synthetic prices are on a uniform HK$0.01 grid (spread code 0).
      eng.set_spread_table(0, hwmodel::HwSpread::from(kUniformCent));
      std::uint32_t slot = 0, k = 0;
      for (const auto& [sec, sp] : defs.spread)
        if (k++ % 2 == 0) {
          eng.set_security(slot, sec, sp, 0);
          slot_of[sec] = slot++;
        }
      std::vector<Snapshot> hw;
      auto sink = [&](const Event& e) { eng.on_event(e, [&](const Snapshot& s) { hw.push_back(s); }); };
      hwmodel::OmdcEventSink<decltype(sink)> ev(sink);
      run(ev);

      RefBook bk;
      omdc::BookAdapter<RefBook> ad(bk);
      RefVisitor ref(ad, bk, slot_of, depth);
      run(ref);

      CHECK_EQ(hw.size(), ref.out.size());
      std::size_t diff = 0;
      for (std::size_t i = 0; i < std::min(hw.size(), ref.out.size()); ++i)
        if (!same_snapshot(hw[i], ref.out[i]) && diff++ < 3)
          std::fprintf(stderr, "snapshot %zu differs: sec %u seq %u vs sec %u seq %u\n", i, hw[i].sec, hw[i].seq,
                       ref.out[i].sec, ref.out[i].seq);
      CHECK_EQ(diff, 0u);
      const auto& c = eng.counters();
      CHECK_EQ(c.unknown_order + c.duplicate_add + c.bad_price + c.table_full + c.side_mismatch, 0u);
      CHECK(c.unsubscribed > 0);
      for (const auto& [sec, s] : slot_of) {
        Snapshot a = eng.top(s, false);
        Snapshot b = ref.top(sec);
        CHECK(a.nb == b.nb && a.na == b.na && a.bid == b.bid && a.ask == b.ask);
      }
      std::printf("  scenario %d depth %2d: %zu snapshots identical (%llu orders added, stash high %llu)\n", scenario,
                  depth, hw.size(), static_cast<unsigned long long>(c.adds),
                  static_cast<unsigned long long>(c.stash_high));
    }
  }
}


// ---------------------------------------------------------------- generation tags

void test_generations() {
  hwmodel::Config cfg;
  cfg.slots = 4;
  cfg.bucket_bits = 1;  // 2 x 2 buckets x 4 ways = 16 entries
  cfg.stash = 4;
  BookEngine eng(cfg);
  eng.set_spread_table(0, hwmodel::HwSpread::from(omdc::part_a_pre_2025()));
  eng.set_security(0, 11, 0, 0);  // channel 0
  eng.set_security(1, 12, 0, 1);  // channel 1
  Rec r;
  for (std::uint64_t id = 1; id <= 14; ++id) eng.on_event(order(Op::Add, 11, id, 9000, 1, 0, 0), r);
  for (std::uint64_t id = 1; id <= 6; ++id) eng.on_event(order(Op::Add, 12, id, 9000, 1, 0, 0), r);
  CHECK_EQ(eng.counters().adds, 20u);
  CHECK_EQ(eng.counters().stash_used, 4u);
  CHECK_EQ(eng.counters().table_full, 0u);
  Event rst;
  rst.op = Op::SeqReset;
  rst.ch = 0;
  eng.on_event(rst, r);  // slot 0's 14 orders gone at once, wherever they are
  CHECK(eng.counters().stash_used < 4u);
  for (std::uint64_t id = 1; id <= 6; ++id) eng.on_event(order(Op::Delete, 12, id, 0, 0, 0, 0), r);
  CHECK_EQ(eng.counters().deletes, 6u);  // channel 1's orders all still there
  CHECK_EQ(eng.counters().unknown_order, 0u);
  eng.on_event(order(Op::Delete, 11, 3, 0, 0, 0, 0), r);  // cleared
  CHECK_EQ(eng.counters().unknown_order, 1u);
  for (std::uint64_t id = 1; id <= 20; ++id) eng.on_event(order(Op::Add, 11, id, 9010, 2, 0, 0), r);  // no duplicates
  CHECK_EQ(eng.counters().duplicate_add, 0u);
  CHECK_EQ(eng.counters().adds, 40u);
  CHECK_EQ(eng.counters().table_full, 0u);
  CHECK_EQ(eng.counters().stash_used, 4u);
  CHECK(eng.top(0, false).nb == 1 && eng.top(0, false).bid[0] == (hwmodel::SnapLevel{9010, 40, 20}));
}

// ---------------------------------------------------------------- recovery: directed

void test_recovery_directed() {
  hwmodel::Config cfg;
  cfg.depth = 3;
  cfg.slots = 4;
  BookEngine eng(cfg);
  eng.set_spread_table(0, hwmodel::HwSpread::from(omdc::part_a_pre_2025()));
  eng.set_security(0, 5, 0, 0);  // channel 0 (refresh channel 1)
  eng.set_security(1, 6, 0, 2);  // channel 2, no refresh
  hwmodel::Recovery rec(4);
  rec.set_refresh(0, 1, 0);
  Rec r;
  std::vector<Event> to_engine;
  const auto ev = [&](Event e) {
    const std::size_t n = r.s.size();
    rec.on_event(e, [&](const Event& x) {
      to_engine.push_back(x);
      eng.on_event(x, r);
    });
    return r.s.size() - n;
  };
  const auto rt = [&](Op op, std::uint32_t seq, std::uint64_t id, std::int32_t px, std::uint32_t qty) {
    Event e = order(op, 5, id, px, qty, 0, seq);
    e.ch = 0;
    return e;
  };
  const auto rf = [&](Op op, std::uint32_t seq, std::uint64_t id, std::int32_t px, std::uint32_t qty) {
    Event e = order(op, 5, id, px, qty, 0, seq);
    e.ch = 1;
    return e;
  };
  const auto rend = [&](std::uint32_t seq, std::uint32_t last) {
    Event e;
    e.op = Op::RefreshEnd;
    e.ch = 1;
    e.seq = seq;
    e.aux = last;
    return e;
  };
  // Late join: the first real-time message is an Add at seq 10: begin (both
  // books stale, published), the Add is buffered.
  CHECK_EQ(ev(rt(Op::Add, 10, 100, 9000, 5)), 2u);
  CHECK(r.s.back().stale && r.s.back().op == Op::Recovery && !rec.live(0));
  CHECK_EQ(ev(rt(Op::Add, 11, 101, 9010, 5)), 0u);
  CHECK(eng.quiet(0));
  // Refresh messages before the first Refresh Complete are not collected.
  CHECK_EQ(ev(rf(Op::Add, 1, 1, 8000, 1)), 0u);
  CHECK_EQ(ev(rend(2, 5)), 0u);  // clear; collecting
  CHECK(to_engine.back().op == Op::Recovery && to_engine.back().aux == hwmodel::kRecClear);
  CHECK_EQ(ev(rf(Op::Add, 3, 50, 8990, 7)), 0u);  // snapshot: order 50 (applied, quiet)
  CHECK_EQ(ev(rf(Op::Add, 4, 100, 9000, 5)), 0u);  // snapshot already contains order 100 (seq 10)
  // LastSeqNum 10: buffer starts at 10 <= 11: usable; seq 10 discarded, 11 applied.
  CHECK_EQ(ev(rend(5, 10)), 2u);  // live: board and odd book published
  CHECK(rec.live(0) && !eng.quiet(0));
  CHECK(!r.s[r.s.size() - 2].stale && r.s[r.s.size() - 2].seq == 11 && r.s[r.s.size() - 2].nb == 3);
  CHECK(r.s[r.s.size() - 2].bid[0] == (hwmodel::SnapLevel{9010, 5, 1}));
  CHECK_EQ(rec.counters().buffered_discarded, 1u);
  CHECK_EQ(rec.counters().buffered_applied, 1u);
  CHECK_EQ(eng.counters().duplicate_add, 0u);
  // Live: refresh ignored; real-time applied directly.
  CHECK_EQ(ev(rf(Op::Delete, 6, 50, 0, 0)), 0u);
  CHECK_EQ(rec.counters().refresh_ignored, 1u);
  CHECK_EQ(ev(rt(Op::Delete, 12, 50, 0, 0)), 1u);
  CHECK(!r.s.back().stale && r.s.back().nb == 2);
  // Gap [13, 20]: stale, recovery; a snapshot older than 20 is too old.
  Event gap;
  gap.op = Op::Gap;
  gap.ch = 0;
  gap.seq = 13;
  gap.sec = 20;
  CHECK_EQ(ev(gap), 2u);
  CHECK(r.s.back().stale && r.s.back().op == Op::Gap && !rec.live(0));
  CHECK_EQ(ev(rend(7, 30)), 0u);   // not collecting: clear, start
  CHECK_EQ(ev(rend(8, 19)), 0u);   // nothing buffered, but LastSeqNum 19 < 20 (gap end): too old
  CHECK_EQ(rec.counters().snapshots_too_old, 1u);
  CHECK_EQ(ev(rt(Op::Add, 21, 102, 9020, 1)), 0u);
  // A refresh gap breaks the snapshot being collected.
  Event rgap = gap;
  rgap.ch = 1;
  CHECK_EQ(ev(rf(Op::Add, 9, 100, 9000, 5)), 0u);
  CHECK_EQ(ev(rgap), 0u);
  CHECK_EQ(rec.counters().snapshots_broken, 1u);
  CHECK_EQ(ev(rend(10, 25)), 0u);  // was broken: clear, start collecting
  // Buffer overflow (4 events: 21..24; 25 overflows): emptied, min_sync = 25,
  // so a snapshot synchronised with 24 is too old.
  for (std::uint32_t s = 22; s <= 26; ++s) ev(rt(Op::Add, s, 200 + s, 9030, 1));
  CHECK_EQ(rec.counters().buffer_restarts, 1u);
  CHECK_EQ(ev(rend(11, 24)), 0u);
  CHECK_EQ(rec.counters().snapshots_too_old, 2u);
  CHECK_EQ(ev(rf(Op::Add, 12, 100, 9000, 5)), 0u);
  CHECK_EQ(ev(rf(Op::Add, 13, 102, 9020, 1)), 0u);
  CHECK_EQ(ev(rend(14, 25)), 2u);  // usable: 25 >= 25, buffer [26] starts at 26
  CHECK(!r.s[r.s.size() - 2].stale && r.s[r.s.size() - 2].nb == 3 && r.s[r.s.size() - 2].seq == 26);
  CHECK(r.s[r.s.size() - 2].bid[0] == (hwmodel::SnapLevel{9030, 1, 1}));
  // Sequence Reset during recovery: cleared and live at once.
  gap.seq = 27;
  gap.sec = 27;
  ev(gap);
  CHECK(!rec.live(0));
  Event rst;
  rst.op = Op::SeqReset;
  rst.ch = 0;
  rst.seq = 1;
  CHECK_EQ(ev(rst), 2u);  // cleared silently (quiet), then live: both books published
  CHECK(rec.live(0) && r.s.back().nb == 0 && !r.s.back().stale);
  // DR 2: every channel with a refresh channel recovers; channel 2 just stale.
  const auto ch2 = [](Event e) {
    e.ch = 2;
    return e;
  };
  CHECK_EQ(ev(ch2(order(Op::Add, 6, 1, 9000, 1, 0, 2))), 1u);
  Event dr;
  dr.op = Op::Dr;
  dr.ch = 2;
  dr.aux = 2;
  ev(dr);
  CHECK(!rec.live(0) && rec.counters().drs == 1u && eng.quiet(0) && !eng.quiet(2));
  CHECK(eng.top(1, false).stale);
  // Unmanaged channels pass straight through, also while others recover.
  CHECK_EQ(ev(ch2(order(Op::Delete, 6, 1, 0, 0, 0, 3))), 1u);
  CHECK_EQ(rec.counters().late_joins, 1u);
  CHECK_EQ(rec.counters().gaps, 2u);
  CHECK_EQ(rec.counters().recovered, 2u);  // the Sequence Reset is not a recovery
}

// ---------------------------------------------------------------- recovery: lossy vs lossless

void test_recovery_sessions() {
  sim::GenConfig gc;
  gc.symbols = 40;
  gc.messages = 120'000;
  gc.target_orders = 400;
  gc.symbol_clear_prob = 0.0005;
  gc.seed = 17;
  XdpCapture xdp;
  {
    sim::PacketBuilder<XdpCapture> pb(xdp, gc.max_msgs_per_packet, gc.seed);
    sim::FlowGenerator<sim::PacketBuilder<XdpCapture>> gen(gc, pb);
    gen.run();
  }
  struct Scn {
    const char* name;
    double drop_a, drop_b, drop_both, refresh_drop;
    double late;          // fraction of the real-time datagrams missed at the start
    std::size_t buffer;
  };
  const Scn scns[] = {
      {"lossless + refresh", 0, 0, 0, 0, 0, 4096},
      {"real gaps", 0.03, 0.03, 0.002, 0, 0, 4096},
      {"late join", 0, 0, 0, 0, 0.3, 4096},
      {"gaps + lossy refresh", 0.03, 0.03, 0.003, 0.002, 0.1, 4096},
      {"gaps, small buffer", 0.03, 0.03, 0.003, 0, 0, 2500},
  };
  // Reference: the lossless real-time stream, plain engine.
  std::vector<Snapshot> ref;
  std::map<std::uint32_t, std::vector<std::size_t>> ref_of;  // book -> indices into ref
  hwmodel::Config cfg;
  cfg.depth = 5;
  cfg.slots = 32;
  cfg.tick_bits = 15;
  for (const Scn& sc : scns) {
    tools::OmdcLineConfig lc;
    lc.line_b = sc.drop_a > 0 || sc.drop_b > 0;
    lc.drop_a = sc.drop_a;
    lc.drop_b = sc.drop_b;
    lc.drop_both = sc.drop_both;
    lc.seed = 23;
    CaptureOut cap;
    tools::OmdcLines<CaptureOut> lines(cap, lc);
    tools::OmdcLineConfig rcfg;
    rcfg.first_line = 2;
    rcfg.drop_both = sc.refresh_drop;
    rcfg.seed = 99;
    tools::OmdcLines<CaptureOut> refresh(cap, rcfg);
    tools::XdpToOmdc<tools::OmdcLines<CaptureOut>> tr(lines);
    tools::OmdcRefreshConfig rc;
    rc.every = 3'000;
    rc.msgs_per_batch = 40;
    tr.enable_refresh(refresh, rc);
    for (const auto& [ts, b] : xdp.packets) tr.packet(ts, b.data(), b.size());
    tr.finish();
    std::stable_sort(cap.packets.begin(), cap.packets.end(),
                     [](const CaptureOut::P& a, const CaptureOut::P& b) { return a.ts < b.ts; });
    if (sc.late > 0) {  // the receiver starts late: real-time datagrams before the cut are never seen
      std::size_t rt = 0;
      for (const auto& p : cap.packets) rt += p.line < 2;
      const auto cut = static_cast<std::size_t>(sc.late * static_cast<double>(rt));
      std::size_t k = 0;
      std::erase_if(cap.packets, [&](const CaptureOut::P& p) { return p.line < 2 && k++ < cut; });
    }
    omdc::ArbiterConfig acfg;
    acfg.hold_ns = 50'000;
    const auto run = [&](auto& visitor, bool with_refresh) {
      omdc::Arbiter arb(acfg);
      for (const auto& p : cap.packets)
        if (with_refresh || p.line < 2)
          arb.on_datagram(static_cast<std::uint32_t>(p.line / 2), static_cast<std::uint8_t>(p.line % 2), p.ts,
                          p.bytes.data(), p.bytes.size(), visitor);
      arb.finish(visitor);
    };
    static SecDefs defs;  // the lossless session's (a late joiner misses some)
    if (ref.empty()) run(defs, false);
    const auto setup = [&](BookEngine& eng) {
      eng.set_spread_table(0, hwmodel::HwSpread::from(kUniformCent));
      std::uint32_t slot = 0, k = 0;
      for (const auto& [sec, sp] : defs.spread)
        if (k++ % 2 == 0) eng.set_security(slot++, sec, sp, 0);
    };
    if (ref.empty()) {  // first scenario: lossless; its real-time stream is the reference
      BookEngine eng(cfg);
      setup(eng);
      auto sink = [&](const Event& e) { eng.on_event(e, [&](const Snapshot& s) { ref.push_back(s); }); };
      hwmodel::OmdcEventSink<decltype(sink)> es(sink);
      run(es, false);
      for (std::size_t i = 0; i < ref.size(); ++i) ref_of[ref[i].slot * 2 + ref[i].odd].push_back(i);
    }
    BookEngine eng(cfg);
    setup(eng);
    hwmodel::Recovery rec(sc.buffer);
    rec.set_refresh(0, 1, 0);
    std::vector<Snapshot> out;
    auto sink = [&](const Event& e) {
      rec.on_event(e, [&](const Event& x) { eng.on_event(x, [&](const Snapshot& s) { out.push_back(s); }); });
    };
    hwmodel::OmdcEventSink<decltype(sink)> es(sink);
    run(es, true);

    // Every valid snapshot = the lossless book after the same real-time message.
    std::size_t valid = 0, wrong = 0;
    for (const Snapshot& s : out) {
      if (s.stale) continue;
      ++valid;
      const auto& idx = ref_of[s.slot * 2 + s.odd];
      Snapshot want;  // empty if nothing published yet
      for (const std::size_t i : idx) {
        if (ref[i].seq > s.seq) break;
        want = ref[i];
      }
      if (!(s.nb == want.nb && s.na == want.na && s.bid == want.bid && s.ask == want.ask) && wrong++ < 3)
        std::fprintf(stderr, "  %s: slot %u odd %d seq %u differs from the lossless book\n", sc.name, s.slot, s.odd,
                     s.seq);
    }
    CHECK_EQ(wrong, 0u);
    CHECK(rec.live(0));
    for (std::uint32_t slot = 0; slot < 20; ++slot) {
      const Snapshot a = eng.top(slot, false);
      Snapshot b;
      for (const std::size_t i : ref_of[slot * 2]) b = ref[i];
      const bool same = (!a.stale || b.stale) && a.nb == b.nb && a.na == b.na && a.bid == b.bid && a.ask == b.ask;
      if (!same)
        std::fprintf(stderr, "  %s: slot %u ends %s (nb %u/%u na %u/%u)\n", sc.name, slot, a.stale ? "stale" : "different",
                     a.nb, b.nb, a.na, b.na);
      CHECK(same);
    }
    const auto& c = rec.counters();
    std::printf("  %-22s %6zu snapshots (%6zu valid): recovered %llu (late %llu, gaps %llu), snapshots complete %llu, "
                "too old %llu, broken %llu, buffer restarts %llu, buffered %llu, applied %llu\n",
                sc.name, out.size(), valid, (unsigned long long)c.recovered, (unsigned long long)c.late_joins,
                (unsigned long long)c.gaps, (unsigned long long)c.snapshots_complete,
                (unsigned long long)c.snapshots_too_old, (unsigned long long)c.snapshots_broken,
                (unsigned long long)c.buffer_restarts, (unsigned long long)c.buffered,
                (unsigned long long)c.buffered_applied);
    if (sc.late > 0) CHECK(c.late_joins == 1 && c.recovered >= 1);
    if (sc.drop_both > 0) CHECK(c.gaps > 0 && c.recovered > c.late_joins);
    if (sc.refresh_drop > 0) CHECK(c.snapshots_broken > 0);
    if (sc.buffer < 4096) CHECK(c.buffer_restarts > 0);
    if (sc.drop_a == 0 && sc.late == 0) CHECK(out.size() == ref.size() && c.recovered == 0);
  }
}

}  // namespace

int main() {
  test_spread_ticks();
  test_directed();
  test_table_capacity();
  test_differential();
  test_generations();
  test_recovery_directed();
  test_recovery_sessions();
  return test_result("test_hwmodel");
}
