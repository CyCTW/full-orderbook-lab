#pragma once
// OMD-C packet decoding and per-channel A/B line arbitration.
//
// Arbitration follows spec 4.1/4.2 and Developer's Guide 5.2.2:
//   * Line A and B carry the same messages with the same sequence numbers in the
//     same order, but may frame them into packets differently, so arbitration
//     is per message: a packet that overlaps what was already processed is
//     processed from the first new message on.
//   * First come, first served; neither line is preferred.
//   * A packet ahead of the expected sequence number is held, not processed:
//     the other line may still deliver the missing messages (after a component
//     failover the two lines can be far apart in time). Only when nothing fills
//     the hole within `hold_ns` is a gap declared, reported to the visitor, and
//     the held packets processed. Messages after a hole are never applied
//     before it is resolved.
//   * Heartbeats (MsgCount 0) carry the sequence number of the previous message
//     on the channel, so a lost tail is detected even when the feed goes quiet.
//
// The caller assigns channel ids (one per A/B pair) and line ids; time is the
// receive timestamp (capture time offline, hardware timestamp live).
//
// The visitor receives typed messages with a MsgContext. Derive from
// NullVisitor and hide the callbacks you need; dispatch is static.

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

#include "obl/omdc/messages.hpp"

namespace obl::omdc {

enum class Source : std::uint8_t {
  Realtime,  // straight from line arbitration
  Snapshot,  // refresh snapshot content being applied (seq = the snapshot's LastSeqNum)
  Buffered,  // realtime message held during recovery, applied after the snapshot
};

struct MsgContext {
  std::uint32_t channel;
  std::uint32_t seq;        // sequence number of this message
  std::uint64_t send_time;  // packet SendTime
  std::uint64_t rx_ns;      // receive time of the packet that delivered it
  std::uint8_t line;        // line that delivered it
  Source source = Source::Realtime;
};

enum class GapCause : std::uint8_t {
  HoldTimeout,  // a later packet arrived and the hole was not filled in time
  Heartbeat,    // a heartbeat showed messages we never received
  Overflow,     // too many packets held
  EndOfInput,   // finish() with holes still open
};

struct NullVisitor {
  void on_sequence_reset(const MsgContext&, const SequenceReset&) {}
  void on_disaster_recovery(const MsgContext&, const DisasterRecoverySignal&) {}
  void on_refresh_complete(const MsgContext&, const RefreshComplete&) {}
  void on_security_definition(const MsgContext&, const SecurityDefinition&) {}
  void on_trading_session_status(const MsgContext&, const TradingSessionStatus&) {}
  void on_security_status(const MsgContext&, const SecurityStatus&) {}
  void on_add(const MsgContext&, const AddOrder&) {}
  void on_modify(const MsgContext&, const ModifyOrder&) {}
  void on_delete(const MsgContext&, const DeleteOrder&) {}
  void on_add_odd_lot(const MsgContext&, const AddOddLotOrder&) {}
  void on_delete_odd_lot(const MsgContext&, const DeleteOddLotOrder&) {}
  void on_trade(const MsgContext&, const Trade&) {}
  void on_trade_cancel(const MsgContext&, const TradeCancel&) {}
  void on_other(const MsgContext&, std::uint16_t /*type*/, const std::uint8_t* /*msg*/, std::uint16_t /*size*/) {}
  // Messages [first, last] of `channel` are lost (never applied).
  void on_gap(std::uint32_t /*channel*/, std::uint32_t /*first*/, std::uint32_t /*last*/, GapCause) {}
  // Recovery (SnapshotSync): drop everything known about the securities of a
  // real-time channel (a snapshot is about to be applied).
  void on_channel_clear(std::uint32_t /*channel*/) {}
  // Recovery: the channel's book is stale (live = false) / up to date again.
  void on_channel_state(std::uint32_t /*channel*/, bool /*live*/) {}
};

struct DecodeStats {
  std::uint64_t packets = 0;
  std::uint64_t heartbeats = 0;
  std::uint64_t messages = 0;           // dispatched (after arbitration)
  std::uint64_t malformed_packets = 0;  // structurally invalid; treated as lost
  std::uint64_t trailing_bytes = 0;     // packets with bytes after the last message
  std::uint64_t short_messages = 0;     // MsgSize below the spec size for its type (not dispatched)
  std::uint64_t bad_side = 0;           // order messages with Side not 0/1
  std::uint64_t duplicate_packets = 0;  // nothing new (usually the slower line)
  std::uint64_t partial_overlaps = 0;   // processed after skipping already-seen messages
  std::uint64_t held_packets = 0;       // arrived ahead of the expected sequence number
  std::uint64_t filled_holes = 0;       // holes closed by the other line while held
  std::uint64_t gaps = 0;
  std::uint64_t missing_messages = 0;
  std::uint64_t heartbeat_gaps = 0;     // gaps first evidenced by a heartbeat
  std::uint64_t resets = 0;             // Sequence Reset packets accepted
  std::uint64_t duplicate_resets = 0;
  std::uint64_t reset_plus_one = 0;     // first data after a reset numbered NewSeqNo + 1 (see on_packet)
  std::uint64_t late_joins = 0;         // channels synchronised on a data packet (no reset seen)
  std::uint64_t dropped_held = 0;       // held packets discarded by a reset
  std::array<std::uint64_t, 256> by_type{};

