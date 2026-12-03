#pragma once
// Synthetic OMD-C Securities FullTick captures, translated from the XDP flow
// generator (obl::sim). Used by `obl_gen --format omdc` and the tests.
//
// XDP -> OMD-C translation keeps the resulting book identical, including queue
// order, under the OMD-C adapter's priority rule:
//   Add            -> Add Order (30)
//   Delete         -> Delete Order (32)
//   Modify         -> Modify Order (31) if the price is unchanged and priority is
//                     kept or the quantity grows; otherwise Delete + Add (re-queued)
//   Execution      -> Trade (50) + Modify (31, remaining qty) or Delete (32)
//   Replace        -> Delete (old id) + Add (new id)
//   SymbolClear    -> Delete for every live order of the symbol
//   SymbolMapping  -> Security Definition (11), SecurityCode = XDP symbol index
//   SequenceReset  -> Sequence Reset (100)
// Prices are rescaled to 3 decimals.
//
// Lines: line A gets one OMD packet per XDP packet; line B frames the same
// message stream differently (random split points, packets spanning A packet
// boundaries) -- or, with `b_same_framing`, sends A's packets as the exchange
// does -- arrives `skew_ns` later, and both lines can drop packets
// independently (recoverable from the other line) or together (a real gap).
//
// Refresh channel (enable_refresh): every `every` real-time messages the
// translator takes a snapshot of its own state -- the Security Definitions,
// then an Add Order per live order (per security, in queue order), then a
// Refresh Complete whose LastSeqNum is the last real-time sequence number sent.
// The snapshot is sent gradually, `msgs_per_batch` messages alongside each
// real-time batch, on its own pair of lines (line ids 2/3) with its own
// sequence numbers, as the refresh service does. finish() sends two more
// snapshots after the real-time stream ends so a receiver that is still
// recovering can complete.

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "obl/omdc/messages.hpp"
#include "obl/sim/generator.hpp"
#include "obl/xdp/decoder.hpp"

namespace obl::tools {

struct OmdcLineConfig {
  bool line_b = false;
  bool b_same_framing = false;    // line B repeats line A's packets (the real feed) instead of re-framing
  std::uint64_t skew_ns = 2'000;  // line B arrives this much later
  double drop_a = 0, drop_b = 0;  // per packet, independent
  double drop_both = 0;           // per A packet: its messages are lost on both lines
  std::uint64_t seed = 7;
  int first_line = 0;             // line ids passed to Out: first_line (A), first_line + 1 (B)
};

struct OmdcRefreshConfig {
  std::uint64_t every = 20'000;      // real-time messages between snapshots
  std::size_t msgs_per_batch = 64;   // refresh messages sent with each real-time batch
};

struct OmdcLineStats {
  std::uint64_t messages = 0;
  std::uint64_t packets_a = 0, packets_b = 0;
  std::uint64_t dropped_a = 0, dropped_b = 0;
  std::uint64_t lost_messages = 0;  // on neither line (set by finish())
};

// Out: packet(line, ts_ns, data, len), line first_line = A, first_line + 1 = B.
template <class Out>
class OmdcLines {
 public:
  OmdcLines(Out& out, OmdcLineConfig cfg) : out_(out), cfg_(cfg), rng_(cfg.seed) {}

  // One batch of messages (one source packet) sent at `ts`.
  void send(std::uint64_t ts, const std::vector<std::vector<std::uint8_t>>& msgs) {
    if (msgs.empty()) return;
    last_ts_ = ts;
    const std::uint32_t first = seq_;
    // Line A: pack in order, splitting only when a packet would overflow.
    std::size_t i = 0;
    while (i < msgs.size()) {
      const std::size_t start = i;
      std::size_t len = omdc::kPacketHeaderSize;
      while (i < msgs.size() && i - start < 255 && len + msgs[i].size() <= kMaxPayload) len += msgs[i++].size();
      if (i == start) throw std::runtime_error("message larger than a packet");
      const std::uint32_t seq = seq_ + static_cast<std::uint32_t>(start);
      const bool lost = cfg_.drop_both > 0 && rng_.chance(cfg_.drop_both);
      if (lost) lost_.push_back({seq, seq + static_cast<std::uint32_t>(i - start)});
      if (lost || (cfg_.drop_a > 0 && rng_.chance(cfg_.drop_a))) {
        ++st_.dropped_a;
      } else {
        emit(0, ts, seq, msgs, start, i);
        ++st_.packets_a;
      }
      if (cfg_.line_b && cfg_.b_same_framing) {
        if (lost || (cfg_.drop_b > 0 && rng_.chance(cfg_.drop_b))) {
          ++st_.dropped_b;
        } else {
          emit(1, ts + cfg_.skew_ns, seq, msgs, start, i);
          ++st_.packets_b;
        }
      }
    }
    if (cfg_.line_b && cfg_.b_same_framing) {
      seq_ += static_cast<std::uint32_t>(msgs.size());
      st_.messages += msgs.size();
      return;
    }
    for (std::size_t k = 0; k < msgs.size(); ++k) pending_.push_back({first + static_cast<std::uint32_t>(k), msgs[k]});
    seq_ += static_cast<std::uint32_t>(msgs.size());
    st_.messages += msgs.size();
    if (cfg_.line_b) flush_b(ts + cfg_.skew_ns, false);
  }

