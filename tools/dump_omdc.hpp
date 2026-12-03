#pragma once
// obl_dump --format omdc: inspect an HKEX OMD-C Securities FullTick capture.
//
// Reports what the hardware plan (docs/omdc_sf_fpga_plan.md, phase 0) needs:
// arbitration and gap statistics, message mix, messages per packet, peak live
// orders, book shape, where new orders land in ticks from the same-side best,
// and the feed invariants (unknown orders, side mismatches, off-grid prices,
// OrderBookPosition != 0, crossed books).

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "capture_util.hpp"
#include "obl/book/variants.hpp"
#include "obl/omdc/book_adapter.hpp"

namespace obl::tools {

namespace omdc_dump {

using namespace obl::omdc;

struct Printer : NullVisitor {
  std::uint64_t remaining;
  explicit Printer(std::uint64_t n) : remaining(n) {}
  bool take(const MsgContext& c) {
    if (remaining == 0) return false;
    --remaining;
    const char* src = c.source == Source::Snapshot ? "snap" : c.source == Source::Buffered ? "buf " : "    ";
    std::printf("ch%-3u L%u seq %-10u %s ", c.channel, c.line, c.seq, src);
    return true;
  }
  static char side(Side s) { return s == Side::Buy ? 'B' : 'S'; }
  static double px(std::int32_t p) { return p / 1000.0; }

  void on_sequence_reset(const MsgContext& c, const SequenceReset& m) {
    if (take(c)) std::printf("SequenceReset new_seq=%u\n", m.new_seq_no);
  }
  void on_disaster_recovery(const MsgContext& c, const DisasterRecoverySignal& m) {
    if (take(c)) std::printf("DRSignal status=%u\n", m.dr_status);
  }
  void on_refresh_complete(const MsgContext& c, const RefreshComplete& m) {
    if (take(c)) std::printf("RefreshComplete last_seq=%u\n", m.last_seq_num);
  }
  void on_security_definition(const MsgContext& c, const SecurityDefinition& m) {
    if (take(c))
      std::printf("SecurityDef %5u %-4.*s %-20.*s spread=%.2s lot=%u prev_close=%.3f\n", m.security_code,
                  static_cast<int>(m.market().size()), m.market().data(), static_cast<int>(m.name().size()),
                  m.name().data(), m.spread_table_code, m.lot_size, px(m.previous_closing_price));
  }
  void on_trading_session_status(const MsgContext& c, const TradingSessionStatus& m) {
    if (take(c))
      std::printf("SessionStatus %.*s sub=%u status=%u\n", static_cast<int>(m.market().size()), m.market().data(),
                  m.session_sub_id, m.session_status);
  }
  void on_security_status(const MsgContext& c, const SecurityStatus& m) {
    if (take(c)) std::printf("SecurityStatus %5u suspension=%u\n", m.security_code, m.suspension_indicator);
  }
  void on_add(const MsgContext& c, const AddOrder& m) {
    if (take(c))
      std::printf("Add      %5u id=%" PRIu64 " %c %u @ %.3f type=%c pos=%d\n", m.security_code, m.order_id,
                  side(m.side()), m.quantity, px(m.price), m.order_type, m.order_book_position);
  }
  void on_modify(const MsgContext& c, const ModifyOrder& m) {
    if (take(c))
      std::printf("Modify   %5u id=%" PRIu64 " %c qty=%u pos=%d\n", m.security_code, m.order_id, side(m.side()),
                  m.quantity, m.order_book_position);
  }
  void on_delete(const MsgContext& c, const DeleteOrder& m) {
    if (take(c)) std::printf("Delete   %5u id=%" PRIu64 " %c\n", m.security_code, m.order_id, side(m.side()));
  }
  void on_add_odd_lot(const MsgContext& c, const AddOddLotOrder& m) {
    if (take(c))
      std::printf("AddOdd   %5u id=%" PRIu64 " %c %u @ %.3f broker=%u\n", m.security_code, m.order_id,
                  side(m.side()), m.quantity, px(m.price), m.broker_id);
  }
  void on_delete_odd_lot(const MsgContext& c, const DeleteOddLotOrder& m) {
    if (take(c))
      std::printf("DelOdd   %5u id=%" PRIu64 " %c broker=%u\n", m.security_code, m.order_id, side(m.side()),
                  m.broker_id);
  }
  void on_trade(const MsgContext& c, const Trade& m) {
    if (take(c))
      std::printf("Trade    %5u trade=%u %u @ %.3f type=%d\n", m.security_code, m.trade_id, m.quantity, px(m.price),
                  m.trd_type);
  }
  void on_trade_cancel(const MsgContext& c, const TradeCancel& m) {
    if (take(c)) std::printf("TradeCxl %5u trade=%u\n", m.security_code, m.trade_id);
  }
  void on_other(const MsgContext& c, std::uint16_t type, const std::uint8_t*, std::uint16_t size) {
    if (take(c)) std::printf("%-8s type=%u size=%u\n", std::string(msg_type_name(type)).c_str(), type, size);
  }
  void on_gap(std::uint32_t ch, std::uint32_t first, std::uint32_t last, GapCause) {
    if (remaining) std::printf("ch%-3u GAP %u..%u (%u msgs)\n", ch, first, last, last - first + 1);
  }
  void on_channel_state(std::uint32_t ch, bool live) {
    if (remaining) std::printf("ch%-3u %s\n", ch, live ? "LIVE (snapshot applied)" : "RECOVERING (waiting for a snapshot)");
  }
  void on_channel_clear(std::uint32_t ch) {
    if (remaining) std::printf("ch%-3u CLEAR (snapshot follows)\n", ch);
  }
};

using Book = book::MapStdBook;

// Book adapter + measurements.
struct Profiler : BookAdapter<Book> {
  using Base = BookAdapter<Book>;
  Book& b;
  std::uint64_t every;
  std::uint64_t n = 0;
  std::size_t peak_orders = 0;
  // ticks from the same-side best: inside, at best, 1, 2, 3-5, 6-10, 11-24, 25-50, 51-200, >200
  std::uint64_t dist_hist[10] = {};
  std::uint64_t no_best = 0, dist_unknown = 0;
  std::vector<std::uint64_t> gaps_by_channel;

