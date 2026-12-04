#pragma once
// Bit-accurate model of the FPGA book engine (plan phase 3, docs/omdc_sf_fpga_plan.md
// sections 4.6-4.9): normalized OMD-C order events in, top-N price-level snapshots out.
//
// The hardware keeps no order queues: per book side it keeps, per price tick,
// the total quantity and the order count (a price-volume book built from the
// order-level feed). An order table maps (SecurityCode, odd lot, OrderId) to
// (side, tick, quantity) so Modify / Delete -- which carry no price -- find
// their level.
//
// This file is the specification the RTL (hw/rtl/book_engine.sv) is checked
// against, record by record and counter by counter. Everything that can
// change an output is fixed here:
//
// Tables (written by software from Security Definitions):
//   security table  SecurityCode (17 bits) -> {valid, slot}
//   slot table      slot -> {valid, SecurityCode, spread table, channel}
//   spread tables   up to kMaxBands bands each: band b covers prices
//                   (lo[b], upper[b]] (band 0 also lo[0] = min), uniform step,
//                   first tick base[b]; tick = base[b] + (p - lo[b]) / step[b],
//                   the division done as (x * recip[b]) >> 32 with
//                   recip = ceil(2^32 / step), exact for x < 2^31 on the grid;
//                   off the grid when q * step != x.
//   Each slot has two books: board lot (Add/Modify/Delete Order 30/31/32)
//   and odd lot (33/34).
//
// Order table: two tables of 2^bucket_bits buckets, 4 ways each, and a stash
// of `stash` entries (fully associative). Key = (SecurityCode, odd, OrderId).
//   k  = lo32(id) ^ hi32(id) ^ ((sec << 1 | odd) * 0x9E3779B1)
//   h1 = fmix32(k) >> (32 - bucket_bits)
//   h2 = fmix32(k ^ 0x5BD1E995) >> (32 - bucket_bits)
// (fmix32 = the murmur3 finalizer: x ^= x >> 16; x *= 0x85EBCA6B;
//  x ^= x >> 13; x *= 0xC2B2AE35; x ^= x >> 16.)
// Insert: into the bucket with fewer valid entries (table 1 on a tie), its
// lowest free way. Both buckets full and a stash entry free: cuckoo kicks --
// the new entry takes way (kick counter mod 4) of its table-1 bucket, the
// evicted entry goes to its bucket in the other table (lowest free way), or
// evicts way (kick counter mod 4) there, and so on, alternating tables, at
// most kMaxKicks evictions (the counter advances by one per eviction and is
// never reset); the entry still without a place goes to the lowest free stash
// entry. Stash full: the order is not stored (table_full), nothing moves.
// Delete (or Modify to 0) of a table entry: the lowest stash entry whose
// bucket in that table is the freed one moves into the freed way, so the
// stash drains as orders leave.
// Generation tags: every slot has a kGenBits-bit generation; an entry is live
// only while its generation equals its slot's. Clearing a book's slot just
// increments the generation (O(1), no table scan): its entries become free
// space wherever they are (counted as free by inserts, never matched). After
// 2^kGenBits clears of one slot a never-overwritten entry would come back to
// life; production resets the tables daily (start of day).
//
// Levels: per book side and tick, quantity mod 2^kQtyBits and count mod
// 2^kCountBits. Price 0 is a market order (spec): stored in the order table,
// never on a level. Snapshot prices are converted back from the tick.
//
// Events (op codes of hw/rtl/omdc_pkg.sv):
//   ADD / ADD_ODD   unsubscribed security: counted, ignored. Key present:
//                   duplicate_add, book stale. Price 0: stored as market.
//                   Price off the grid / outside the table / tick >= 2^tick_bits:
//                   bad_price, book stale, not stored. Table full: book stale.
//                   Otherwise stored; level += qty, count += 1.
//   MODIFY          (board lot) unknown: book stale. Side differs from the
//                   stored order: side_mismatch (the stored side is used).
//                   New quantity 0 removes the order; otherwise level +=
//                   new - old.
//   DELETE / DELETE_ODD  unknown: book stale; level -= qty, count -= 1.
//   SEQ_RESET       clear every book of the event's channel.
//   DR              DRStatus 1: clear all books; 2: all books stale.
//   GAP / MALFORMED all books of the event's channel stale (messages lost).
//   RECOVERY        (from the recovery stage, hwmodel::Recovery; aux = what)
//                   1 begin: books of the channel stale (published as usual),
//                     then the channel goes quiet: nothing of it is published
//                   2 clear: books of the channel cleared (quiet: unpublished)
//                   3 live:  the channel is no longer quiet; every book of it
//                     is published, changed or not
//   anything else   ignored.
// Clearing a book removes its orders and levels and its stale flag.
//
// Publishing: after each event, every affected book (ascending slot, board
// lot before odd lot) whose top-N levels or stale flag differ from what was
// last published emits a snapshot.

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <vector>