  // Ends the stream: flushes line B and sends a heartbeat on each line.
  void finish() {
    if (cfg_.line_b && !cfg_.b_same_framing) flush_b(last_ts_ + cfg_.skew_ns, true);
    st_.lost_messages = 0;
    for (std::uint32_t s = 1; s < seq_; ++s) st_.lost_messages += s >= sent_.size() || !sent_[s];
    std::uint8_t hb[omdc::kPacketHeaderSize];
    omdc::encode_packet_header(hb, {static_cast<std::uint16_t>(sizeof(hb)), 0, seq_ - 1, last_ts_ + 1'000'000});
    out_.packet(cfg_.first_line, last_ts_ + 1'000'000, hb, sizeof(hb));
    if (cfg_.line_b) out_.packet(cfg_.first_line + 1, last_ts_ + 1'000'000 + cfg_.skew_ns, hb, sizeof(hb));
  }

  // Stop dropping packets from now on.
  void stop_drops() { cfg_.drop_a = cfg_.drop_b = cfg_.drop_both = 0; }

  std::uint32_t next_seq() const { return seq_; }
  const OmdcLineStats& stats() const { return st_; }

 private:
  static constexpr std::size_t kMaxPayload = 1400;
  struct Pending {
    std::uint32_t seq;
    std::vector<std::uint8_t> bytes;
  };
  struct Range {
    std::uint32_t begin, end;
  };

  template <class Msgs>
  void emit(int line, std::uint64_t ts, std::uint32_t seq, const Msgs& msgs, std::size_t from, std::size_t to) {
    buf_.assign(omdc::kPacketHeaderSize, 0);
    for (std::size_t k = from; k < to; ++k) {
      const auto& b = bytes_of(msgs[k]);
      buf_.insert(buf_.end(), b.begin(), b.end());
    }
    omdc::encode_packet_header(buf_.data(), {static_cast<std::uint16_t>(buf_.size()),
                                             static_cast<std::uint8_t>(to - from), seq, ts / 1'000'000 * 1'000'000});
    out_.packet(cfg_.first_line + line, ts, buf_.data(), buf_.size());
    const std::uint32_t end = seq + static_cast<std::uint32_t>(to - from);
    if (sent_.size() < end) sent_.resize(end + (end >> 1), false);
    for (std::uint32_t s = seq; s < end; ++s) sent_[s] = true;
  }
  static const std::vector<std::uint8_t>& bytes_of(const std::vector<std::uint8_t>& b) { return b; }
  static const std::vector<std::uint8_t>& bytes_of(const Pending& p) { return p.bytes; }

  bool overlaps_lost(std::uint32_t b, std::uint32_t e) {
    while (!lost_.empty() && lost_.front().end <= (pending_.empty() ? seq_ : pending_.front().seq)) lost_.pop_front();
    for (const auto& r : lost_)
      if (b < r.end && r.begin < e) return true;
    return false;
  }

  // Line B: cut the pending messages at random points; sometimes keep the tail
  // to merge with the next batch so packets span line-A packet boundaries.
  void flush_b(std::uint64_t ts, bool all) {
    while (!pending_.empty()) {
      std::size_t n = 1 + rng_.below(6);
      if (n >= pending_.size()) {
        if (!all && rng_.chance(0.3)) return;
        n = pending_.size();
      }
      std::size_t len = omdc::kPacketHeaderSize, k = 0;
      while (k < n && k < 255 && len + pending_[k].bytes.size() <= kMaxPayload) len += pending_[k++].bytes.size();
      const std::uint32_t seq = pending_.front().seq;
      if (overlaps_lost(seq, seq + static_cast<std::uint32_t>(k)) || (cfg_.drop_b > 0 && rng_.chance(cfg_.drop_b))) {
        ++st_.dropped_b;
      } else {
        emit(1, ts, seq, pending_, 0, k);
        ++st_.packets_b;
      }
      pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(k));
    }
  }

  Out& out_;
  OmdcLineConfig cfg_;
  sim::Rng rng_;
  std::uint32_t seq_ = 1;
  std::uint64_t last_ts_ = 0;
  std::deque<Pending> pending_;
  std::deque<Range> lost_;
  std::vector<std::uint8_t> buf_;
  std::vector<bool> sent_;  // by sequence number: delivered on at least one line
  OmdcLineStats st_;
};

