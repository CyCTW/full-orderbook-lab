#pragma once
// Refresh-service recovery for OMD-C real-time channels (spec 4.4).
//
// SnapshotSync sits between the Arbiter and the book visitor. Both the
// real-time channels and their refresh channels are fed through the same
// Arbiter (each refresh channel is arbitrated on its own sequence numbers);
// SnapshotSync is told which refresh channel belongs to which real-time
// channel.
//
// A real-time channel that has a refresh channel goes into recovery when
//   * it is joined mid-stream (its first message is not a Sequence Reset),
//   * a gap is declared on it (the retransmission service is not modelled), or
//   * a DR Signal with DRStatus 2 (site failover completed) arrives.
// While recovering, its messages are buffered instead of applied, and the
// refresh channel is followed as the spec prescribes: discard until a Refresh
// Complete, collect messages until the next Refresh Complete, whose LastSeqNum
// is the real-time sequence number the snapshot is synchronised with. The
// snapshot is applied only if it leaves no hole:
//   * LastSeqNum must not be older than the end of any gap seen, and
//   * the buffered messages must start at or before LastSeqNum + 1.
// Otherwise it is skipped and the next snapshot is used. Applying = the inner
// visitor gets on_channel_clear(channel), the snapshot's messages (with the
// real-time channel id and Source::Snapshot), then the buffered messages with
// a sequence number > LastSeqNum (Source::Buffered); after that the channel is
// live again. A gap on the refresh channel in the middle of a snapshot
// invalidates that snapshot (refresh channels cannot be retransmitted).
//
// Channels without a refresh channel pass straight through.

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "obl/omdc/decoder.hpp"

namespace obl::omdc {

struct RecoveryConfig {
  bool recover_on_late_join = true;
  bool recover_on_gap = true;
  // The spec asks for a refresh after every Sequence Reset; at start of day the
  // reset precedes all data, so by default a reset only clears the channel.
  bool refresh_after_reset = false;
  std::size_t max_buffered = 50'000'000;  // per channel; beyond this the buffer restarts
};

struct RecoveryStats {
  std::uint64_t recoveries_late_join = 0;
  std::uint64_t recoveries_gap = 0;
  std::uint64_t recoveries_dr = 0;
  std::uint64_t recoveries_reset = 0;
  std::uint64_t recovered = 0;
  std::uint64_t snapshots_complete = 0;  // collected from Refresh Complete to Refresh Complete
  std::uint64_t snapshots_too_old = 0;   // would leave a hole; skipped
  std::uint64_t snapshots_broken = 0;    // refresh channel gap inside the snapshot
  std::uint64_t refresh_gap_messages = 0;  // lost on refresh channels
  std::uint64_t snapshot_messages = 0;   // applied from snapshots
  std::uint64_t buffered_applied = 0;
  std::uint64_t buffered_discarded = 0;  // already covered by the snapshot (seq <= LastSeqNum)
  std::uint64_t buffer_restarts = 0;     // max_buffered exceeded
  std::uint64_t refresh_ignored = 0;     // refresh messages while live
  std::uint64_t still_recovering = 0;    // at finish()
  std::uint64_t pending_at_end = 0;      // buffered, never applied (at finish())
};

template <class Inner>
class SnapshotSync : public NullVisitor {
 public:
  explicit SnapshotSync(Inner& inner, RecoveryConfig cfg = {}) : inner_(inner), cfg_(cfg) {}

  void add_refresh_channel(std::uint32_t refresh_channel, std::uint32_t realtime_channel) {
    refresh_of_[refresh_channel] = realtime_channel;
    channels_[realtime_channel].has_refresh = true;
  }

  bool is_live(std::uint32_t realtime_channel) const {
    const auto it = channels_.find(realtime_channel);
    return it == channels_.end() || it->second.live;
  }

  bool intercept(const MsgContext& c, std::uint16_t type, const std::uint8_t* p, std::uint16_t size) {
    if (const auto it = refresh_of_.find(c.channel); it != refresh_of_.end()) {
      on_refresh(it->second, c, type, p, size);
      return true;
    }
    Channel& ch = channels_[c.channel];
    if (!ch.started) {
      ch.started = true;
      if (type != kSequenceReset && ch.has_refresh && cfg_.recover_on_late_join) {
        ++st_.recoveries_late_join;
        begin(c.channel, ch, 0);
      }
    }
    if (type == kSequenceReset) {
      dispatch_one(p, size, type, c, inner_);
      if (ch.has_refresh && cfg_.refresh_after_reset) {
        ++st_.recoveries_reset;
        begin(c.channel, ch, 0);
      } else if (!ch.live) {
        ch.buffer.clear();  // everything before the reset is void
        set_live(c.channel, ch);
      }
      return true;
    }
    if (type == kDisasterRecoverySignal) {
      dispatch_one(p, size, type, c, inner_);
      if (decode_disaster_recovery_signal(p).dr_status == 2)
        for (auto& [id, other] : channels_)
          if (other.has_refresh) {
            ++st_.recoveries_dr;
            begin(id, other, 0);
          }
      return true;
    }
    if (ch.live) {
      dispatch_one(p, size, type, c, inner_);
      return true;
    }
    if (ch.buffer.size() >= cfg_.max_buffered) {
      ++st_.buffer_restarts;
      ch.buffer.clear();
      ch.min_sync = std::max(ch.min_sync, c.seq);  // the snapshot must cover this message too
      return true;
    }
    Msg& m = ch.buffer.emplace_back();
    m.ctx = c;
    m.ctx.source = Source::Buffered;
    m.type = type;
    m.bytes.assign(p, p + size);
    return true;
  }