#include "obl/omdc/spread_table.hpp"

namespace obl::hwmodel {

// Normalized event ops (hw/rtl/omdc_pkg.sv OP_*).
enum class Op : std::uint8_t {
  None = 0, Add = 1, Modify = 2, Delete = 3, AddOdd = 4, DeleteOdd = 5, Trade = 6, TradeCancel = 7,
  SeqReset = 8, Dr = 9, RefreshEnd = 10, Other = 11, Gap = 12, Malformed = 13,
  Recovery = 14,  // engine-internal (hwmodel::Recovery -> book engine); aux: RecoveryOp
};

enum RecoveryOp : std::uint32_t { kRecBegin = 1, kRecClear = 2, kRecLive = 3 };

// The fields of an omdc_decode event the book engine reads.
struct Event {
  Op op = Op::None;
  std::uint32_t ch = 0;
  std::uint32_t seq = 0;    // GAP / MALFORMED: first lost
  std::uint32_t sec = 0;    // SecurityCode; GAP / MALFORMED: last lost
  std::uint64_t id = 0;     // OrderId
  std::int32_t price = 0;
  std::uint32_t qty = 0;
  std::uint16_t side = 0;   // raw: 1 = offer, anything else = bid (omdc::decode_side)
  std::uint32_t aux = 0;    // DR: DRStatus
  std::uint64_t ts = 0;
};

inline constexpr int kMaxDepth = 10;
inline constexpr int kMaxBands = 16;
inline constexpr int kMaxTables = 8;
inline constexpr int kQtyBits = 44;
inline constexpr int kCountBits = 20;
inline constexpr std::uint64_t kQtyMask = (std::uint64_t{1} << kQtyBits) - 1;
inline constexpr std::uint32_t kCountMask = (std::uint32_t{1} << kCountBits) - 1;
inline constexpr std::uint32_t kSecLimit = 1u << 17;
inline constexpr int kMaxKicks = 16;
inline constexpr int kGenBits = 12;
inline constexpr std::uint32_t kGenMask = (1u << kGenBits) - 1;
inline constexpr std::uint32_t kMaxChannels = 16;

struct SnapLevel {
  std::int32_t price = 0;
  std::uint64_t qty = 0;
  std::uint32_t count = 0;
  bool operator==(const SnapLevel&) const = default;
};

struct Snapshot {
  std::uint32_t slot = 0;
  bool odd = false;
  std::uint32_t sec = 0;
  std::uint32_t ch = 0;
  std::uint32_t seq = 0;
  Op op = Op::None;
  bool stale = false;
  std::uint64_t ts = 0;
  std::uint8_t nb = 0, na = 0;
  std::array<SnapLevel, kMaxDepth> bid{}, ask{};  // entries >= nb / na are zero
  bool operator==(const Snapshot&) const = default;
};

struct Config {
  int depth = 5;               // N levels per side published (and held in the RTL's cache)
  std::uint32_t slots = 64;    // books are slot x {board, odd}
  int tick_bits = 14;
  int bucket_bits = 12;        // order table: 2 x 2^bucket_bits buckets x 4 ways
  std::uint32_t stash = 16;
};

struct Counters {
  std::uint64_t unsubscribed = 0;  // order events for securities not in the security table
  std::uint64_t adds = 0;          // orders stored (market orders included)
  std::uint64_t modifies = 0;      // applied
  std::uint64_t deletes = 0;       // applied (Delete / Delete Odd Lot)
  std::uint64_t unknown_order = 0;
  std::uint64_t duplicate_add = 0;
  std::uint64_t side_mismatch = 0;
  std::uint64_t bad_price = 0;
  std::uint64_t market_orders = 0;
  std::uint64_t table_full = 0;
  std::uint64_t book_clears = 0;   // books cleared (Sequence Reset, DR 1)
  std::uint64_t snapshots = 0;
  std::uint64_t stash_used = 0;    // live stash entries now
  std::uint64_t stash_high = 0;    // high-water mark
  std::uint64_t kicks = 0;         // cuckoo evictions
  bool operator==(const Counters&) const = default;
};

// One spread table in the RTL's form.
struct HwSpread {
  struct Band {
    std::int32_t lo = 0, upper = 0, step = 0;
    std::uint32_t base = 0;
    std::uint64_t recip = 0;  // ceil(2^32 / step), 33 bits
  };
  std::int32_t min = 0;
  int nbands = 0;
  std::array<Band, kMaxBands> band{};