// Decodes XDP packets and re-emits their content as OMD-C messages.
template <class Lines>
class XdpToOmdc : public xdp::NullVisitor {
 public:
  explicit XdpToOmdc(Lines& lines) : lines_(lines) {}

  // Also publish snapshots on `refresh` (a second Lines with its own lines).
  void enable_refresh(Lines& refresh, OmdcRefreshConfig cfg) {
    refresh_ = &refresh;
    rcfg_ = cfg;
  }

  // Feed one XDP packet (as produced by sim::PacketBuilder).
  void packet(std::uint64_t ts, const std::uint8_t* data, std::size_t len) {
    ts_ = ts;
    xdp::decode_messages(data, len, *this, xdp_stats_);
    lines_.send(ts, batch_);
    since_snapshot_ += batch_.size();
    batch_.clear();
    if (!refresh_) return;
    if (snapshot_.empty() && since_snapshot_ >= rcfg_.every) {
      take_snapshot();
      since_snapshot_ = 0;
    }
    send_refresh(ts + 500, rcfg_.msgs_per_batch);
  }

  // Ends both streams (real-time heartbeat; then, with a refresh channel, the
  // rest of the current snapshot and two complete ones, sent without drops).
  void finish() {
    lines_.finish();
    if (!refresh_) return;
    send_refresh(ts_ + 4'000'000, snapshot_.size());
    refresh_->stop_drops();
    for (std::uint64_t k = 0; k < 2; ++k) {
      take_snapshot();
      send_refresh(ts_ + 5'000'000 + k * 1'000'000, snapshot_.size());
    }
    refresh_->finish();
  }

  std::uint64_t snapshots() const { return snapshots_; }

  void on_sequence_reset(const xdp::SequenceNumberReset&) { put(omdc::SequenceReset{1}); }

  void on_symbol_mapping(const xdp::SymbolIndexMapping& m) {
    scale_[m.symbol_index] = m.price_scale_code;
    omdc::SecurityDefinition d{};
    d.security_code = m.symbol_index;
    std::memcpy(d.market_code, "MAIN", 4);
    std::memset(d.isin, ' ', sizeof(d.isin));
    std::memcpy(d.instrument_type, "EQTY", 4);
    d.product_type = 1;
    // Synthetic prices sit on a uniform HK$0.01 grid, which is not one of the
    // exchange's spread tables: use a code no table is loaded for.
    d.spread_table_code[0] = '0';
    d.spread_table_code[1] = '0';
    std::memset(d.short_name, ' ', sizeof(d.short_name));
    std::memcpy(d.short_name, m.symbol, std::min(sizeof(m.symbol), sizeof(d.short_name)));
    for (char& c : d.short_name)
      if (c == '\0') c = ' ';
    std::memcpy(d.currency, "HKD", 3);
    d.lot_size = m.lot_size;
    d.previous_closing_price = px(m.symbol_index, m.prev_close_price);
    d.vcm_flag = d.short_sell_flag = d.cas_flag = d.pos_flag = 'N';
    put(d);
    secdefs_[m.symbol_index] = batch_.back();
  }

  void on_add(const xdp::AddOrder& m) {
    add(m.symbol_index, m.order_id, m.side, px(m.symbol_index, m.price), m.volume);
  }

  void on_delete(const xdp::DeleteOrder& m) { del(m.symbol_index, m.order_id); }

  void on_modify(const xdp::ModifyOrder& m) {
    const auto it = live_.find({m.symbol_index, m.order_id});
    if (it == live_.end()) return;
    const std::int32_t price = px(m.symbol_index, m.price);
    const Live o = it->second;
    if (price == o.price && m.volume > 0 && (m.position_change == 0 || m.volume > o.qty)) {
      put(omdc::ModifyOrder{m.symbol_index, m.order_id, m.volume, omdc::encode_side(o.side), 0});
      if (m.volume > o.qty) it->second.time = ++clock_;  // the receiver re-queues it
      it->second.qty = m.volume;
    } else {
      del(m.symbol_index, m.order_id);
      if (m.volume > 0) add(m.symbol_index, m.order_id, o.side, price, m.volume);
    }
  }

  void on_execution(const xdp::OrderExecution& m) {
    const auto it = live_.find({m.symbol_index, m.order_id});
    if (it == live_.end()) return;
    put(omdc::Trade{m.symbol_index, ++trade_id_, px(m.symbol_index, m.price), m.volume, 0, ts_});
    if (m.volume >= it->second.qty) {
      del(m.symbol_index, m.order_id);
    } else {
      it->second.qty -= m.volume;
      put(omdc::ModifyOrder{m.symbol_index, m.order_id, it->second.qty, omdc::encode_side(it->second.side), 0});
    }
  }

