#pragma once
// OMD-C visitor that records feed-neutral book events (for obl_bench, which
// times the data structures on a pre-decoded event array).
//
// Modify Order carries no price, but book::Event::Modify needs one, so the
// recorder keeps a shadow (symbol, order id) -> (price, quantity) map. The
// symbol/tick/priority conventions are the same as BookAdapter's.

#include <unordered_map>
#include <vector>

#include "obl/book/events.hpp"
#include "obl/omdc/book_adapter.hpp"

namespace obl::omdc {

class EventRecorder : public NullVisitor {
 public:
  using Event = book::Event;
  using T = book::EventType;

  explicit EventRecorder(std::vector<Event>& out, AdapterConfig cfg = {}) : out_(out), cfg_(std::move(cfg)) {}

  void on_security_definition(const MsgContext&, const SecurityDefinition& m) {
    if (cfg_.tick == TickPolicy::None || m.security_code == 0 || m.security_code >= kOddLotOffset) return;
    Price tick = cfg_.fallback_tick;
    if (cfg_.tick == TickPolicy::Spread) {
      const auto it = cfg_.spread_tables.find(m.spread_table());
      if (it != cfg_.spread_tables.end() && m.previous_closing_price > 0)
        if (const auto step = it->second.step_at(m.previous_closing_price)) tick = step;
    }
    out_.push_back({T::SetTick, Side::Buy, false, true, m.security_code, 0, 0, tick, 0});
    if (cfg_.odd_lot) out_.push_back({T::SetTick, Side::Buy, false, true, m.security_code + kOddLotOffset, 0, 0, tick, 0});
  }

  void on_add(const MsgContext& c, const AddOrder& m) {
    note_channel(c, m.security_code);
    add(m.security_code, m.order_id, m.side(), m.price, m.quantity);
  }
  void on_modify(const MsgContext& c, const ModifyOrder& m) {
    note_channel(c, m.security_code);
    modify(m.security_code, m.order_id, m.quantity);
  }
  void on_delete(const MsgContext& c, const DeleteOrder& m) {
    note_channel(c, m.security_code);
    remove(m.security_code, m.order_id);
  }
  void on_add_odd_lot(const MsgContext& c, const AddOddLotOrder& m) {
    if (!cfg_.odd_lot) return;
    note_channel(c, m.security_code + kOddLotOffset);
    add(m.security_code + kOddLotOffset, m.order_id, m.side(), m.price, m.quantity);
  }
  void on_delete_odd_lot(const MsgContext& c, const DeleteOddLotOrder& m) {
    if (!cfg_.odd_lot) return;
    note_channel(c, m.security_code + kOddLotOffset);
    remove(m.security_code + kOddLotOffset, m.order_id);
  }

  void on_sequence_reset(const MsgContext& c, const SequenceReset&) { clear_channel(c.channel); }
  void on_channel_clear(std::uint32_t channel) { clear_channel(channel); }
  void on_disaster_recovery(const MsgContext&, const DisasterRecoverySignal& m) {
    if (m.dr_status != 1) return;
    for (const auto& [sym, ch] : channel_of_) clear(sym);
    channel_of_.clear();
  }

 private:
  void clear_channel(std::uint32_t channel) {
    for (auto it = channel_of_.begin(); it != channel_of_.end();) {
      if (it->second == channel) {
        clear(it->first);
        it = channel_of_.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Channel of each symbol, for Sequence Reset / recovery handling.
  void note_channel(const MsgContext& c, SymbolId sym) { channel_of_[sym] = c.channel; }

  struct Key {
    SymbolId sym;
    OrderId id;
    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    std::size_t operator()(const Key& k) const { return mix64(k.id ^ (std::uint64_t(k.sym) << 40)); }
  };
  struct Resting {
    Price price;
    Qty qty;
  };

  void add(SymbolId sym, OrderId id, Side side, std::int32_t price, std::uint32_t qty) {
    shadow_[{sym, id}] = {price, qty};
    out_.push_back({T::Add, side, false, true, sym, id, 0, price, qty});
  }
  void modify(SymbolId sym, OrderId id, std::uint32_t qty) {
    const auto it = shadow_.find({sym, id});
    if (it == shadow_.end()) {
      out_.push_back({T::Modify, Side::Buy, true, true, sym, id, 0, 0, qty});  // book counts it as unknown
      return;
    }
    const bool grows = qty > it->second.qty;
    out_.push_back({T::Modify, Side::Buy, !grows, true, sym, id, 0, it->second.price, qty});
    if (qty == 0) shadow_.erase(it);
    else it->second.qty = qty;
  }
  void remove(SymbolId sym, OrderId id) {
    shadow_.erase({sym, id});
    out_.push_back({T::Remove, Side::Buy, false, true, sym, id, 0, 0, 0});
  }
  void clear(SymbolId sym) {
    out_.push_back({T::ClearSymbol, Side::Buy, false, true, sym, 0, 0, 0, 0});
    std::erase_if(shadow_, [sym](const auto& kv) { return kv.first.sym == sym; });
  }

  std::vector<Event>& out_;
  AdapterConfig cfg_;
  std::unordered_map<Key, Resting, KeyHash> shadow_;
  std::unordered_map<SymbolId, std::uint32_t> channel_of_;
};

}  // namespace obl::omdc
