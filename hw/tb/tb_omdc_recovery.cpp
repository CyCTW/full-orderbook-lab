// tb_omdc_recovery: hw/rtl/omdc_recovery.sv against hwmodel::Recovery, event
// by event. Random event streams on real-time channels 0-3, refresh channels
// 4-6 and an unmanaged channel 7 (order events, gaps, malformed packets,
// Sequence Resets, DR Signals, Refresh Completes with a LastSeqNum around the
// real-time channel's position), with random backpressure from the engine
// side. The buffer is small (BUF_AW = 4: 16 events, set by CMake) so it
// overflows routinely. The output event stream, the counters and the per-pair
// live flags must be identical.
//
//   tb_omdc_recovery [--quick]

#include <verilated.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "Vomdc_recovery.h"
#include "obl/hwmodel/recovery.hpp"

using namespace obl;
using hwmodel::Event;
using hwmodel::Op;

namespace {

constexpr std::size_t kBuf = 16;  // 2^BUF_AW

int g_failures = 0;

#define TB_CHECK(cond)                                                              \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      ++g_failures;                                                                 \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                               \
  } while (0)

struct Pair {
  bool valid;
  std::uint32_t refresh, rt;
};

struct Cfg {
  std::uint64_t seed = 1;
  std::size_t events = 20'000;
  bool late_join = true;
  Pair pairs[4] = {{true, 4, 0}, {true, 5, 1}, {true, 6, 2}, {true, 4, 3}};  // pair 3 shares pair 0's refresh channel
  double ready = 0.7;   // engine side ready probability
  double gap = 0.03;
};

bool operator==(const Event& a, const Event& b) {
  return a.op == b.op && a.ch == b.ch && a.seq == b.seq && a.sec == b.sec && a.id == b.id && a.price == b.price &&
         a.qty == b.qty && a.side == b.side && a.aux == b.aux && a.ts == b.ts;
}

std::vector<Event> stream(const Cfg& c) {
  std::mt19937_64 rng(c.seed);
  const auto u = [&](std::uint64_t n) { return n ? rng() % n : 0; };
  const auto p = [&](double x) { return std::uniform_real_distribution<double>(0, 1)(rng) < x; };
  const Op orders[] = {Op::Add, Op::Modify, Op::Delete, Op::AddOdd, Op::DeleteOdd};
  std::uint32_t cur[8] = {};  // per channel: last sequence number sent
  std::vector<Event> v;
  for (std::size_t n = 0; n < c.events; ++n) {
    Event e;
    e.ts = 1'000'000 + 17 * n;
    e.sec = static_cast<std::uint32_t>(1 + u(1000));
    e.id = rng();
    e.price = static_cast<std::int32_t>(rng());
    e.qty = static_cast<std::uint32_t>(rng());
    e.side = static_cast<std::uint16_t>(u(3));
    e.op = orders[u(5)];
    const double r = std::uniform_real_distribution<double>(0, 1)(rng);
    if (r < 0.55) {  // real-time (or unmanaged) channel
      static const std::uint32_t chs[] = {0, 1, 2, 3, 7};
      e.ch = chs[u(5)];
      if (p(c.gap)) {
        e.op = p(0.7) ? Op::Gap : Op::Malformed;
        e.seq = cur[e.ch] + 1;
        e.sec = e.seq + static_cast<std::uint32_t>(u(6));
        cur[e.ch] = e.sec;
      } else if (p(0.01)) {
        e.op = Op::SeqReset;
        e.aux = 1;
        cur[e.ch] = e.seq = 1;
      } else {
        if (p(0.03)) e.op = p(0.5) ? Op::Trade : Op::Other;
        e.seq = ++cur[e.ch];
      }
    } else if (r < 0.995) {  // refresh channel
      e.ch = static_cast<std::uint32_t>(4 + u(3));
      const std::uint32_t rt = e.ch - 4;
      e.seq = ++cur[e.ch];
      const double k = std::uniform_real_distribution<double>(0, 1)(rng);
      if (k < 0.12) {
        e.op = Op::RefreshEnd;  // LastSeqNum around the real-time channel's position
        const std::uint32_t back = static_cast<std::uint32_t>(u(20));
        e.aux = cur[rt] > back ? cur[rt] - back : 0;
        if (p(0.2)) e.aux = cur[rt] + static_cast<std::uint32_t>(u(3));
        if (p(0.01)) e.aux = 0xFFFFFFFFu;  // LastSeqNum + 1 wraps
      } else if (k < 0.15) {
        e.op = p(0.5) ? Op::Gap : Op::Malformed;
        e.sec = e.seq + static_cast<std::uint32_t>(u(4));
        cur[e.ch] = e.sec;
      } else if (k < 0.2) {
        e.op = p(0.5) ? Op::Other : Op::SeqReset;
      }
    } else {
      e.op = Op::Dr;
      e.aux = static_cast<std::uint32_t>(u(4));
      e.ch = p(0.5) ? 15 : static_cast<std::uint32_t>(u(8));
    }
    v.push_back(e);
  }
  return v;
}