  static HwSpread from(const omdc::SpreadTable& t) {
    if (t.bands().size() > static_cast<std::size_t>(kMaxBands)) throw std::invalid_argument("too many spread bands");
    HwSpread h;
    h.min = t.min_price();
    h.nbands = static_cast<int>(t.bands().size());
    std::int32_t lo = h.min;
    std::uint32_t base = 0;
    for (int b = 0; b < h.nbands; ++b) {
      const auto& sb = t.bands()[static_cast<std::size_t>(b)];
      Band& d = h.band[static_cast<std::size_t>(b)];
      d.lo = lo;
      d.upper = sb.upper;
      d.step = sb.step;
      d.base = base;
      d.recip = ((std::uint64_t{1} << 32) + static_cast<std::uint64_t>(sb.step) - 1) / static_cast<std::uint64_t>(sb.step);
      base += static_cast<std::uint32_t>((sb.upper - lo) / sb.step);
      lo = sb.upper;
    }
    return h;
  }

  // Tick of a price; false if off the grid or outside the table.
  bool tick_of(std::int32_t p, std::uint32_t& tick) const {
    if (nbands == 0 || p < min || p > band[static_cast<std::size_t>(nbands - 1)].upper) return false;
    int b = 0;
    while (p > band[static_cast<std::size_t>(b)].upper) ++b;
    const Band& d = band[static_cast<std::size_t>(b)];
    const std::uint64_t x = static_cast<std::uint64_t>(p - d.lo);
    const std::uint64_t q = (x * d.recip) >> 32;
    if (q * static_cast<std::uint64_t>(d.step) != x) return false;
    tick = d.base + static_cast<std::uint32_t>(q);
    return true;
  }

  // Price of a tick (largest band whose base is below the tick; tick 0 = min).
  std::int32_t price_of(std::uint32_t tick) const {
    int b = 0;
    for (int k = 1; k < nbands; ++k)
      if (band[static_cast<std::size_t>(k)].base < tick) b = k;
    const Band& d = band[static_cast<std::size_t>(b)];
    return d.lo + static_cast<std::int32_t>(tick - d.base) * d.step;
  }
};

class BookEngine {
 public:
  explicit BookEngine(Config cfg = {}) : cfg_(cfg) {
    if (cfg_.depth < 1 || cfg_.depth > kMaxDepth) throw std::invalid_argument("depth");
    sec_tab_.assign(kSecLimit, kNoSlot);
    slots_.resize(cfg_.slots);
    gen_.assign(cfg_.slots, 0);
    books_.resize(cfg_.slots * 2);
    const std::size_t nb = std::size_t{1} << cfg_.bucket_bits;
    table_[0].assign(nb * 4, {});
    table_[1].assign(nb * 4, {});
    stash_.assign(cfg_.stash, {});
  }

