#pragma once
// Bit-accurate model of the FPGA refresh-recovery stage (plan section 6.3),
// between the front end's event stream and the book engine
// (hw/rtl/omdc_recovery.sv is checked against it). The rules are those of
// omdc::SnapshotSync (include/obl/omdc/recovery.hpp) with one structural
// difference: the snapshot is not collected, it is applied to the books as it
// arrives (the books are quiet meanwhile, see Op::Recovery in book_engine.hpp)
// and thrown away by a clear if it turns out unusable -- so only the
// real-time events need buffering, not the snapshot.
//
// Up to kMaxRefresh pairs (refresh channel R -> real-time channel C). Per C:
// live (initially), started, min_sync, collecting, and a buffer of up to
// `buffer` real-time order events. Events (front end ops, hw/rtl/omdc_pkg.sv):
//
// From a refresh channel R (C its real-time channel):
//   C live              ignored (refresh_ignored)
//   GAP / MALFORMED     a snapshot being collected is broken: collecting = 0
//   REFRESH_END         collecting: the snapshot ends; usable iff
//                         LastSeqNum (aux) >= min_sync and (buffer empty or
//                         first buffered seq <= LastSeqNum + 1);
//                       usable: the buffered events with seq > LastSeqNum go
//                         to the engine in order (the others are discarded),
//                         then RECOVERY live (seq = the last real-time seq
//                         applied, LastSeqNum if none), C is live again;
//                       otherwise (or not collecting): RECOVERY clear on C,
//                         collecting = 1 (the next snapshot starts here)
//   order events        collecting: to the engine with channel C
//   others              ignored
// DR Signal (not from a refresh channel): to the engine; then DRStatus 1:
//   every snapshot being collected is broken (the clear destroyed what was
//   applied); DRStatus 2: begin(C, 0) for every pair, in pair order.
// From a real-time channel C:
//   the first message (not a gap) is not a Sequence Reset: begin(C, 0)
//     (late join), then the event is handled as below
//   SEQ_RESET           to the engine; if recovering: buffer emptied, C live,
//                       RECOVERY live (seq = the reset's)
//   GAP / MALFORMED     live: to the engine, then begin(C, last lost);
//                       recovering: not forwarded (the books are quiet and
//                       will be rebuilt), buffer emptied, min_sync = max(
//                       min_sync, last lost)
//   order events        live: to the engine; recovering: buffered -- buffer
//                       full: emptied, min_sync = max(min_sync, its seq)
//   others              ignored
// Any other channel: to the engine.
// begin(C, m): if C is live, RECOVERY begin on C; C not live, buffer emptied,
// min_sync = m, collecting = 0.
// RECOVERY events carry the triggering event's seq and timestamp.

#include <array>
#include <cstdint>
#include <vector>

#include "obl/hwmodel/book_engine.hpp"

namespace obl::hwmodel {

inline constexpr int kMaxRefresh = 4;

struct RecoveryCounters {
  std::uint64_t late_joins = 0;
  std::uint64_t gaps = 0;               // recoveries started by a gap
  std::uint64_t drs = 0;                // recoveries started by DR status 2
  std::uint64_t recovered = 0;
  std::uint64_t snapshots_complete = 0;
  std::uint64_t snapshots_too_old = 0;
  std::uint64_t snapshots_broken = 0;
  std::uint64_t refresh_applied = 0;    // snapshot order events sent to the engine
  std::uint64_t refresh_ignored = 0;    // refresh events while live
  std::uint64_t buffered = 0;
  std::uint64_t buffered_applied = 0;
  std::uint64_t buffered_discarded = 0;
  std::uint64_t buffer_restarts = 0;
  bool operator==(const RecoveryCounters&) const = default;
};

class Recovery {
 public:
  explicit Recovery(std::size_t buffer = 4096, bool late_join = true) : cap_(buffer), late_join_(late_join) {}

  void set_refresh(int pair, std::uint32_t refresh_channel, std::uint32_t realtime_channel) {
    Pair& p = pairs_.at(static_cast<std::size_t>(pair));
    p = Pair{};
    p.valid = true;
    p.refresh = refresh_channel;
    p.rt = realtime_channel;
  }

  const RecoveryCounters& counters() const { return cnt_; }
  bool live(std::uint32_t realtime_channel) const {
    for (const Pair& p : pairs_)
      if (p.valid && p.rt == realtime_channel) return p.live;
    return true;
  }