  void add(const DecodeStats& o) {
    packets += o.packets; heartbeats += o.heartbeats; messages += o.messages;
    malformed_packets += o.malformed_packets; trailing_bytes += o.trailing_bytes;
    short_messages += o.short_messages; bad_side += o.bad_side; duplicate_packets += o.duplicate_packets;
    partial_overlaps += o.partial_overlaps; held_packets += o.held_packets; filled_holes += o.filled_holes;
    gaps += o.gaps; missing_messages += o.missing_messages; heartbeat_gaps += o.heartbeat_gaps;
    resets += o.resets; duplicate_resets += o.duplicate_resets; reset_plus_one += o.reset_plus_one;
    late_joins += o.late_joins; dropped_held += o.dropped_held;
    for (std::size_t i = 0; i < by_type.size(); ++i) by_type[i] += o.by_type[i];
  }
};

// Checks the packet structure: header, PktSize, and that MsgCount messages of
// at least 4 bytes each fit inside PktSize. Returns false if invalid.
inline bool validate_packet(const std::uint8_t* data, std::size_t len, PacketHeader& h, bool& trailing) {
  trailing = false;
  if (len < kPacketHeaderSize) return false;
  h = decode_packet_header(data);
  if (h.pkt_size < kPacketHeaderSize || h.pkt_size > len) return false;
  const std::uint8_t* p = data + kPacketHeaderSize;
  const std::uint8_t* end = data + h.pkt_size;
  for (unsigned i = 0; i < h.msg_count; ++i) {
    if (end - p < static_cast<std::ptrdiff_t>(kMsgHeaderSize)) return false;
    const std::uint16_t size = load_le<std::uint16_t>(p);
    if (size < kMsgHeaderSize || size > end - p) return false;
    p += size;
  }
  trailing = p != end || len != h.pkt_size;
  return true;
}

// Offset of the Side field for order messages (0 = none).
inline constexpr std::size_t side_offset(std::uint16_t type) {
  switch (type) {
    case kAddOrder: return 24;
    case kModifyOrder: return 20;
    case kDeleteOrder: return 16;
    case kAddOddLotOrder: return 26;
    case kDeleteOddLotOrder: return 18;
    default: return 0;
  }
}

// Decodes and dispatches one message whose size is already validated
// (MsgSize >= min_msg_size(type)).
template <class Visitor>
void dispatch_one(const std::uint8_t* p, std::uint16_t size, std::uint16_t type, const MsgContext& ctx, Visitor& v) {
  switch (type) {
    case kAddOrder: v.on_add(ctx, decode_add_order(p)); break;
    case kModifyOrder: v.on_modify(ctx, decode_modify_order(p)); break;
    case kDeleteOrder: v.on_delete(ctx, decode_delete_order(p)); break;
    case kAddOddLotOrder: v.on_add_odd_lot(ctx, decode_add_odd_lot_order(p)); break;
    case kDeleteOddLotOrder: v.on_delete_odd_lot(ctx, decode_delete_odd_lot_order(p)); break;
    case kTrade: v.on_trade(ctx, decode_trade(p)); break;
    case kTradeCancel: v.on_trade_cancel(ctx, decode_trade_cancel(p)); break;
    case kSecurityDefinition: v.on_security_definition(ctx, decode_security_definition(p)); break;
    case kTradingSessionStatus: v.on_trading_session_status(ctx, decode_trading_session_status(p)); break;
    case kSecurityStatus: v.on_security_status(ctx, decode_security_status(p)); break;
    case kSequenceReset: v.on_sequence_reset(ctx, decode_sequence_reset(p)); break;
    case kDisasterRecoverySignal: v.on_disaster_recovery(ctx, decode_disaster_recovery_signal(p)); break;
    case kRefreshComplete: v.on_refresh_complete(ctx, decode_refresh_complete(p)); break;
    default: v.on_other(ctx, type, p, size); break;
  }
}

// Dispatches the messages of a validated packet, starting at message index `skip`.
// A visitor with `bool intercept(const MsgContext&, std::uint16_t type,
// const std::uint8_t* msg, std::uint16_t size)` sees every (size-checked)
// message first and takes it over by returning true (used by SnapshotSync to
// buffer messages during recovery).
template <class Visitor>
void dispatch_messages(const std::uint8_t* data, const PacketHeader& h, MsgContext ctx, unsigned skip, Visitor& v,
                       DecodeStats& st) {
  const std::uint8_t* p = data + kPacketHeaderSize;
  for (unsigned i = 0; i < h.msg_count; ++i) {
    const std::uint16_t size = load_le<std::uint16_t>(p);
    const std::uint16_t type = load_le<std::uint16_t>(p + 2);
    if (i >= skip) {
      ctx.seq = h.seq_num + i;
      ++st.messages;
      ++st.by_type[type < 256 ? type : 255];
      if (size < min_msg_size(type)) {
        ++st.short_messages;
      } else {
        if (const std::size_t so = side_offset(type); so && !valid_side(load_le<std::uint16_t>(p + so))) ++st.bad_side;
        bool taken = false;
        if constexpr (requires { v.intercept(ctx, type, p, size); }) taken = v.intercept(ctx, type, p, size);
        if (!taken) dispatch_one(p, size, type, ctx, v);
      }
    }
    p += size;
  }
}

struct ArbiterConfig {
  std::uint64_t hold_ns = 1'000'000;            // how long a hole may wait for the other line
  std::size_t max_held_packets = 8192;          // per channel (packets + heartbeat placeholders); beyond this the oldest hole is declared lost
  std::uint64_t reset_dedup_ns = 1'000'000'000; // a second Sequence Reset within this window is the other line's copy
};

class Arbiter {
 public:
  explicit Arbiter(ArbiterConfig cfg = {}) : cfg_(cfg) {}

