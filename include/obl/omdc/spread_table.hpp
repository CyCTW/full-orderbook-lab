#pragma once
// HKEX spread tables: price <-> tick index.
//
// Securities trade on the scale of spreads in the Second Schedule of the Rules
// of the Exchange, selected by the SpreadTableCode of their Security Definition
// (01 Part A, 03 Part B, 04 Inline Warrant, 05 Part D, 06 Part E). Within a
// band the price grid is uniform; band k covers (upper[k-1], upper[k]] with
// step[k] (prices in OMD units, 3 implied decimals). Because the whole price
// range has only ~10^4 ticks, a book can index levels directly by tick.
//
// The exchange changes these tables from time to time (e.g. the 2025 minimum
// spread reduction), so the content is data, not code: load the current tables
// with `parse_spread_tables`. The only built-in table is Part A as it stood
// before the 2025 reduction, kept for tests and as a format example.

#include <cstdint>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace obl::omdc {

struct SpreadBand {
  std::int32_t upper;  // inclusive upper bound of the band
  std::int32_t step;
};

class SpreadTable {
 public:
  SpreadTable() = default;
  // `min_price` is the lowest valid price (tick index 0); bands in ascending order.
  SpreadTable(std::int32_t min_price, std::vector<SpreadBand> bands) : min_(min_price), bands_(std::move(bands)) {
    if (bands_.empty()) throw std::invalid_argument("spread table without bands");
    std::int32_t lo = min_;
    std::int32_t base = 0;
    for (const auto& b : bands_) {
      if (b.step <= 0 || b.upper <= lo || (b.upper - lo) % b.step != 0)
        throw std::invalid_argument("spread band does not tile the price range");
      lo_.push_back(lo);
      base_.push_back(base);
      base += (b.upper - lo) / b.step;
      lo = b.upper;
    }
    ticks_ = base + 1;
  }

  bool empty() const { return bands_.empty(); }
  std::int32_t min_price() const { return min_; }
  std::int32_t max_price() const { return bands_.empty() ? 0 : bands_.back().upper; }
  std::int32_t ticks() const { return ticks_; }  // number of valid prices
  const std::vector<SpreadBand>& bands() const { return bands_; }

  // Spread that applies to a resting price `p` (band containing p); 0 if outside the table.
  std::int32_t step_at(std::int32_t p) const {
    const int b = band_of(p);
    return b < 0 ? 0 : bands_[b].step;
  }

  // Tick index of a price on the grid; nullopt if off-grid or out of range.
  std::optional<std::int32_t> index_of(std::int32_t p) const {
    const int b = band_of(p);
    if (b < 0) return std::nullopt;
    if (p == min_) return 0;
    const std::int32_t off = p - lo_[b];
    if (off % bands_[b].step) return std::nullopt;
    return base_[b] + off / bands_[b].step;
  }

  std::int32_t price_at(std::int32_t index) const {
    if (index <= 0) return min_;
    for (std::size_t b = 0; b < bands_.size(); ++b) {
      const std::int32_t n = (bands_[b].upper - lo_[b]) / bands_[b].step;
      if (index <= base_[b] + n) return lo_[b] + (index - base_[b]) * bands_[b].step;
    }
    return max_price();
  }

 private:
  // Band k holds (lo_[k], upper_k]; the minimum price belongs to band 0.
  int band_of(std::int32_t p) const {
    if (bands_.empty() || p < min_ || p > max_price()) return -1;
    for (std::size_t b = 0; b < bands_.size(); ++b)
      if (p <= bands_[b].upper) return static_cast<int>(b);
    return -1;
  }

  std::int32_t min_ = 0;
  std::vector<SpreadBand> bands_;
  std::vector<std::int32_t> lo_, base_;
  std::int32_t ticks_ = 0;
};

// Part A as in force before the 2025 minimum-spread reduction (HK$0.01 .. HK$9,995).
inline SpreadTable part_a_pre_2025() {
  return SpreadTable(10, {{250, 1},
                          {500, 5},
                          {10'000, 10},
                          {20'000, 20},
                          {100'000, 50},
                          {200'000, 100},
                          {500'000, 200},
                          {1'000'000, 500},
                          {2'000'000, 1'000},
                          {5'000'000, 2'000},
                          {9'995'000, 5'000}});
}

// Text format, one table per line, prices in OMD units (3 implied decimals):
//   <code> <min_price> <upper>:<step> <upper>:<step> ...
// e.g. "1 10 250:1 500:5 10000:10 ..."; '#' starts a comment.
inline std::map<int, SpreadTable> parse_spread_tables(const std::string& text) {
  std::map<int, SpreadTable> out;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (const auto h = line.find('#'); h != std::string::npos) line.resize(h);
    std::istringstream in(line);
    int code;
    std::int32_t min_price;
    if (!(in >> code)) continue;
    if (!(in >> min_price)) throw std::invalid_argument("spread table line without min price: " + line);
    std::vector<SpreadBand> bands;
    std::string tok;
    while (in >> tok) {
      const auto c = tok.find(':');
      if (c == std::string::npos) throw std::invalid_argument("bad spread band '" + tok + "'");
      bands.push_back({static_cast<std::int32_t>(std::stol(tok.substr(0, c))),
                       static_cast<std::int32_t>(std::stol(tok.substr(c + 1)))});
    }
    out[code] = SpreadTable(min_price, std::move(bands));
  }
  return out;
}

}  // namespace obl::omdc