  void on_gap(std::uint32_t channel, std::uint32_t first, std::uint32_t last, GapCause cause) {
    if (const auto it = refresh_of_.find(channel); it != refresh_of_.end()) {
      st_.refresh_gap_messages += last - first + 1;
      Channel& ch = channels_[it->second];
      if (ch.refresh == RefreshState::Collecting) {
        ++st_.snapshots_broken;
        ch.snapshot.clear();
        ch.refresh = RefreshState::WaitStart;
      }
      return;
    }
    inner_.on_gap(channel, first, last, cause);
    Channel& ch = channels_[channel];
    if (!ch.has_refresh || !cfg_.recover_on_gap) return;
    if (ch.live) {
      ++st_.recoveries_gap;
      begin(channel, ch, last);
    } else {
      // Everything buffered so far precedes the hole; the snapshot must be newer.
      st_.buffered_discarded += ch.buffer.size();
      ch.buffer.clear();
      ch.min_sync = std::max(ch.min_sync, last);
    }
  }

  // End of input: report what never recovered.
  void finish() {
    for (const auto& [id, ch] : channels_)
      if (!ch.live) {
        ++st_.still_recovering;
        st_.pending_at_end += ch.buffer.size();
      }
  }

  const RecoveryStats& stats() const { return st_; }

 private:
  enum class RefreshState : std::uint8_t { WaitStart, Collecting };

  struct Msg {
    MsgContext ctx;
    std::uint16_t type;
    std::vector<std::uint8_t> bytes;
  };

  struct Channel {
    bool has_refresh = false;
    bool started = false;
    bool live = true;
    std::uint32_t min_sync = 0;  // a usable snapshot needs LastSeqNum >= this
    std::vector<Msg> buffer;     // real-time messages held during recovery
    RefreshState refresh = RefreshState::WaitStart;
    std::vector<Msg> snapshot;   // refresh messages since the last Refresh Complete
  };

  void begin(std::uint32_t id, Channel& ch, std::uint32_t min_sync) {
    if (ch.live) inner_.on_channel_state(id, false);
    ch.live = false;
    ch.buffer.clear();
    ch.min_sync = min_sync;
    ch.refresh = RefreshState::WaitStart;
    ch.snapshot.clear();
  }

  void set_live(std::uint32_t id, Channel& ch) {
    ch.live = true;
    ch.refresh = RefreshState::WaitStart;
    ch.snapshot.clear();
    inner_.on_channel_state(id, true);
  }

  void on_refresh(std::uint32_t rt, const MsgContext& c, std::uint16_t type, const std::uint8_t* p,
                  std::uint16_t size) {
    Channel& ch = channels_[rt];
    if (ch.live) {
      ++st_.refresh_ignored;
      return;
    }
    if (type == kRefreshComplete) {
      if (ch.refresh == RefreshState::Collecting) try_apply(rt, ch, decode_refresh_complete(p).last_seq_num);
      if (!ch.live) {  // not applied: the next snapshot starts here
        ch.snapshot.clear();
        ch.refresh = RefreshState::Collecting;
      }
      return;
    }
    if (ch.refresh != RefreshState::Collecting) return;
    Msg& m = ch.snapshot.emplace_back();
    m.ctx = c;
    m.ctx.channel = rt;
    m.ctx.source = Source::Snapshot;
    m.type = type;
    m.bytes.assign(p, p + size);
  }

  void try_apply(std::uint32_t rt, Channel& ch, std::uint32_t last_seq) {
    ++st_.snapshots_complete;
    if (last_seq < ch.min_sync || (!ch.buffer.empty() && ch.buffer.front().ctx.seq > last_seq + 1)) {
      ++st_.snapshots_too_old;
      return;
    }
    inner_.on_channel_clear(rt);
    for (Msg& m : ch.snapshot) {
      m.ctx.seq = last_seq;
      dispatch_one(m.bytes.data(), static_cast<std::uint16_t>(m.bytes.size()), m.type, m.ctx, inner_);
    }
    st_.snapshot_messages += ch.snapshot.size();
    for (const Msg& m : ch.buffer) {
      if (m.ctx.seq <= last_seq) {
        ++st_.buffered_discarded;
        continue;
      }
      dispatch_one(m.bytes.data(), static_cast<std::uint16_t>(m.bytes.size()), m.type, m.ctx, inner_);
      ++st_.buffered_applied;
    }
    ch.buffer.clear();
    ++st_.recovered;
    set_live(rt, ch);
  }

  Inner& inner_;
  RecoveryConfig cfg_;
  std::unordered_map<std::uint32_t, std::uint32_t> refresh_of_;  // refresh channel -> real-time channel
  std::unordered_map<std::uint32_t, Channel> channels_;          // real-time channels
  RecoveryStats st_;
};

}  // namespace obl::omdc