  const Config& config() const { return cfg_; }
  const Counters& counters() const { return cnt_; }

  // ---------------------------------------------------------------- configuration
  void set_spread_table(int index, const HwSpread& t) {
    if (index < 0 || index >= kMaxTables) throw std::invalid_argument("spread table index");
    spreads_[static_cast<std::size_t>(index)] = t;
  }

  // Subscribe `sec` on `slot` (the slot must be free or hold the same security).
  void set_security(std::uint32_t slot, std::uint32_t sec, int spread_table, std::uint32_t channel) {
    if (slot >= cfg_.slots || sec == 0 || sec >= kSecLimit) throw std::invalid_argument("slot / security");
    slots_[slot] = {true, sec, spread_table, channel};
    sec_tab_[sec] = slot;
  }

  // ---------------------------------------------------------------- events
  template <class Out>  // Out: void(const Snapshot&)
  void on_event(const Event& e, Out&& out) {
    on_event_(e, out);
    cnt_.stash_used = 0;
    for (const Entry& x : stash_) cnt_.stash_used += live(x);
    cnt_.stash_high = std::max(cnt_.stash_high, cnt_.stash_used);
  }

  bool quiet(std::uint32_t channel) const { return channel < kMaxChannels && quiet_[channel]; }

 private:
  template <class Out>
  void on_event_(const Event& e, Out& out) {
    switch (e.op) {
      case Op::Add:
      case Op::AddOdd: add(e, e.op == Op::AddOdd, out); break;
      case Op::Modify: modify(e, out); break;
      case Op::Delete:
      case Op::DeleteOdd: remove(e, e.op == Op::DeleteOdd, out); break;
      case Op::SeqReset:
        for_books([&](std::uint32_t s) { return slots_[s].channel == e.ch; }, e, out, true);
        break;
      case Op::Dr:
        if (e.aux == 1) for_books([](std::uint32_t) { return true; }, e, out, true);
        if (e.aux == 2) for_books([](std::uint32_t) { return true; }, e, out, false);
        break;
      case Op::Gap:
      case Op::Malformed:
        for_books([&](std::uint32_t s) { return slots_[s].channel == e.ch; }, e, out, false);
        break;
      case Op::Recovery: {
        const auto mine = [&](std::uint32_t s) { return slots_[s].channel == e.ch; };
        if (e.ch >= kMaxChannels) break;
        if (e.aux == kRecBegin) {
          for_books(mine, e, out, false);
          quiet_[e.ch] = true;
        } else if (e.aux == kRecClear) {
          for_books(mine, e, out, true);
        } else if (e.aux == kRecLive) {
          quiet_[e.ch] = false;
          for (std::uint32_t s = 0; s < cfg_.slots; ++s)
            if (slots_[s].valid && mine(s)) {
              publish(s, false, e, out, true);
              publish(s, true, e, out, true);
            }
        }
        break;
      }
      default: break;
    }
  }

 public:
  // Current top-N of a book (what the last snapshot showed, if any changed).
  Snapshot top(std::uint32_t slot, bool odd) const {
    Snapshot s;
    fill_top(slot, odd, s);
    return s;
  }

 private:
  static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;

