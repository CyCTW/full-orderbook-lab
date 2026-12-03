#pragma once
// Routes decoded OMD-C Securities FullTick messages into a book (L3Book,
// aggregate books, anything with the add/modify/remove/clear_symbol API).
//
// Mapping of OMD-C semantics onto the book interface:
//   * Book key: SecurityCode for the board-lot book; odd-lot orders (33/34, a
//     separate book per security, spec 5) use SecurityCode + kOddLotOffset.
//   * Modify Order (31) carries only the new absolute quantity: the price comes
//     from the resting order. Priority: kept when the quantity does not grow,
//     lost when it grows (exchange amendment rule; OrderBookPosition is always 0
//     for securities so the feed cannot confirm it -- see `modify_increase`).
//   * Trade (50) has no OrderId and does not touch the book; the resulting book
//     changes arrive as Modify / Delete Order. `trades` is counted only.
//   * Sequence Reset clears every security seen on that channel; DR Signal 1
//     clears everything. Under SnapshotSync (recovery.hpp) on_channel_clear
//     clears the channel's books before a refresh snapshot is replayed.
//
// The adapter also keeps the security reference data and checks a few feed
// invariants (side on Modify/Delete matches the resting order, prices on the
// spread grid) that a version or layout mismatch would break.

#include <map>
#include <string>
#include <vector>

#include "obl/omdc/decoder.hpp"
#include "obl/omdc/spread_table.hpp"

namespace obl::omdc {

inline constexpr SymbolId kOddLotOffset = 100'000;  // SecurityCode is 1..99999
inline constexpr SymbolId kMaxSymbols = 2 * kOddLotOffset;

struct SecurityInfo {
  bool defined = false;
  int spread_table = 0;
  std::uint32_t lot_size = 0;
  std::int32_t previous_close = 0;
  std::uint32_t channel = 0;
  std::string name;
};

// How the uniform book tick (used by tick-indexed level containers) is chosen.
enum class TickPolicy {
  Spread,  // spread at the previous close from the security's spread table; fallback_tick if unknown
  Fixed,   // always fallback_tick
  None,    // never call set_tick
};

struct AdapterConfig {
  TickPolicy tick = TickPolicy::Spread;
  Price fallback_tick = 10;  // HK$0.01
  bool odd_lot = true;       // build odd-lot books from 33/34
  std::map<int, SpreadTable> spread_tables = {{1, part_a_pre_2025()}};
};

struct AdapterStats {
  std::uint64_t security_definitions = 0;
  std::uint64_t market_orders = 0;    // OrderType '1' or price 0 (spec: market order price is 0)
  std::uint64_t modify_increase = 0;  // quantity grew (treated as losing priority)
  std::uint64_t modify_to_zero = 0;
  std::uint64_t side_mismatch = 0;    // Modify/Delete side differs from the resting order
  std::uint64_t off_grid_price = 0;   // add price not on the security's spread table
  std::uint64_t nonzero_position = 0; // OrderBookPosition != 0 (spec says always 0 for securities)
  std::uint64_t trades = 0;
  std::uint64_t trade_cancels = 0;
  std::uint64_t channel_clears = 0;   // Sequence Reset
  std::uint64_t dr_clears = 0;
  std::uint64_t gaps = 0;
  std::uint64_t recoveries = 0;       // channel went into refresh recovery (SnapshotSync)
  std::uint64_t recovery_clears = 0;  // channel cleared before a snapshot was applied
};

template <class Book>
class BookAdapter : public NullVisitor {
 public:
  explicit BookAdapter(Book& book, AdapterConfig cfg = {}) : book_(book), cfg_(std::move(cfg)) {
    securities_.resize(kOddLotOffset);
    channel_of_.assign(kMaxSymbols, kNoChannel);
  }

  void on_security_definition(const MsgContext& c, const SecurityDefinition& m) {
    ++st_.security_definitions;
    if (m.security_code == 0 || m.security_code >= kOddLotOffset) return;
    SecurityInfo& s = securities_[m.security_code];
    s.defined = true;
    s.spread_table = m.spread_table();
    s.lot_size = m.lot_size;
    s.previous_close = m.previous_closing_price;
    s.channel = c.channel;
    s.name = std::string(m.name());
    if (cfg_.tick == TickPolicy::None) return;
    Price tick = cfg_.fallback_tick;
    if (cfg_.tick == TickPolicy::Spread) {
      if (const SpreadTable* t = table(s.spread_table); t && s.previous_close > 0)
        if (const auto step = t->step_at(s.previous_close)) tick = step;
    }
    book_.set_tick(m.security_code, tick);
    if (cfg_.odd_lot) book_.set_tick(m.security_code + kOddLotOffset, tick);
  }