  template <class Out>  // Out: void(const Event&), to the book engine
  void on_event(const Event& e, Out&& out) {
    if (Pair* p = by_refresh(e.ch)) {
      on_refresh(*p, e, out);
      return;
    }
    if (e.op == Op::Dr) {
      out(e);
      if (e.aux == 1)
        for (Pair& p : pairs_) p.collecting = false;
      if (e.aux == 2)
        for (Pair& p : pairs_)
          if (p.valid) {
            ++cnt_.drs;
            begin(p, 0, e, out);
          }
      return;
    }
    Pair* p = by_rt(e.ch);
    if (!p) {
      out(e);
      return;
    }
    const bool gap = e.op == Op::Gap || e.op == Op::Malformed;
    if (!p->started && !gap) {
      p->started = true;
      if (e.op != Op::SeqReset && late_join_) {
        ++cnt_.late_joins;
        begin(*p, 0, e, out);
      }
    }
    if (e.op == Op::SeqReset) {
      out(e);
      if (!p->live) {
        p->buf.clear();
        p->live = true;
        p->collecting = false;
        out(rec(*p, kRecLive, e.seq, e));
      }
    } else if (gap) {
      if (p->live) {
        out(e);
        ++cnt_.gaps;
        begin(*p, e.sec, e, out);
      } else {
        cnt_.buffered_discarded += p->buf.size();
        p->buf.clear();
        p->min_sync = std::max(p->min_sync, e.sec);
      }
    } else if (order_op(e.op)) {
      if (p->live) {
        out(e);
      } else if (p->buf.size() >= cap_) {
        ++cnt_.buffer_restarts;
        p->buf.clear();
        p->min_sync = std::max(p->min_sync, e.seq);
      } else {
        ++cnt_.buffered;
        p->buf.push_back(e);
      }
    }
  }

 private:
  struct Pair {
    bool valid = false;
    std::uint32_t refresh = 0, rt = 0;
    bool live = true;
    bool started = false;
    bool collecting = false;
    std::uint32_t min_sync = 0;
    std::vector<Event> buf;
  };

  static bool order_op(Op op) {
    return op == Op::Add || op == Op::Modify || op == Op::Delete || op == Op::AddOdd || op == Op::DeleteOdd;
  }

  Pair* by_refresh(std::uint32_t ch) {
    for (Pair& p : pairs_)
      if (p.valid && p.refresh == ch) return &p;
    return nullptr;
  }
  Pair* by_rt(std::uint32_t ch) {
    for (Pair& p : pairs_)
      if (p.valid && p.rt == ch) return &p;
    return nullptr;
  }

  static Event rec(const Pair& p, std::uint32_t what, std::uint32_t seq, const Event& cause) {
    Event r;
    r.op = Op::Recovery;
    r.ch = p.rt;
    r.aux = what;
    r.seq = seq;
    r.ts = cause.ts;
    return r;
  }

  template <class Out>
  void begin(Pair& p, std::uint32_t min_sync, const Event& cause, Out& out) {
    if (p.live) out(rec(p, kRecBegin, cause.seq, cause));
    p.live = false;
    p.started = true;
    p.buf.clear();
    p.min_sync = min_sync;
    p.collecting = false;
  }

  template <class Out>
  void on_refresh(Pair& p, const Event& e, Out& out) {
    if (p.live) {
      ++cnt_.refresh_ignored;
      return;
    }
    if (e.op == Op::Gap || e.op == Op::Malformed) {
      if (p.collecting) ++cnt_.snapshots_broken;
      p.collecting = false;
      return;
    }
    if (e.op == Op::RefreshEnd) {
      if (p.collecting) {
        ++cnt_.snapshots_complete;
        const std::uint32_t last = e.aux;
        if (last >= p.min_sync && (p.buf.empty() || p.buf.front().seq <= last + 1)) {
          std::uint32_t seq = last;
          for (const Event& b : p.buf) {
            if (b.seq <= last) {
              ++cnt_.buffered_discarded;
              continue;
            }
            out(b);
            seq = std::max(seq, b.seq);
            ++cnt_.buffered_applied;
          }
          p.buf.clear();
          p.live = true;
          p.collecting = false;
          ++cnt_.recovered;
          out(rec(p, kRecLive, seq, e));
          return;
        }
        ++cnt_.snapshots_too_old;
      }
      out(rec(p, kRecClear, e.seq, e));
      p.collecting = true;
      return;
    }
    if (p.collecting && order_op(e.op)) {
      Event x = e;
      x.ch = p.rt;
      out(x);
      ++cnt_.refresh_applied;
    }
  }

  std::size_t cap_;
  bool late_join_;
  std::array<Pair, kMaxRefresh> pairs_{};
  RecoveryCounters cnt_;
};

}  // namespace obl::hwmodel