  // Feeds one UDP payload received on `line` of `channel` at time `rx_ns`.
  template <class Visitor>
  void on_datagram(std::uint32_t channel, std::uint8_t line, std::uint64_t rx_ns, const std::uint8_t* data,
                   std::size_t len, Visitor& v) {
    now_ = std::max(now_, rx_ns);
    Channel& ch = channels_[channel];
    ch.id = channel;
    on_packet(ch, line, rx_ns, data, len, v);
    expire(now_, v);
  }

  // Advances time without a packet (e.g. from a timer); declares expired holes.
  template <class Visitor>
  void advance(std::uint64_t now_ns, Visitor& v) {
    now_ = std::max(now_, now_ns);
    expire(now_, v);
  }

  // End of input: every remaining hole is lost; held packets are then processed.
  template <class Visitor>
  void finish(Visitor& v) {
    for (auto& [id, ch] : channels_)
      while (!ch.held.empty()) declare_gap(ch, v, GapCause::EndOfInput);
  }

  const DecodeStats& stats() const { return st_; }

  struct ChannelInfo {
    std::uint32_t next_seq;  // next expected sequence number (0 = not synchronised)
    std::size_t held;
  };
  ChannelInfo channel_info(std::uint32_t channel) const {
    const auto it = channels_.find(channel);
    return it == channels_.end() ? ChannelInfo{0, 0} : ChannelInfo{it->second.next, it->second.held.size()};
  }