  struct SlotInfo {
    bool valid = false;
    std::uint32_t sec = 0;
    int spread = 0;
    std::uint32_t channel = 0;
  };
  struct Lvl {
    std::uint64_t qty = 0;
    std::uint32_t count = 0;
  };
  struct Book {
    std::map<std::uint32_t, Lvl> side[2];  // [0] bids, [1] asks, by tick
    bool stale = false;
    Snapshot last;                          // levels + stale last published
  };
  struct Entry {
    bool valid = false;
    std::uint32_t sec = 0;
    bool odd = false;
    std::uint64_t id = 0;
    std::uint32_t slot = 0;
    bool side = false;   // true = offer
    bool market = false;
    std::uint32_t tick = 0;
    std::uint32_t qty = 0;
    std::uint32_t gen = 0;
  };

  bool live(const Entry& x) const { return x.valid && x.slot < cfg_.slots && x.gen == gen_[x.slot]; }

  // ---------------------------------------------------------------- order table
  static std::uint32_t fmix32(std::uint32_t x) {
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    x *= 0xC2B2AE35u;
    x ^= x >> 16;
    return x;
  }
  std::uint32_t hash_k(std::uint32_t sec, bool odd, std::uint64_t id) const {
    const std::uint32_t sym = (sec << 1) | (odd ? 1u : 0u);
    return static_cast<std::uint32_t>(id) ^ static_cast<std::uint32_t>(id >> 32) ^ (sym * 0x9E3779B1u);
  }
  std::uint32_t h1(std::uint32_t k) const { return fmix32(k) >> (32 - cfg_.bucket_bits); }
  std::uint32_t h2(std::uint32_t k) const { return fmix32(k ^ 0x5BD1E995u) >> (32 - cfg_.bucket_bits); }

  // Location: table 0/1 index b*4+way, or table 2 = stash.
  struct Loc {
    int t = -1;
    std::size_t i = 0;
  };
  Entry& at(Loc l) { return l.t == 2 ? stash_[l.i] : table_[l.t][l.i]; }

  Loc find(std::uint32_t sec, bool odd, std::uint64_t id) {
    const std::uint32_t k = hash_k(sec, odd, id);
    const std::size_t b[2] = {std::size_t{h1(k)} * 4, std::size_t{h2(k)} * 4};
    const auto match = [&](const Entry& e) { return live(e) && e.sec == sec && e.odd == odd && e.id == id; };
    for (int t = 0; t < 2; ++t)
      for (std::size_t w = 0; w < 4; ++w)
        if (match(table_[t][b[t] + w])) return {t, b[t] + w};
    for (std::size_t i = 0; i < stash_.size(); ++i)
      if (match(stash_[i])) return {2, i};
    return {};
  }

  std::size_t bucket_of(const Entry& x, int t) const {
    const std::uint32_t k = hash_k(x.sec, x.odd, x.id);
    return std::size_t{t == 0 ? h1(k) : h2(k)} * 4;
  }

  // Stores `x` (key not present). False: table full, nothing changed.
  bool insert(Entry x) {
    const std::size_t b[2] = {bucket_of(x, 0), bucket_of(x, 1)};
    int occ[2] = {0, 0};
    for (int t = 0; t < 2; ++t)
      for (std::size_t w = 0; w < 4; ++w) occ[t] += live(table_[t][b[t] + w]);
    if (std::min(occ[0], occ[1]) < 4) {
      const int t = occ[0] <= occ[1] ? 0 : 1;
      for (std::size_t w = 0; w < 4; ++w)
        if (!live(table_[t][b[t] + w])) {
          table_[t][b[t] + w] = x;
          return true;
        }
    }
    std::size_t si = stash_.size();
    for (std::size_t i = 0; i < stash_.size(); ++i)
      if (!live(stash_[i])) {
        si = i;
        break;
      }
    if (si == stash_.size()) return false;
    int t = 0;
    std::size_t bk = b[0];
    for (int kick = 0; kick < kMaxKicks; ++kick) {
      const std::size_t w = kick_ctr_++ & 3;
      ++cnt_.kicks;
      std::swap(x, table_[t][bk + w]);
      t = 1 - t;
      bk = bucket_of(x, t);
      for (std::size_t v = 0; v < 4; ++v)
        if (!live(table_[t][bk + v])) {
          table_[t][bk + v] = x;
          return true;
        }
    }
    stash_[si] = x;
    return true;
  }