  Profiler(Book& bk, AdapterConfig cfg, std::uint64_t k) : Base(bk, std::move(cfg)), b(bk), every(k) {
    if (every)
      std::printf("%10s %9s %7s %13s %13s %15s %8s\n", "msgs", "orders", "books", "lvls/side avg", "lvls/side max",
                  "best-lvl orders", "crossed");
  }

  // Distance in ticks between two prices of one security (nullopt if not on its grid).
  std::optional<long> ticks_between(std::uint32_t code, std::int32_t a, std::int32_t c) const {
    const SecurityInfo& s = security(code);
    if (const SpreadTable* t = table(s.spread_table)) {
      const auto ia = t->index_of(a), ic = t->index_of(c);
      if (!ia || !ic) return std::nullopt;
      return long(*ia) - long(*ic);
    }
    return long(a - c) / 10;  // no table: HK$0.01 steps
  }

  void snapshot() {
    std::size_t books = 0, sides = 0, lv_sum = 0, lv_max = 0, crossed = 0;
    std::vector<std::uint32_t> at_best;
    for (SymbolId s = 0; s < b.symbols(); ++s) {
      const auto* sb = b.book(s);
      const auto* bid = sb->bids.best();
      const auto* ask = sb->asks.best();
      if (!bid && !ask) continue;
      ++books;
      for (std::size_t lv : {sb->bids.size(), sb->asks.size()}) {
        if (!lv) continue;
        ++sides;
        lv_sum += lv;
        lv_max = std::max(lv_max, lv);
      }
      if (bid) at_best.push_back(bid->count);
      if (ask) at_best.push_back(ask->count);
      if (bid && ask && bid->price >= ask->price) ++crossed;
    }
    std::sort(at_best.begin(), at_best.end());
    const auto q = [&](double f) {
      return at_best.empty() ? 0u : at_best[std::min(at_best.size() - 1, std::size_t(f * at_best.size()))];
    };
    char best[64];
    std::snprintf(best, sizeof(best), "p50 %u p99 %u max %u", q(0.5), q(0.99), at_best.empty() ? 0u : at_best.back());
    std::printf("%10llu %9zu %7zu %13.1f %13zu %15s %8zu\n", static_cast<unsigned long long>(n), b.order_count(),
                books, sides ? double(lv_sum) / sides : 0.0, lv_max, best, crossed);
  }

  void tick() {
    ++n;
    if (every && n % every == 0) snapshot();
  }