  void on_add(const MsgContext& c, const AddOrder& m) {
    if (m.order_type == '1' || m.price == 0) ++st_.market_orders;
    if (m.order_book_position != 0) ++st_.nonzero_position;
    check_grid(m.security_code, m.price);
    add(c, m.security_code, m.order_id, m.side(), m.price, m.quantity);
  }

  void on_modify(const MsgContext& c, const ModifyOrder& m) {
    if (m.order_book_position != 0) ++st_.nonzero_position;
    modify(c, m.security_code, m.order_id, m.side(), m.quantity);
  }

  void on_delete(const MsgContext& c, const DeleteOrder& m) { remove(c, m.security_code, m.order_id, m.side()); }

  void on_add_odd_lot(const MsgContext& c, const AddOddLotOrder& m) {
    if (!cfg_.odd_lot) return;
    add(c, m.security_code + kOddLotOffset, m.order_id, m.side(), m.price, m.quantity);
  }

  void on_delete_odd_lot(const MsgContext& c, const DeleteOddLotOrder& m) {
    if (!cfg_.odd_lot) return;
    remove(c, m.security_code + kOddLotOffset, m.order_id, m.side());
  }

  void on_trade(const MsgContext&, const Trade&) { ++st_.trades; }
  void on_trade_cancel(const MsgContext&, const TradeCancel&) { ++st_.trade_cancels; }

  void on_sequence_reset(const MsgContext& c, const SequenceReset&) {
    ++st_.channel_clears;
    clear_channel(c.channel);
    for (auto& s : securities_)
      if (s.defined && s.channel == c.channel) s = SecurityInfo{};
  }

  // Recovery (SnapshotSync) is about to replay a refresh snapshot of `channel`:
  // drop its order books. Reference data stays; the snapshot re-sends it.
  void on_channel_clear(std::uint32_t channel) {
    ++st_.recovery_clears;
    clear_channel(channel);
  }

  void on_channel_state(std::uint32_t, bool live) {
    if (!live) ++st_.recoveries;
  }

  void on_disaster_recovery(const MsgContext&, const DisasterRecoverySignal& m) {
    if (m.dr_status != 1) return;
    ++st_.dr_clears;
    for (SymbolId s = 0; s < kMaxSymbols; ++s)
      if (channel_of_[s] != kNoChannel) {
        book_.clear_symbol(s);
        channel_of_[s] = kNoChannel;
      }
  }

  void on_gap(std::uint32_t, std::uint32_t, std::uint32_t, GapCause) { ++st_.gaps; }

  const AdapterStats& stats() const { return st_; }
  const SecurityInfo& security(std::uint32_t code) const { return securities_[code % kOddLotOffset]; }
  const SpreadTable* table(int code) const {
    const auto it = cfg_.spread_tables.find(code);
    return it == cfg_.spread_tables.end() ? nullptr : &it->second;
  }

 protected:
  Book& book_;

 private:
  static constexpr std::uint32_t kNoChannel = 0xFFFFFFFFu;

  void clear_channel(std::uint32_t channel) {
    for (SymbolId s = 0; s < kMaxSymbols; ++s)
      if (channel_of_[s] == channel) {
        book_.clear_symbol(s);
        channel_of_[s] = kNoChannel;
      }
  }

  void touch(const MsgContext& c, SymbolId sym) {
    if (sym < kMaxSymbols) channel_of_[sym] = c.channel;
  }

  void check_grid(std::uint32_t code, std::int32_t price) {
    if (price == 0 || code >= kOddLotOffset) return;
    const SecurityInfo& s = securities_[code];
    if (!s.defined) return;
    if (const SpreadTable* t = table(s.spread_table); t && !t->index_of(price)) ++st_.off_grid_price;
  }

  void add(const MsgContext& c, SymbolId sym, OrderId id, Side side, std::int32_t price, std::uint32_t qty) {
    touch(c, sym);
    book_.add(sym, id, side, price, qty);
  }

  void modify(const MsgContext& c, SymbolId sym, OrderId id, Side side, std::uint32_t qty) {
    touch(c, sym);
    const auto* o = book_.find_order(sym, id);
    if (!o) {
      book_.modify(sym, id, 0, qty, true);  // counts the unknown order
      return;
    }
    if (o->side() != side) ++st_.side_mismatch;
    if (qty == 0) ++st_.modify_to_zero;
    const bool grows = qty > o->qty;
    if (grows) ++st_.modify_increase;
    book_.modify(sym, id, o->price, qty, !grows);
  }

  void remove(const MsgContext& c, SymbolId sym, OrderId id, Side side) {
    touch(c, sym);
    if (const auto* o = book_.find_order(sym, id); o && o->side() != side) ++st_.side_mismatch;
    book_.remove(sym, id);
  }

  AdapterConfig cfg_;
  AdapterStats st_;
  std::vector<SecurityInfo> securities_;
  std::vector<std::uint32_t> channel_of_;
};

}  // namespace obl::omdc