  void erase(Loc l) {
    at(l).valid = false;
    if (l.t == 2) return;
    const std::uint32_t bucket = static_cast<std::uint32_t>(l.i / 4);
    for (Entry& x : stash_) {
      if (!live(x)) continue;
      const std::uint32_t k = hash_k(x.sec, x.odd, x.id);
      if ((l.t == 0 ? h1(k) : h2(k)) == bucket) {
        at(l) = x;
        x.valid = false;
        return;
      }
    }
  }

  // ---------------------------------------------------------------- order events
  std::uint32_t slot_of(std::uint32_t sec) const { return sec < kSecLimit ? sec_tab_[sec] : kNoSlot; }
  Book& book(std::uint32_t slot, bool odd) { return books_[slot * 2 + (odd ? 1 : 0)]; }

  static void level_add(Book& b, bool side, std::uint32_t tick, std::uint32_t qty) {
    Lvl& l = b.side[side][tick];
    l.qty = (l.qty + qty) & kQtyMask;
    l.count = (l.count + 1) & kCountMask;
  }
  static void level_sub(Book& b, bool side, std::uint32_t tick, std::uint32_t qty, std::uint32_t orders) {
    auto it = b.side[side].find(tick);
    if (it == b.side[side].end()) it = b.side[side].emplace(tick, Lvl{}).first;  // cannot happen
    it->second.qty = (it->second.qty - qty) & kQtyMask;
    it->second.count = (it->second.count - orders) & kCountMask;
    if (it->second.count == 0) b.side[side].erase(it);
  }

  template <class Out>
  void add(const Event& e, bool odd, Out& out) {
    const std::uint32_t slot = slot_of(e.sec);
    if (slot == kNoSlot) {
      ++cnt_.unsubscribed;
      return;
    }
    Book& b = book(slot, odd);
    const bool side = e.side == 1;
    if (find(e.sec, odd, e.id).t >= 0) {
      ++cnt_.duplicate_add;
      b.stale = true;
    } else {
      std::uint32_t tick = 0;
      const bool market = e.price == 0;
      const bool priced = market || (spreads_[static_cast<std::size_t>(slots_[slot].spread)].tick_of(e.price, tick) &&
                                     tick < (1u << cfg_.tick_bits));
      if (!priced) {
        ++cnt_.bad_price;
        b.stale = true;
      } else if (!insert({true, e.sec, odd, e.id, slot, side, market, market ? 0 : tick, e.qty, gen_[slot]})) {
        ++cnt_.table_full;
        b.stale = true;
      } else {
        ++cnt_.adds;
        if (market) ++cnt_.market_orders;
        else level_add(b, side, tick, e.qty);
      }
    }
    publish(slot, odd, e, out);
  }

  template <class Out>
  void modify(const Event& e, Out& out) {
    const std::uint32_t slot = slot_of(e.sec);
    if (slot == kNoSlot) {
      ++cnt_.unsubscribed;
      return;
    }
    Book& b = book(slot, false);
    const Loc l = find(e.sec, false, e.id);
    if (l.t < 0) {
      ++cnt_.unknown_order;
      b.stale = true;
    } else {
      Entry& o = at(l);
      if (o.side != (e.side == 1)) ++cnt_.side_mismatch;
      ++cnt_.modifies;
      if (e.qty == 0) {
        if (!o.market) level_sub(b, o.side, o.tick, o.qty, 1);
        erase(l);
      } else {
        if (!o.market) {
          Lvl& lv = b.side[o.side][o.tick];
          lv.qty = (lv.qty + e.qty - o.qty) & kQtyMask;
        }
        o.qty = e.qty;
      }
    }
    publish(slot, false, e, out);
  }