 private:
  struct Held {
    std::uint8_t count = 0;  // 0 = heartbeat placeholder (only marks how far the channel has got)
    std::uint8_t line = 0;
    std::uint64_t rx_ns = 0;
    std::vector<std::uint8_t> bytes;
  };

  struct Channel {
    std::uint32_t id = 0;
    std::uint32_t next = 0;  // next expected sequence number; 0 = not synchronised
    bool after_reset = false;
    bool have_reset = false;
    std::uint32_t reset_seq = 0;
    std::uint64_t reset_ns = 0;
    std::map<std::uint32_t, Held> held;  // keyed by the first sequence number
    std::uint64_t hole_since = 0;        // when the current hole became known
    bool hole_from_heartbeat = false;
  };

  template <class Visitor>
  void on_packet(Channel& ch, std::uint8_t line, std::uint64_t rx_ns, const std::uint8_t* data, std::size_t len,
                 Visitor& v) {
    ++st_.packets;
    PacketHeader h;
    bool trailing;
    if (!validate_packet(data, len, h, trailing)) {
      ++st_.malformed_packets;  // lost; the other line (or a gap) will cover it
      return;
    }
    if (trailing) ++st_.trailing_bytes;

    if (h.msg_count == 0) {
      ++st_.heartbeats;
      // SeqNum = last message sent on the channel. If that is at or beyond what
      // we expect, messages up to it exist that we have not seen (yet).
      if (ch.next != 0 && h.seq_num >= ch.next && h.seq_num != 0xFFFFFFFFu) {
        auto [it, inserted] = ch.held.try_emplace(h.seq_num + 1);
        if (inserted) {
          it->second.rx_ns = rx_ns;
          note_hole(ch, rx_ns, true);
          // Placeholders take a hold slot too (fixed-size tables in hardware).
          if (ch.held.size() > cfg_.max_held_packets) declare_gap(ch, v, GapCause::Overflow);
        }
      }
      return;
    }

    const MsgContext ctx{ch.id, h.seq_num, h.send_time, rx_ns, line};
    const std::uint8_t* first = data + kPacketHeaderSize;
    if (load_le<std::uint16_t>(first + 2) == kSequenceReset && load_le<std::uint16_t>(first) >= kSequenceResetSize) {
      const std::uint64_t since_reset = rx_ns > ch.reset_ns ? rx_ns - ch.reset_ns : 0;
      if (ch.have_reset && h.seq_num == ch.reset_seq && since_reset < cfg_.reset_dedup_ns) {
        ++st_.duplicate_resets;
        return;
      }
      ++st_.resets;
      st_.dropped_held += ch.held.size();
      ch.held.clear();
      ch.hole_since = 0;
      dispatch_messages(data, h, ctx, 0, v, st_);
      // The spec says: ignore the reset's own sequence number and expect NewSeqNo
      // next. The reset itself is also numbered 1, so whether the next message is
      // 1 or 2 is not spelled out; accept either (see reset_plus_one).
      const std::uint32_t new_seq = decode_sequence_reset(first).new_seq_no;
      ch.next = h.msg_count == 1 ? new_seq : h.seq_num + h.msg_count;
      ch.after_reset = h.msg_count == 1;
      ch.have_reset = true;
      ch.reset_seq = h.seq_num;
      ch.reset_ns = rx_ns;
      return;
    }

    if (ch.next == 0) {  // joined mid-stream (no Sequence Reset seen)
      ++st_.late_joins;
      ch.next = h.seq_num + h.msg_count;
      dispatch_messages(data, h, ctx, 0, v, st_);
      return;
    }

    if (ch.after_reset) {
      ch.after_reset = false;
      if (h.seq_num == ch.next + 1) {
        ++st_.reset_plus_one;
        ch.next = h.seq_num;
      }
    }

    const std::uint32_t last = h.seq_num + h.msg_count;  // one past the last message
    if (last <= ch.next) {
      ++st_.duplicate_packets;
      return;
    }
    if (h.seq_num <= ch.next) {
      const unsigned skip = ch.next - h.seq_num;
      if (skip) ++st_.partial_overlaps;
      dispatch_messages(data, h, ctx, skip, v, st_);
      ch.next = last;
      drain(ch, v, rx_ns);
      return;
    }

    // Ahead of the expected sequence number: hold it.
    ++st_.held_packets;
    auto [it, inserted] = ch.held.try_emplace(h.seq_num);
    Held& held = it->second;
    if (inserted || held.count < h.msg_count) {  // keep the copy that covers more
      held.count = h.msg_count;
      held.line = line;
      held.rx_ns = rx_ns;
      held.bytes.assign(data, data + h.pkt_size);
    }
    note_hole(ch, rx_ns, false);
    if (ch.held.size() > cfg_.max_held_packets) declare_gap(ch, v, GapCause::Overflow);
  }