struct Rtl {
  std::unique_ptr<VerilatedContext> ctx = std::make_unique<VerilatedContext>();
  std::unique_ptr<Vomdc_recovery> t = std::make_unique<Vomdc_recovery>(ctx.get());
  std::vector<Event> out;
  std::uint64_t cycles = 0;

  void tick() {
    if (t->out_valid && t->out_ready) {
      Event e;
      e.op = static_cast<Op>(t->out_op);
      e.ch = t->out_ch;
      e.seq = t->out_seq;
      e.sec = t->out_sec;
      e.id = t->out_id;
      e.price = static_cast<std::int32_t>(t->out_price);
      e.qty = t->out_qty;
      e.side = t->out_side;
      e.aux = t->out_aux;
      e.ts = t->out_ts;
      out.push_back(e);
    }
    t->clk = 0;
    t->eval();
    t->clk = 1;
    t->eval();
    ++cycles;
  }
};

void run(const char* name, const Cfg& c) {
  const std::vector<Event> in = stream(c);
  hwmodel::Recovery model(kBuf, c.late_join);
  for (int i = 0; i < 4; ++i)
    if (c.pairs[i].valid) model.set_refresh(i, c.pairs[i].refresh, c.pairs[i].rt);
  std::vector<Event> want;
  for (const Event& e : in) model.on_event(e, [&](const Event& x) { want.push_back(x); });

  Rtl rtl;
  auto& t = *rtl.t;
  t.rst = 1;
  t.in_valid = 0;
  t.out_ready = 0;
  t.cfg_rec_we = 0;
  t.cfg_late_join = c.late_join;
  for (int i = 0; i < 3; ++i) rtl.tick();
  t.rst = 0;
  for (int i = 0; i < 4; ++i) {
    t.cfg_rec_we = 1;
    t.cfg_rec_idx = static_cast<std::uint8_t>(i);
    t.cfg_rec_valid = c.pairs[i].valid;
    t.cfg_rec_refresh = static_cast<std::uint8_t>(c.pairs[i].refresh);
    t.cfg_rec_rt = static_cast<std::uint8_t>(c.pairs[i].rt);
    rtl.tick();
  }
  t.cfg_rec_we = 0;
  std::mt19937_64 rng(c.seed * 7 + 3);
  std::size_t next = 0, idle = 0;
  while (idle < 4 && rtl.cycles < 100 * in.size() + 1000) {
    if (next < in.size()) {
      const Event& e = in[next];
      t.in_valid = 1;
      t.in_op = static_cast<std::uint8_t>(e.op);
      t.in_ch = static_cast<std::uint8_t>(e.ch);
      t.in_seq = e.seq;
      t.in_sec = e.sec;
      t.in_id = e.id;
      t.in_price = static_cast<std::uint32_t>(e.price);
      t.in_qty = e.qty;
      t.in_side = e.side;
      t.in_aux = e.aux;
      t.in_ts = e.ts;
    } else {
      t.in_valid = 0;
    }
    t.out_ready = std::uniform_real_distribution<double>(0, 1)(rng) < c.ready;
    t.eval();
    const bool take = t.in_valid && t.in_ready;
    rtl.tick();
    if (take) ++next;
    idle = (next == in.size() && t.idle) ? idle + 1 : 0;
  }
  bool ok = next == in.size() && t.idle;
  if (!ok) std::fprintf(stderr, "%s: RTL did not finish (%zu of %zu events taken)\n", name, next, in.size());
  if (want.size() != rtl.out.size()) {
    std::fprintf(stderr, "%s: %zu events expected, RTL sent %zu\n", name, want.size(), rtl.out.size());
    ok = false;
  }
  std::size_t diff = 0;
  for (std::size_t i = 0; i < std::min(want.size(), rtl.out.size()); ++i) {
    const Event &a = want[i], &b = rtl.out[i];
    if (a == b) continue;
    if (diff++ < 3)
      std::fprintf(stderr, "%s: event %zu\n  want op %u ch %u seq %u sec %u aux %u\n  got  op %u ch %u seq %u sec %u aux %u\n",
                   name, i, static_cast<unsigned>(a.op), a.ch, a.seq, a.sec, a.aux, static_cast<unsigned>(b.op), b.ch,
                   b.seq, b.sec, b.aux);
  }
  if (diff) ok = false;
  const auto& m = model.counters();
  const bool cnt_ok = t.cnt_late_joins == m.late_joins && t.cnt_gaps == m.gaps && t.cnt_drs == m.drs &&
                      t.cnt_recovered == m.recovered && t.cnt_snapshots_complete == m.snapshots_complete &&
                      t.cnt_snapshots_too_old == m.snapshots_too_old &&
                      t.cnt_snapshots_broken == m.snapshots_broken && t.cnt_refresh_applied == m.refresh_applied &&
                      t.cnt_refresh_ignored == m.refresh_ignored && t.cnt_buffered == m.buffered &&
                      t.cnt_buffered_applied == m.buffered_applied &&
                      t.cnt_buffered_discarded == m.buffered_discarded && t.cnt_buffer_restarts == m.buffer_restarts;
  if (!cnt_ok) {
    std::fprintf(stderr, "%s: counters differ (RTL / model): late %u/%llu gaps %u/%llu drs %u/%llu recovered %u/%llu "
                 "complete %u/%llu too old %u/%llu broken %u/%llu applied %u/%llu ignored %u/%llu buffered %u/%llu "
                 "replayed %u/%llu discarded %u/%llu restarts %u/%llu\n",
                 name, t.cnt_late_joins, (unsigned long long)m.late_joins, t.cnt_gaps, (unsigned long long)m.gaps,
                 t.cnt_drs, (unsigned long long)m.drs, t.cnt_recovered, (unsigned long long)m.recovered,
                 t.cnt_snapshots_complete, (unsigned long long)m.snapshots_complete, t.cnt_snapshots_too_old,
                 (unsigned long long)m.snapshots_too_old, t.cnt_snapshots_broken,
                 (unsigned long long)m.snapshots_broken, t.cnt_refresh_applied, (unsigned long long)m.refresh_applied,
                 t.cnt_refresh_ignored, (unsigned long long)m.refresh_ignored, t.cnt_buffered,
                 (unsigned long long)m.buffered, t.cnt_buffered_applied, (unsigned long long)m.buffered_applied,
                 t.cnt_buffered_discarded, (unsigned long long)m.buffered_discarded, t.cnt_buffer_restarts,
                 (unsigned long long)m.buffer_restarts);
    ok = false;
  }
  for (int i = 0; i < 4; ++i)
    if (c.pairs[i].valid && ((t.live >> i) & 1u) != (model.live(c.pairs[i].rt) ? 1u : 0u)) {
      std::fprintf(stderr, "%s: pair %d live flag differs\n", name, i);
      ok = false;
    }
  if (!ok) ++g_failures;
  std::printf("  %-34s %s: %6zu events in, %6zu out, %8llu cycles; recovered %llu (late %llu, gaps %llu, DR %llu), "
              "too old %llu, broken %llu, replayed %llu, discarded %llu, restarts %llu\n",
              name, ok ? "ok " : "BAD", in.size(), want.size(), static_cast<unsigned long long>(rtl.cycles),
              (unsigned long long)m.recovered, (unsigned long long)m.late_joins, (unsigned long long)m.gaps,
              (unsigned long long)m.drs, (unsigned long long)m.snapshots_too_old, (unsigned long long)m.snapshots_broken,
              (unsigned long long)m.buffered_applied, (unsigned long long)m.buffered_discarded,
              (unsigned long long)m.buffer_restarts);
  TB_CHECK(m.recovered > 0 && m.snapshots_too_old > 0 && m.buffered_applied > 0);
}

}  // namespace