  template <class Out>
  void remove(const Event& e, bool odd, Out& out) {
    const std::uint32_t slot = slot_of(e.sec);
    if (slot == kNoSlot) {
      ++cnt_.unsubscribed;
      return;
    }
    Book& b = book(slot, odd);
    const Loc l = find(e.sec, odd, e.id);
    if (l.t < 0) {
      ++cnt_.unknown_order;
      b.stale = true;
    } else {
      Entry& o = at(l);
      if (o.side != (e.side == 1)) ++cnt_.side_mismatch;
      ++cnt_.deletes;
      if (!o.market) level_sub(b, o.side, o.tick, o.qty, 1);
      erase(l);
    }
    publish(slot, odd, e, out);
  }

  // Books of the slots selected by `pick`: clear (orders, levels, stale) or mark stale.
  template <class Pick, class Out>
  void for_books(Pick pick, const Event& e, Out& out, bool clear) {
    for (std::uint32_t s = 0; s < cfg_.slots; ++s) {
      if (!slots_[s].valid || !pick(s)) continue;
      if (clear) gen_[s] = (gen_[s] + 1) & kGenMask;  // the slot's orders are gone
      for (int odd = 0; odd < 2; ++odd) {
        Book& b = book(s, odd);
        if (clear) {
          b.side[0].clear();
          b.side[1].clear();
          b.stale = false;
          ++cnt_.book_clears;
        } else {
          b.stale = true;
        }
      }
    }
    for (std::uint32_t s = 0; s < cfg_.slots; ++s)
      if (slots_[s].valid && pick(s)) {
        publish(s, false, e, out);
        publish(s, true, e, out);
      }
  }

  // ---------------------------------------------------------------- publishing
  void fill_top(std::uint32_t slot, bool odd, Snapshot& s) const {
    const Book& b = books_[slot * 2 + (odd ? 1 : 0)];
    const HwSpread& sp = spreads_[static_cast<std::size_t>(slots_[slot].spread)];
    const auto n = static_cast<std::uint8_t>(cfg_.depth);
    s.nb = s.na = 0;
    for (auto it = b.side[0].rbegin(); it != b.side[0].rend() && s.nb < n; ++it)
      s.bid[s.nb++] = {sp.price_of(it->first), it->second.qty, it->second.count};
    for (auto it = b.side[1].begin(); it != b.side[1].end() && s.na < n; ++it)
      s.ask[s.na++] = {sp.price_of(it->first), it->second.qty, it->second.count};
    s.stale = b.stale;
  }

  // Publishes the book if it differs from what was last published (or `force`),
  // unless its channel is quiet.
  template <class Out>
  void publish(std::uint32_t slot, bool odd, const Event& e, Out& out, bool force = false) {
    if (quiet(slots_[slot].channel)) return;
    Book& b = book(slot, odd);
    Snapshot s;
    fill_top(slot, odd, s);
    if (!force && s.nb == b.last.nb && s.na == b.last.na && s.bid == b.last.bid && s.ask == b.last.ask &&
        s.stale == b.last.stale)
      return;
    s.slot = slot;
    s.odd = odd;
    s.sec = slots_[slot].sec;
    s.ch = e.ch;
    s.seq = e.seq;
    s.op = e.op;
    s.ts = e.ts;
    b.last = s;
    ++cnt_.snapshots;
    out(s);
  }

  Config cfg_;
  Counters cnt_;
  std::vector<std::uint32_t> sec_tab_;
  std::vector<SlotInfo> slots_;
  std::array<HwSpread, kMaxTables> spreads_{};
  std::vector<Book> books_;
  std::vector<Entry> table_[2];
  std::vector<Entry> stash_;
  std::vector<std::uint32_t> gen_;              // per slot
  std::array<bool, kMaxChannels> quiet_{};
  std::uint64_t kick_ctr_ = 0;
};

}  // namespace obl::hwmodel