  void on_add(const MsgContext& c, const AddOrder& m) {
    const auto* sb = b.book(m.security_code);
    const book::Level* best = !sb ? nullptr : (m.side() == Side::Buy ? sb->bids.best() : sb->asks.best());
    if (c.source == Source::Snapshot) {
      // snapshot replay: not a new order, keep it out of the distance histogram
    } else if (!best || m.price == 0) {
      ++no_best;
    } else if (const auto d0 = ticks_between(m.security_code, static_cast<std::int32_t>(best->price), m.price)) {
      const long d = m.side() == Side::Buy ? *d0 : -*d0;  // > 0: behind the best
      const int bucket = d < 0 ? 0 : d == 0 ? 1 : d == 1 ? 2 : d == 2 ? 3 : d <= 5 ? 4 : d <= 10 ? 5 : d <= 24 ? 6
                         : d <= 50 ? 7 : d <= 200 ? 8 : 9;
      ++dist_hist[bucket];
    } else {
      ++dist_unknown;
    }
    Base::on_add(c, m);
    peak_orders = std::max(peak_orders, b.order_count());
    tick();
  }
  void on_add_odd_lot(const MsgContext& c, const AddOddLotOrder& m) {
    Base::on_add_odd_lot(c, m);
    peak_orders = std::max(peak_orders, b.order_count());
    tick();
  }
  void on_modify(const MsgContext& c, const ModifyOrder& m) { Base::on_modify(c, m); tick(); }
  void on_delete(const MsgContext& c, const DeleteOrder& m) { Base::on_delete(c, m); tick(); }
  void on_delete_odd_lot(const MsgContext& c, const DeleteOddLotOrder& m) { Base::on_delete_odd_lot(c, m); tick(); }
  void on_gap(std::uint32_t ch, std::uint32_t first, std::uint32_t last, GapCause cause) {
    Base::on_gap(ch, first, last, cause);
    if (gaps_by_channel.size() <= ch) gaps_by_channel.resize(ch + 1);
    gaps_by_channel[ch] += last - first + 1;
  }