  void on_replace(const xdp::ReplaceOrder& m) {
    const auto it = live_.find({m.symbol_index, m.order_id});
    if (it == live_.end()) return;
    const Side side = m.side_present ? m.side : it->second.side;
    del(m.symbol_index, m.order_id);
    add(m.symbol_index, m.new_order_id, side, px(m.symbol_index, m.price), m.volume);
  }

  void on_symbol_clear(const xdp::SymbolClear& m) {
    std::vector<OrderId> ids;
    for (const auto& [k, o] : live_)
      if (k.sym == m.symbol_index) ids.push_back(k.id);
    for (const OrderId id : ids) del(m.symbol_index, id);
  }

 private:
  struct Key {
    std::uint32_t sym;
    OrderId id;
    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    std::size_t operator()(const Key& k) const { return mix64(k.id ^ (std::uint64_t(k.sym) << 40)); }
  };
  struct Live {
    Side side;
    std::int32_t price;
    std::uint32_t qty;
    std::uint64_t time;  // queue priority: orders of a level are queued by this
  };

  std::int32_t px(std::uint32_t sym, std::uint64_t raw) const {
    const auto it = scale_.find(sym);
    int scale = it == scale_.end() ? 4 : it->second;
    std::uint64_t v = raw;
    for (; scale > 3; --scale) v /= 10;
    for (; scale < 3; ++scale) v *= 10;
    return static_cast<std::int32_t>(v);
  }

  template <class M>
  void put(const M& m) {
    std::vector<std::uint8_t> b(omdc::kSecurityDefinitionSize);
    b.resize(omdc::encode(b.data(), m));
    batch_.push_back(std::move(b));
  }

  void add(std::uint32_t sym, OrderId id, Side side, std::int32_t price, std::uint32_t qty) {
    live_[{sym, id}] = {side, price, qty, ++clock_};
    put(omdc::AddOrder{sym, id, price, qty, omdc::encode_side(side), '2', 0});
  }

  void del(std::uint32_t sym, OrderId id) {
    const auto it = live_.find({sym, id});
    if (it == live_.end()) return;
    put(omdc::DeleteOrder{sym, id, omdc::encode_side(it->second.side)});
    live_.erase(it);
  }

  // Snapshot of the current state, consistent with the last real-time message sent.
  void take_snapshot() {
    ++snapshots_;
    for (const auto& [sym, bytes] : secdefs_) snapshot_.push_back(bytes);
    struct Item {
      std::uint32_t sym;
      std::uint64_t time;
      OrderId id;
      Live o;
    };
    std::vector<Item> items;
    items.reserve(live_.size());
    for (const auto& [k, o] : live_) items.push_back({k.sym, o.time, k.id, o});
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) { return a.sym != b.sym ? a.sym < b.sym : a.time < b.time; });
    std::uint8_t tmp[omdc::kAddOrderSize];
    for (const Item& i : items) {
      const std::size_t n = omdc::encode(
          tmp, omdc::AddOrder{i.sym, i.id, i.o.price, i.o.qty, omdc::encode_side(i.o.side), '2', 0});
      snapshot_.emplace_back(tmp, tmp + n);
    }
    std::uint8_t rc[omdc::kRefreshCompleteSize];
    const std::size_t n = omdc::encode(rc, omdc::RefreshComplete{lines_.next_seq() - 1});
    snapshot_.emplace_back(rc, rc + n);
  }

  void send_refresh(std::uint64_t ts, std::size_t n) {
    n = std::min(n, snapshot_.size());
    if (n == 0) return;
    chunk_.assign(std::make_move_iterator(snapshot_.begin()),
                  std::make_move_iterator(snapshot_.begin() + static_cast<std::ptrdiff_t>(n)));
    snapshot_.erase(snapshot_.begin(), snapshot_.begin() + static_cast<std::ptrdiff_t>(n));
    refresh_->send(ts, chunk_);
  }

  Lines& lines_;
  Lines* refresh_ = nullptr;
  OmdcRefreshConfig rcfg_;
  std::uint64_t since_snapshot_ = 0;
  std::uint64_t snapshots_ = 0;
  std::uint64_t clock_ = 0;
  std::map<std::uint32_t, std::vector<std::uint8_t>> secdefs_;
  std::deque<std::vector<std::uint8_t>> snapshot_;  // queued refresh messages
  std::vector<std::vector<std::uint8_t>> chunk_;
  std::vector<std::vector<std::uint8_t>> batch_;
  std::unordered_map<Key, Live, KeyHash> live_;
  std::unordered_map<std::uint32_t, int> scale_;
  std::uint32_t trade_id_ = 0;
  std::uint64_t ts_ = 0;
  xdp::DecodeStats xdp_stats_;
};

}  // namespace obl::tools