int main(int argc, char** argv) {
  Verilated::commandArgs(argc, argv);
  bool quick = false;
  for (int i = 1; i < argc; ++i)
    if (std::strcmp(argv[i], "--quick") == 0) quick = true;
  std::printf("tb_omdc_recovery%s\n", quick ? " (quick)" : "");
  const std::size_t n = quick ? 30'000 : 300'000;
  {
    Cfg c;
    c.seed = 11;
    c.events = n;
    run("random, late join", c);
  }
  {
    Cfg c;
    c.seed = 22;
    c.events = n;
    c.late_join = false;
    c.ready = 1.0;
    run("random, no late join, always ready", c);
  }
  {
    Cfg c;
    c.seed = 33;
    c.events = n;
    c.gap = 0.003;   // long recoveries: the buffer fills
    c.ready = 0.3;
    c.pairs[1].valid = false;
    run("random, few gaps, pair 1 off", c);
  }
  {
    Cfg c;
    c.seed = 44;
    c.events = n;
    c.gap = 0.1;
    c.pairs[3] = {true, 7, 3};  // refresh channel 7 is also the unmanaged one
    run("random, many gaps", c);
  }
  if (g_failures) {
    std::printf("tb_omdc_recovery: %d FAILURE(S)\n", g_failures);
    return 1;
  }
  std::printf("tb_omdc_recovery: all checks passed\n");
  return 0;
}