  void print_hist() const {
    static const char* names[10] = {"inside", "at best", "1", "2", "3-5", "6-10", "11-24", "25-50", "51-200", ">200"};
    std::uint64_t total = no_best + dist_unknown;
    for (auto v : dist_hist) total += v;
    std::printf("\nboard-lot add price vs same-side best (ticks behind; 'inside' improves the best):\n");
    for (int i = 0; i < 10; ++i) std::printf("  %-8s %6.2f%%\n", names[i], total ? 100.0 * dist_hist[i] / total : 0.0);
    std::printf("  %-8s %6.2f%%\n", "no best", total ? 100.0 * no_best / total : 0.0);
    if (dist_unknown) std::printf("  %-8s %6.2f%%\n", "off-grid", 100.0 * dist_unknown / total);
  }
};

inline void print_packet_sizes(const pcap::Capture& cap, const FeedOptions& opt) {
  std::vector<std::uint32_t> counts;
  for (const auto& d : cap.datagrams) {
    if (!opt.accept(d) || d.length < omdc::kPacketHeaderSize) continue;
    const std::uint8_t mc = cap.payload(d)[2];
    if (mc) counts.push_back(mc);
  }
  if (counts.empty()) return;
  std::sort(counts.begin(), counts.end());
  const auto q = [&](double f) { return counts[std::min(counts.size() - 1, std::size_t(f * counts.size()))]; };
  const auto big = counts.end() - std::lower_bound(counts.begin(), counts.end(), 20u);
  std::printf("messages per packet (all lines): p50 %u p99 %u p99.9 %u max %u; packets with >= 20 msgs: %td\n",
              q(0.5), q(0.99), q(0.999), counts.back(), big);
}

}  // namespace omdc_dump

inline int dump_omdc(const Args& args, const FeedOptions& opt, const pcap::Capture& cap) {
  using namespace omdc_dump;
  if (const auto n = args.u64("print", 0)) {
    Printer p(n);
    decode_capture_omdc(cap, opt, p);
  }

  omdc::AdapterConfig cfg;
  cfg.odd_lot = !args.has("no-odd-lot");
  if (args.has("spread-file")) {
    const auto bytes = pcap::read_file(args.str("spread-file", ""));
    cfg.spread_tables = omdc::parse_spread_tables(std::string(bytes.begin(), bytes.end()));
  }
  const std::string tick = args.str("tick", "spread");
  cfg.tick = tick == "none" ? omdc::TickPolicy::None : tick == "fixed" ? omdc::TickPolicy::Fixed : omdc::TickPolicy::Spread;

  Book book;
  Profiler prof(book, cfg, args.u64("profile", 0));
  OmdcChannels channels;
  RecoveryStats rec;
  const auto st = decode_capture_omdc(cap, opt, prof, &channels, &rec);
  if (args.has("profile")) prof.print_hist();
  print_decode_stats(st);
  if (!opt.refresh.empty()) print_recovery_stats(rec);
  print_packet_sizes(cap, opt);

  std::printf("\nchannels (stream key -> lines, messages lost):\n");
  for (std::size_t i = 0; i < channels.keys.size(); ++i) {
    const std::uint64_t key = channels.keys[i];
    const std::uint64_t lost = i < prof.gaps_by_channel.size() ? prof.gaps_by_channel[i] : 0;
    if (opt.key_by_group)
      std::printf("  ch%-3zu %u.%u.%u.%u:%u  lines %u  lost %llu\n", i, unsigned(key >> 40) & 255,
                  unsigned(key >> 32) & 255, unsigned(key >> 24) & 255, unsigned(key >> 16) & 255,
                  unsigned(key & 0xFFFF), channels.line_count[i], static_cast<unsigned long long>(lost));
    else {
      const char* role = "";
      for (const auto& [r, rt] : opt.refresh)
        if (key == r) role = "  (refresh channel; its losses are in the recovery line above)";
      std::printf("  ch%-3zu port %-6llu lines %u  lost %llu%s\n", i, static_cast<unsigned long long>(key),
                  channels.line_count[i], static_cast<unsigned long long>(lost), role);
    }
  }
  if (opt.refresh.empty() && st.by_type[kRefreshComplete])
    std::puts("  note: the capture carries Refresh Complete messages, i.e. refresh channels, which are being\n"
              "        decoded as real-time channels here (their snapshots re-add live orders: duplicate adds).\n"
              "        Pass --refresh REFRESH_PORT:REALTIME_PORT, or --port to select the real-time channel only.");

  std::puts("\nmessage types:");
  for (unsigned t = 0; t < st.by_type.size(); ++t)
    if (st.by_type[t])
      std::printf("  %3u %-28s %12llu\n", t, std::string(omdc::msg_type_name(static_cast<std::uint16_t>(t))).c_str(),
                  static_cast<unsigned long long>(st.by_type[t]));

  const auto& as = prof.stats();
  const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
  std::printf("\nfeed checks: market orders %llu, modify qty increases %llu, modify to 0 %llu, side mismatches %llu, "
              "off-grid prices %llu, OrderBookPosition != 0 %llu\n",
              u(as.market_orders), u(as.modify_increase), u(as.modify_to_zero), u(as.side_mismatch),
              u(as.off_grid_price), u(as.nonzero_position));
  std::printf("trades %llu, trade cancels %llu, security definitions %llu, channel clears %llu, DR clears %llu\n",
              u(as.trades), u(as.trade_cancels), u(as.security_definitions), u(as.channel_clears), u(as.dr_clears));

  const auto& bs = book.stats();
  std::printf("\nbook: %zu live orders (peak %zu), unknown-order refs %llu, duplicate adds %llu, "
              "level inconsistencies %llu\n",
              book.order_count(), prof.peak_orders, u(bs.unknown_order), u(bs.duplicate_add), u(bs.level_missing));
  if (bs.unknown_order)
    std::puts("  note: unknown-order refs are expected when a capture starts mid-session or after a gap\n"
              "        without refresh recovery (--refresh R:T); otherwise they indicate a decoding or\n"
              "        semantics problem");

  std::size_t crossed = 0, locked = 0;
  struct Row {
    SymbolId sym;
    std::size_t bid_levels, ask_levels;
  };
  std::vector<Row> rows;
  for (SymbolId s = 0; s < book.symbols(); ++s) {
    const auto* b = book.book(s);
    const auto* bid = b->bids.best();
    const auto* ask = b->asks.best();
    if (bid && ask) {
      if (bid->price > ask->price) ++crossed;
      else if (bid->price == ask->price) ++locked;
    }
    if (b->bids.size() + b->asks.size()) rows.push_back({s, b->bids.size(), b->asks.size()});
  }
  std::printf("final books: %zu crossed, %zu locked\n", crossed, locked);
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    return a.bid_levels + a.ask_levels > b.bid_levels + b.ask_levels;
  });
  const std::size_t top = std::min<std::size_t>(rows.size(), args.u64("top", 5));
  std::printf("\n%zu books with resting orders; deepest %zu:\n", rows.size(), top);
  for (std::size_t i = 0; i < top; ++i) {
    const auto& r = rows[i];
    const bool odd = r.sym >= omdc::kOddLotOffset;
    const auto bid = book.depth(r.sym, Side::Buy, 1), ask = book.depth(r.sym, Side::Sell, 1);
    const std::string& name = prof.security(r.sym % omdc::kOddLotOffset).name;
    std::printf("  %5u%s %-16s levels %5zu/%-5zu  best %10.3f x %-9llu | %10.3f x %-9llu\n",
                r.sym % omdc::kOddLotOffset, odd ? " odd" : "    ", name.c_str(), r.bid_levels, r.ask_levels,
                bid.empty() ? 0.0 : bid[0].price / 1000.0, bid.empty() ? 0ULL : u(bid[0].qty),
                ask.empty() ? 0.0 : ask[0].price / 1000.0, ask.empty() ? 0ULL : u(ask[0].qty));
  }
  return 0;
}

}  // namespace obl::tools