  void note_hole(Channel& ch, std::uint64_t rx_ns, bool heartbeat) {
    if (ch.hole_since == 0) {
      ch.hole_since = rx_ns ? rx_ns : 1;
      ch.hole_from_heartbeat = heartbeat;
    }
  }

  // Processes held packets that are now contiguous with `next`.
  template <class Visitor>
  void drain(Channel& ch, Visitor& v, std::uint64_t now) {
    bool progressed = false;
    while (!ch.held.empty()) {
      auto it = ch.held.begin();
      if (it->first > ch.next) break;
      const std::uint32_t seq = it->first;
      Held h = std::move(it->second);
      ch.held.erase(it);
      progressed = true;
      if (h.count == 0) continue;  // heartbeat placeholder already reached
      const std::uint32_t last = seq + h.count;
      if (last <= ch.next) {
        ++st_.duplicate_packets;
        continue;
      }
      const PacketHeader ph = decode_packet_header(h.bytes.data());
      const unsigned skip = ch.next - seq;
      if (skip) ++st_.partial_overlaps;
      dispatch_messages(h.bytes.data(), ph, MsgContext{ch.id, seq, ph.send_time, h.rx_ns, h.line}, skip, v, st_);
      ch.next = last;
    }
    if (ch.held.empty()) {
      if (progressed && ch.hole_since) ++st_.filled_holes;
      ch.hole_since = 0;
    } else if (progressed) {
      // A new hole is now at the front; it has been known since its packet arrived.
      std::uint64_t since = now;
      for (const auto& [s, h] : ch.held) since = std::min(since, h.rx_ns);
      ch.hole_since = since ? since : 1;
      ch.hole_from_heartbeat = ch.held.begin()->second.count == 0;
    }
  }

  template <class Visitor>
  void declare_gap(Channel& ch, Visitor& v, GapCause cause) {
    const std::uint32_t first = ch.next;
    const std::uint32_t upto = ch.held.begin()->first;  // first sequence number we do have
    if (upto > first) {
      const GapCause c = cause == GapCause::HoldTimeout && ch.hole_from_heartbeat ? GapCause::Heartbeat : cause;
      ++st_.gaps;
      if (c == GapCause::Heartbeat) ++st_.heartbeat_gaps;
      st_.missing_messages += upto - first;
      v.on_gap(ch.id, first, upto - 1, c);
      ch.next = upto;
    }
    ch.hole_since = 0;
    drain(ch, v, now_);
  }

  template <class Visitor>
  void expire(std::uint64_t now, Visitor& v) {
    for (auto& [id, ch] : channels_)
      while (!ch.held.empty() && ch.hole_since && now - ch.hole_since >= cfg_.hold_ns)
        declare_gap(ch, v, GapCause::HoldTimeout);
  }

  ArbiterConfig cfg_;
  std::unordered_map<std::uint32_t, Channel> channels_;
  DecodeStats st_;
  std::uint64_t now_ = 0;
};

}  // namespace obl::omdc
