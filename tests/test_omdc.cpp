// HKEX OMD-C: wire layouts, packet validation, A/B arbitration (incl. a
// randomized property test), spread tables, the book adapter, and end-to-end
// equivalence of the synthetic OMD-C translation with the XDP source.

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../tools/omdc_synth.hpp"
#include "check.hpp"
#include "obl/book/variants.hpp"
#include "obl/omdc/book_adapter.hpp"
#include "obl/omdc/event_recorder.hpp"
#include "obl/omdc/recovery.hpp"
#include "obl/xdp/event_recorder.hpp"

using namespace obl;
using namespace obl::omdc;

namespace {

// ---------------------------------------------------------------- helpers

struct Pkt {
  std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(kPacketHeaderSize);
  std::uint8_t n = 0;
  template <class M>
  Pkt& add(const M& m) {
    std::uint8_t tmp[kSecurityDefinitionSize];
    const std::size_t len = encode(tmp, m);
    bytes.insert(bytes.end(), tmp, tmp + len);
    ++n;
    return *this;
  }
  std::vector<std::uint8_t> finish(std::uint32_t seq, std::uint64_t send_time = 0) {
    encode_packet_header(bytes.data(), {static_cast<std::uint16_t>(bytes.size()), n, seq, send_time});
    return bytes;
  }
};

// Packet of `count` Add Orders whose OrderId equals their sequence number.
std::vector<std::uint8_t> seq_packet(std::uint32_t seq, std::uint32_t count) {
  Pkt p;
  for (std::uint32_t i = 0; i < count; ++i) p.add(AddOrder{1, seq + i, 1000, 100, 0, '2', 0});
  return p.finish(seq);
}

std::vector<std::uint8_t> heartbeat(std::uint32_t seq) {
  std::vector<std::uint8_t> b(kPacketHeaderSize);
  encode_packet_header(b.data(), {static_cast<std::uint16_t>(kPacketHeaderSize), 0, seq, 0});
  return b;
}

struct Rec : NullVisitor {
  std::vector<std::uint32_t> seqs;   // delivered sequence numbers, in order
  std::vector<std::string> log;      // delivery and gap events, in order
  std::vector<std::pair<std::uint32_t, std::uint32_t>> gaps;
  std::vector<GapCause> causes;
  std::uint64_t mismatched_ids = 0, resets = 0, others = 0;
  void on_add(const MsgContext& c, const AddOrder& m) {
    seqs.push_back(c.seq);
    log.push_back("m" + std::to_string(c.seq));
    if (m.order_id != c.seq) ++mismatched_ids;
  }
  void on_sequence_reset(const MsgContext&, const SequenceReset&) { ++resets; }
  void on_other(const MsgContext&, std::uint16_t, const std::uint8_t*, std::uint16_t) { ++others; }
  void on_gap(std::uint32_t, std::uint32_t first, std::uint32_t last, GapCause c) {
    gaps.push_back({first, last});
    causes.push_back(c);
    log.push_back("g" + std::to_string(first) + "-" + std::to_string(last));
  }
};

void feed(Arbiter& a, Rec& r, std::uint8_t line, std::uint64_t t, const std::vector<std::uint8_t>& b) {
  a.on_datagram(0, line, t, b.data(), b.size(), r);
}

std::vector<std::uint32_t> range(std::uint32_t first, std::uint32_t last) {
  std::vector<std::uint32_t> v;
  for (std::uint32_t s = first; s <= last; ++s) v.push_back(s);
  return v;
}

// ---------------------------------------------------------------- layouts

void test_layouts() {
  std::uint8_t b[kSecurityDefinitionSize];
  CHECK_EQ(encode(b, AddOrder{}), 32u);
  CHECK_EQ(encode(b, ModifyOrder{}), 28u);
  CHECK_EQ(encode(b, DeleteOrder{}), 20u);
  CHECK_EQ(encode(b, AddOddLotOrder{}), 28u);
  CHECK_EQ(encode(b, DeleteOddLotOrder{}), 20u);
  CHECK_EQ(encode(b, Trade{}), 32u);
  CHECK_EQ(encode(b, TradeCancel{}), 12u);
  CHECK_EQ(encode(b, SequenceReset{}), 8u);
  CHECK_EQ(encode(b, DisasterRecoverySignal{}), 8u);
  CHECK_EQ(encode(b, RefreshComplete{}), 8u);
  CHECK_EQ(encode(b, SecurityStatus{}), 12u);
  CHECK_EQ(encode(b, TradingSessionStatus{}), 32u);
  CHECK_EQ(encode(b, SecurityDefinition{}), 544u);
  CHECK_EQ(encode(b, RetransmissionRequest{}), 16u);

  // Hand-built bytes at the spec offsets.
  std::uint8_t raw[64] = {};
  store_le<std::uint16_t>(raw, 32);
  store_le<std::uint16_t>(raw + 2, 30);
  store_le<std::uint32_t>(raw + 4, 700);
  store_le<std::uint64_t>(raw + 8, 0x1122334455667788ULL);
  store_le<std::int32_t>(raw + 16, 512500);
  store_le<std::uint32_t>(raw + 20, 400);
  store_le<std::uint16_t>(raw + 24, 1);
  raw[26] = '2';
  store_le<std::int32_t>(raw + 28, 0);
  const AddOrder a = decode_add_order(raw);
  CHECK_EQ(a.security_code, 700u);
  CHECK_EQ(a.order_id, 0x1122334455667788ULL);
  CHECK_EQ(a.price, 512500);
  CHECK_EQ(a.quantity, 400u);
  CHECK(a.side() == Side::Sell);
  CHECK_EQ(a.order_type, '2');

  std::memset(raw, 0, sizeof(raw));
  store_le<std::uint32_t>(raw + 4, 5);
  store_le<std::uint64_t>(raw + 8, 99);
  store_le<std::uint32_t>(raw + 16, 1200);
  store_le<std::uint16_t>(raw + 20, 0);
  store_le<std::int32_t>(raw + 24, 7);
  const ModifyOrder m = decode_modify_order(raw);
  CHECK_EQ(m.security_code, 5u);
  CHECK_EQ(m.order_id, 99u);
  CHECK_EQ(m.quantity, 1200u);
  CHECK(m.side() == Side::Buy);
  CHECK_EQ(m.order_book_position, 7);

  std::memset(raw, 0, sizeof(raw));
  store_le<std::uint32_t>(raw + 4, 5);
  store_le<std::uint64_t>(raw + 8, 99);
  store_le<std::uint16_t>(raw + 16, 1);
  const DeleteOrder d = decode_delete_order(raw);
  CHECK_EQ(d.order_id, 99u);
  CHECK(d.side() == Side::Sell);

  std::memset(raw, 0, sizeof(raw));
  store_le<std::uint32_t>(raw + 4, 5);
  store_le<std::uint64_t>(raw + 8, 77);
  store_le<std::int32_t>(raw + 16, 1000);
  store_le<std::uint32_t>(raw + 20, 30);
  store_le<std::uint16_t>(raw + 24, 4321);
  store_le<std::uint16_t>(raw + 26, 1);
  const AddOddLotOrder ao = decode_add_odd_lot_order(raw);
  CHECK_EQ(ao.broker_id, 4321u);
  CHECK(ao.side() == Side::Sell);
  CHECK_EQ(ao.quantity, 30u);

  std::memset(raw, 0, sizeof(raw));
  store_le<std::uint64_t>(raw + 8, 77);
  store_le<std::uint16_t>(raw + 16, 4321);
  store_le<std::uint16_t>(raw + 18, 1);
  const DeleteOddLotOrder dd = decode_delete_odd_lot_order(raw);
  CHECK_EQ(dd.broker_id, 4321u);
  CHECK(dd.side() == Side::Sell);

  std::memset(raw, 0, sizeof(raw));
  store_le<std::uint32_t>(raw + 4, 388);
  store_le<std::uint32_t>(raw + 8, 17);
  store_le<std::int32_t>(raw + 12, 300200);
  store_le<std::uint32_t>(raw + 16, 500);
  store_le<std::int16_t>(raw + 20, 103);
  store_le<std::uint64_t>(raw + 24, 1234567890123ULL);
  const Trade t = decode_trade(raw);
  CHECK_EQ(t.security_code, 388u);
  CHECK_EQ(t.trade_id, 17u);
  CHECK_EQ(t.price, 300200);
  CHECK_EQ(t.quantity, 500u);
  CHECK_EQ(t.trd_type, 103);
  CHECK_EQ(t.trade_time, 1234567890123ULL);

  std::uint8_t sd[kSecurityDefinitionSize] = {};
  store_le<std::uint32_t>(sd + 4, 700);
  std::memcpy(sd + 8, "MAIN", 4);
  std::memcpy(sd + 30, "01", 2);
  std::memcpy(sd + 32, "TENCENT", 7);
  store_le<std::uint32_t>(sd + 195, 100);
  store_le<std::int32_t>(sd + 203, 512500);
  sd[323] = 'Y';
  store_le<std::int32_t>(sd + 324, 600000);
  const SecurityDefinition s = decode_security_definition(sd);
  CHECK_EQ(s.security_code, 700u);
  CHECK(s.market() == "MAIN");
  CHECK_EQ(s.spread_table(), 1);
  CHECK(s.name() == "TENCENT");
  CHECK_EQ(s.lot_size, 100u);
  CHECK_EQ(s.previous_closing_price, 512500);
  CHECK_EQ(s.pos_flag, 'Y');
  CHECK_EQ(s.pos_upper_limit, 600000);

  std::uint8_t h[16] = {};
  store_le<std::uint16_t>(h, 48);
  h[2] = 2;
  store_le<std::uint32_t>(h + 4, 1001);
  store_le<std::uint64_t>(h + 8, 1700000000123000000ULL);
  const PacketHeader ph = decode_packet_header(h);
  CHECK_EQ(ph.pkt_size, 48u);
  CHECK_EQ(ph.msg_count, 2u);
  CHECK_EQ(ph.seq_num, 1001u);
  CHECK_EQ(ph.send_time, 1700000000123000000ULL);

  // encode -> decode roundtrips
  encode(b, Trade{9, 2, 3, 4, 100, 5});
  const Trade t2 = decode_trade(b);
  CHECK(t2.security_code == 9 && t2.trade_id == 2 && t2.price == 3 && t2.quantity == 4 && t2.trd_type == 100 &&
        t2.trade_time == 5);
  encode(b, ModifyOrder{9, 8, 7, 1, 0});
  const ModifyOrder m2 = decode_modify_order(b);
  CHECK(m2.security_code == 9 && m2.order_id == 8 && m2.quantity == 7 && m2.side() == Side::Sell);
}

// ---------------------------------------------------------------- validation

void test_validation() {
  PacketHeader h;
  bool trailing;
  auto ok = seq_packet(1, 3);
  CHECK(validate_packet(ok.data(), ok.size(), h, trailing));
  CHECK(!trailing);

  auto bad = ok;
  store_le<std::uint16_t>(bad.data() + kPacketHeaderSize + 32 * 2, 40);  // last message overruns
  CHECK(!validate_packet(bad.data(), bad.size(), h, trailing));

  bad = ok;
  store_le<std::uint16_t>(bad.data() + kPacketHeaderSize, 2);  // MsgSize < 4
  CHECK(!validate_packet(bad.data(), bad.size(), h, trailing));

  bad = ok;
  store_le<std::uint16_t>(bad.data(), static_cast<std::uint16_t>(ok.size() + 1));  // PktSize > datagram
  CHECK(!validate_packet(bad.data(), bad.size(), h, trailing));

  bad = ok;
  bad[2] = 4;  // MsgCount says one more message than present
  CHECK(!validate_packet(bad.data(), bad.size(), h, trailing));

  auto extra = ok;
  extra.push_back(0);
  store_le<std::uint16_t>(extra.data(), static_cast<std::uint16_t>(extra.size()));
  CHECK(validate_packet(extra.data(), extra.size(), h, trailing));
  CHECK(trailing);

  // Short message: counted, not dispatched. Unknown type: passed through.
  Pkt p;
  p.add(AddOrder{1, 1, 1, 1, 0, '2', 0});
  std::uint8_t unk[12] = {};
  store_le<std::uint16_t>(unk, 12);
  store_le<std::uint16_t>(unk + 2, 999);
  p.bytes.insert(p.bytes.end(), unk, unk + 12);
  ++p.n;
  std::uint8_t shrt[8] = {};
  store_le<std::uint16_t>(shrt, 8);
  store_le<std::uint16_t>(shrt + 2, kAddOrder);
  p.bytes.insert(p.bytes.end(), shrt, shrt + 8);
  ++p.n;
  const auto pk = p.finish(1);
  Arbiter a;
  Rec r;
  feed(a, r, 0, 1, pk);
  CHECK_EQ(r.seqs.size(), 1u);
  CHECK_EQ(r.others, 1u);
  CHECK_EQ(a.stats().short_messages, 1u);
  CHECK_EQ(a.stats().messages, 3u);
  CHECK_EQ(a.channel_info(0).next_seq, 4u);

  // Malformed packet = lost; the other line fills it.
  Arbiter a2;
  Rec r2;
  feed(a2, r2, 0, 1, seq_packet(1, 2));
  auto broken = seq_packet(3, 2);
  broken[2] = 9;
  feed(a2, r2, 0, 2, broken);
  feed(a2, r2, 0, 3, seq_packet(5, 1));
  feed(a2, r2, 1, 4, seq_packet(3, 2));
  CHECK(r2.seqs == range(1, 5));
  CHECK(r2.gaps.empty());
  CHECK_EQ(a2.stats().malformed_packets, 1u);
}

// ---------------------------------------------------------------- arbitration

void test_spec_example() {
  // Spec 4.2 / figure 4: the two lines frame the same messages differently.
  Arbiter a;
  Rec r;
  feed(a, r, 0, 1, seq_packet(101, 3));  // A: 101-103
  feed(a, r, 1, 2, seq_packet(101, 2));  // B: 101-102 (duplicate)
  feed(a, r, 1, 3, seq_packet(103, 3));  // B: 103-105 (103 seen, 104-105 new)
  feed(a, r, 0, 4, seq_packet(104, 2));  // A: 104-105 (duplicate)
  feed(a, r, 0, 5, seq_packet(106, 2));
  feed(a, r, 1, 6, seq_packet(106, 2));
  CHECK(r.seqs == range(101, 107));
  CHECK_EQ(r.mismatched_ids, 0u);
  CHECK_EQ(a.stats().duplicate_packets, 3u);
  CHECK_EQ(a.stats().partial_overlaps, 1u);
  CHECK_EQ(a.stats().late_joins, 1u);
  CHECK(r.gaps.empty());
}

void test_hold_and_fill() {
  ArbiterConfig cfg;
  cfg.hold_ns = 1000;
  Arbiter a(cfg);
  Rec r;
  feed(a, r, 0, 100, seq_packet(1, 3));
  feed(a, r, 0, 200, seq_packet(6, 2));  // 4-5 missing on A: held
  CHECK(r.seqs == range(1, 3));
  CHECK_EQ(a.channel_info(0).held, 1u);
  feed(a, r, 1, 700, seq_packet(1, 5));  // B covers 1-5 (1-3 already seen)
  CHECK(r.seqs == range(1, 7));
  CHECK(r.gaps.empty());
  CHECK_EQ(a.stats().filled_holes, 1u);
  CHECK_EQ(a.stats().held_packets, 1u);
  feed(a, r, 1, 800, seq_packet(6, 2));  // B's copy of 6-7
  CHECK_EQ(a.stats().duplicate_packets, 1u);
  CHECK(r.seqs == range(1, 7));
}

void test_held_copy_upgrade() {
  // Both lines deliver packets ahead of a hole; the longer copy must be kept.
  ArbiterConfig cfg;
  cfg.hold_ns = 1000;
  Arbiter a(cfg);
  Rec r;
  feed(a, r, 0, 0, seq_packet(1, 1));
  feed(a, r, 0, 10, seq_packet(5, 1));   // A: 5
  feed(a, r, 1, 20, seq_packet(5, 3));   // B: 5-7
  feed(a, r, 1, 30, seq_packet(2, 3));   // B: 2-4 fills the hole
  CHECK(r.seqs == range(1, 7));
  CHECK(r.gaps.empty());
}

void test_hold_timeout() {
  ArbiterConfig cfg;
  cfg.hold_ns = 1000;
  Arbiter a(cfg);
  Rec r;
  feed(a, r, 0, 100, seq_packet(1, 1));
  feed(a, r, 0, 200, seq_packet(5, 2));  // 2-4 missing
  feed(a, r, 0, 300, seq_packet(7, 1));  // contiguous with the held packet, still held
  CHECK(r.seqs == range(1, 1));
  feed(a, r, 0, 1250, seq_packet(8, 1));  // 1050 ns after the hole appeared: declared lost
  CHECK_EQ(r.gaps.size(), 1u);
  CHECK(r.gaps[0] == std::make_pair(2u, 4u));
  CHECK(r.causes[0] == GapCause::HoldTimeout);
  CHECK(r.seqs == (std::vector<std::uint32_t>{1, 5, 6, 7, 8}));
  // The gap is reported before any later message is applied.
  CHECK((r.log == std::vector<std::string>{"m1", "g2-4", "m5", "m6", "m7", "m8"}));
  CHECK_EQ(a.stats().missing_messages, 3u);
  // Late copy of the lost messages: ignored as duplicates.
  feed(a, r, 1, 1300, seq_packet(2, 3));
  CHECK_EQ(r.seqs.size(), 5u);

  // After the first hole is filled, the next hole's timer runs from when that
  // hole became known (its packet's arrival), not from the fill.
  Arbiter f(cfg);
  Rec rf;
  feed(f, rf, 0, 0, seq_packet(1, 1));
  feed(f, rf, 0, 100, seq_packet(4, 1));  // hole 2-3
  feed(f, rf, 0, 200, seq_packet(7, 1));  // hole 5-6
  feed(f, rf, 1, 900, seq_packet(2, 2));  // fills 2-3
  CHECK(rf.seqs == range(1, 4));
  f.advance(1250, rf);
  CHECK_EQ(rf.gaps.size(), 1u);
  CHECK(!rf.gaps.empty() && rf.gaps[0] == std::make_pair(5u, 6u));
  CHECK(rf.seqs == (std::vector<std::uint32_t>{1, 2, 3, 4, 7}));

  // advance() expires holes without traffic; finish() declares what is left.
  Arbiter b(cfg);
  Rec rb;
  feed(b, rb, 0, 0, seq_packet(1, 1));
  feed(b, rb, 0, 10, seq_packet(3, 1));
  b.advance(500, rb);
  CHECK(rb.gaps.empty());
  b.advance(1010, rb);
  CHECK_EQ(rb.gaps.size(), 1u);
  CHECK(rb.seqs == (std::vector<std::uint32_t>{1, 3}));
  feed(b, rb, 0, 2000, seq_packet(5, 1));
  b.finish(rb);
  CHECK_EQ(rb.gaps.size(), 2u);
  CHECK(rb.causes[1] == GapCause::EndOfInput);
  CHECK(rb.seqs == (std::vector<std::uint32_t>{1, 3, 5}));

  // Overflow: too many held packets declares the hole immediately.
  ArbiterConfig small;
  small.max_held_packets = 2;
  Arbiter c(small);
  Rec rc;
  feed(c, rc, 0, 0, seq_packet(1, 1));
  feed(c, rc, 0, 1, seq_packet(3, 1));
  feed(c, rc, 0, 2, seq_packet(4, 1));
  CHECK(rc.gaps.empty());
  feed(c, rc, 0, 3, seq_packet(5, 1));
  CHECK_EQ(rc.gaps.size(), 1u);
  CHECK(rc.causes[0] == GapCause::Overflow);
  CHECK(rc.seqs == (std::vector<std::uint32_t>{1, 3, 4, 5}));
}

void test_heartbeat() {
  ArbiterConfig cfg;
  cfg.hold_ns = 1000;
  // Heartbeat at the last delivered message: nothing missing.
  Arbiter a(cfg);
  Rec r;
  feed(a, r, 0, 0, seq_packet(1, 3));
  feed(a, r, 0, 10, heartbeat(3));
  a.advance(1'000'000, r);
  CHECK(r.gaps.empty());
  CHECK_EQ(a.stats().heartbeats, 1u);

  // Heartbeat says 5 was sent: 4-5 lost unless the other line brings them.
  Arbiter b(cfg);
  Rec rb;
  feed(b, rb, 0, 0, seq_packet(1, 3));
  feed(b, rb, 0, 10, heartbeat(5));
  b.advance(500, rb);
  CHECK(rb.gaps.empty());
  b.advance(1100, rb);
  CHECK_EQ(rb.gaps.size(), 1u);
  CHECK(rb.gaps[0] == std::make_pair(4u, 5u));
  CHECK(rb.causes[0] == GapCause::Heartbeat);
  CHECK_EQ(b.stats().heartbeat_gaps, 1u);
  CHECK_EQ(b.channel_info(0).next_seq, 6u);

  // ...and when the other line does bring them in time, no gap.
  Arbiter c(cfg);
  Rec rc;
  feed(c, rc, 0, 0, seq_packet(1, 3));
  feed(c, rc, 0, 10, heartbeat(5));
  feed(c, rc, 1, 300, seq_packet(4, 2));
  c.advance(10'000, rc);
  CHECK(rc.gaps.empty());
  CHECK(rc.seqs == range(1, 5));
}

void test_sequence_reset() {
  for (const std::uint32_t first_data : {1u, 2u}) {  // both readings of the spec
    Arbiter a;
    Rec r;
    feed(a, r, 0, 0, seq_packet(500, 2));  // yesterday / mid-stream
    feed(a, r, 0, 10, seq_packet(503, 1));  // held (502 missing)
    const auto reset = Pkt().add(SequenceReset{1}).finish(1);
    feed(a, r, 0, 20, reset);
    CHECK_EQ(r.resets, 1u);
    CHECK_EQ(a.stats().dropped_held, 1u);
    feed(a, r, 1, 30, reset);  // B copy
    CHECK_EQ(r.resets, 1u);
    CHECK_EQ(a.stats().duplicate_resets, 1u);
    feed(a, r, 0, 40, seq_packet(first_data, 3));
    feed(a, r, 1, 50, seq_packet(first_data, 3));
    CHECK(r.gaps.empty());
    CHECK_EQ(r.seqs.size(), 5u);
    CHECK_EQ(r.seqs.back(), first_data + 2);
    CHECK_EQ(a.stats().reset_plus_one, first_data == 2 ? 1u : 0u);
  }
  // Reset followed by more messages in the same packet: they define the numbering.
  Arbiter a;
  Rec r;
  Pkt p;
  p.add(SequenceReset{1}).add(AddOrder{1, 2, 1000, 1, 0, '2', 0}).add(AddOrder{1, 3, 1000, 1, 0, '2', 0});
  feed(a, r, 0, 0, p.finish(1));
  CHECK_EQ(a.channel_info(0).next_seq, 4u);
  CHECK(r.seqs == range(2, 3));
  // A genuine second reset (well after the first) is accepted.
  ArbiterConfig cfg;
  cfg.reset_dedup_ns = 1000;
  Arbiter b(cfg);
  Rec rb;
  const auto reset = Pkt().add(SequenceReset{1}).finish(1);
  feed(b, rb, 0, 0, reset);
  feed(b, rb, 0, 10, seq_packet(2, 5));
  feed(b, rb, 0, 5000, reset);
  CHECK_EQ(rb.resets, 2u);
  feed(b, rb, 0, 5010, seq_packet(2, 1));
  CHECK_EQ(rb.seqs.size(), 6u);
}

// Randomized: two lines with different framing, independent drops, drops on
// both lines, and skew. Every message must be delivered at most once, in
// order; deliveries plus reported gaps must cover the stream exactly; with an
// unbounded hold, exactly the messages lost on both lines are reported.
void test_random_arbitration() {
  sim::Rng rng(12345);
  for (int round = 0; round < 40; ++round) {
    const std::uint32_t n = 3000 + static_cast<std::uint32_t>(rng.below(3000));
    const bool unbounded = round % 2 == 0;
    struct P {
      std::uint64_t t;
      std::uint8_t line;
      std::vector<std::uint8_t> bytes;
    };
    std::vector<P> packets;
    std::vector<bool> on_a(n + 1, false), on_b(n + 1, false);
    const double drop_a = rng.real() * 0.1, drop_b = rng.real() * 0.1, drop_both = rng.real() * 0.02;
    std::set<std::uint32_t> lost_both;
    for (std::uint32_t s = 1; s <= n;) {
      const std::uint32_t c = std::min<std::uint32_t>(1 + static_cast<std::uint32_t>(rng.below(8)), n - s + 1);
      if (rng.chance(drop_both))
        for (std::uint32_t k = s; k < s + c; ++k) lost_both.insert(k);
      s += c;
    }
    for (int line = 0; line < 2; ++line) {
      std::uint64_t t = line ? rng.below(3000) : 0;
      for (std::uint32_t s = 1; s <= n;) {
        const std::uint32_t c = std::min<std::uint32_t>(1 + static_cast<std::uint32_t>(rng.below(8)), n - s + 1);
        bool lost = rng.chance(line ? drop_b : drop_a);
        for (std::uint32_t k = s; k < s + c; ++k) lost |= lost_both.count(k) > 0;
        t += 100 + rng.below(400);
        if (!lost) {
          packets.push_back({t, static_cast<std::uint8_t>(line), seq_packet(s, c)});
          for (std::uint32_t k = s; k < s + c; ++k) (line ? on_b : on_a)[k] = true;
        }
        s += c;
      }
      // a trailing heartbeat so a lost tail is noticed
      packets.push_back({t + 1000, static_cast<std::uint8_t>(line), heartbeat(n)});
    }
    std::stable_sort(packets.begin(), packets.end(), [](const P& x, const P& y) { return x.t < y.t; });
    // Make sure the first packet starts the stream at 1 (otherwise the late join
    // would legitimately skip the earlier messages).
    const auto first = std::find_if(packets.begin(), packets.end(), [](const P& p) {
      return decode_packet_header(p.bytes.data()).msg_count && decode_packet_header(p.bytes.data()).seq_num == 1;
    });
    if (first == packets.end()) continue;
    std::rotate(packets.begin(), first, first + 1);

    ArbiterConfig cfg;
    cfg.hold_ns = unbounded ? ~0ull / 2 : 1500;
    Arbiter a(cfg);
    Rec r;
    for (const auto& p : packets) a.on_datagram(0, p.line, p.t, p.bytes.data(), p.bytes.size(), r);
    a.finish(r);

    CHECK_EQ(r.mismatched_ids, 0u);
    bool increasing = true;
    for (std::size_t i = 1; i < r.seqs.size(); ++i) increasing &= r.seqs[i] > r.seqs[i - 1];
    CHECK(increasing);
    std::vector<int> covered(n + 1, 0);
    for (auto s : r.seqs) covered[s]++;
    for (auto [f, l] : r.gaps)
      for (std::uint32_t s = f; s <= l; ++s) covered[s]++;
    bool exact = true;
    for (std::uint32_t s = 1; s <= n; ++s) exact &= covered[s] == 1;
    CHECK(exact);
    std::uint64_t missing = 0;
    for (std::uint32_t s = 1; s <= n; ++s) missing += !on_a[s] && !on_b[s];
    if (unbounded) {
      CHECK_EQ(a.stats().missing_messages, missing);
      CHECK_EQ(r.seqs.size(), n - missing);
    } else {
      CHECK(a.stats().missing_messages >= missing);
    }
  }
}

// ---------------------------------------------------------------- spread table

void test_spread_table() {
  const SpreadTable t = part_a_pre_2025();
  CHECK_EQ(*t.index_of(10), 0);
  CHECK_EQ(*t.index_of(11), 1);
  CHECK_EQ(*t.index_of(250), 240);
  CHECK_EQ(*t.index_of(255), 241);
  CHECK(!t.index_of(251));
  CHECK_EQ(*t.index_of(500), 290);
  CHECK_EQ(*t.index_of(510), 291);
  CHECK_EQ(*t.index_of(10'000), 1240);
  CHECK_EQ(*t.index_of(10'020), 1241);
  CHECK(!t.index_of(10'010));
  CHECK(!t.index_of(9));
  CHECK(!t.index_of(9'995'001));
  CHECK_EQ(t.ticks(), 10'340);
  CHECK_EQ(*t.index_of(9'995'000), 10'339);
  CHECK_EQ(t.step_at(250), 1);
  CHECK_EQ(t.step_at(251), 5);
  CHECK_EQ(t.step_at(512'500), 500);
  bool roundtrip = true;
  for (std::int32_t i = 0; i < t.ticks(); ++i) roundtrip &= t.index_of(t.price_at(i)) == i;
  CHECK(roundtrip);

  const auto tables = parse_spread_tables("# test\n1 10 250:1 500:5 10000:10\n\n7 100 1000:100  # tail\n");
  CHECK_EQ(tables.size(), 2u);
  CHECK_EQ(tables.at(1).ticks(), 241 + 50 + 950);
  CHECK_EQ(*tables.at(7).index_of(1000), 9);
  bool threw = false;
  try {
    parse_spread_tables("1 10 255:10\n");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// ---------------------------------------------------------------- adapter

SecurityDefinition secdef(std::uint32_t code, const char* spread, std::int32_t prev_close) {
  SecurityDefinition d{};
  d.security_code = code;
  std::memcpy(d.market_code, "MAIN", 4);
  d.spread_table_code[0] = spread[0];
  d.spread_table_code[1] = spread[1];
  std::memset(d.short_name, ' ', sizeof(d.short_name));
  d.lot_size = 100;
  d.previous_closing_price = prev_close;
  return d;
}

void test_adapter() {
  using Book = book::MapStdBook;
  Book book;
  BookAdapter<Book> ad(book);
  Arbiter arb;
  std::uint32_t seq = 1;
  const auto send = [&](std::uint32_t channel, Pkt p) {
    const std::uint32_t n = p.n;
    const auto b = p.finish(seq);
    arb.on_datagram(channel, 0, seq, b.data(), b.size(), ad);
    seq += n;
  };
  // Channels are independent sequence spaces; keep one counter per channel.
  std::uint32_t seq2 = 1;
  const auto send2 = [&](Pkt p) {
    const std::uint32_t n = p.n;
    const auto b = p.finish(seq2);
    arb.on_datagram(2, 0, seq2, b.data(), b.size(), ad);
    seq2 += n;
  };

  Pkt defs;
  defs.add(secdef(700, "01", 40'000));  // HK$40: Part A spread 0.05
  send(1, defs);
  CHECK(ad.security(700).defined);
  CHECK_EQ(ad.security(700).spread_table, 1);

  // Reference: the same operations applied directly to an L3 book.
  Book ref;
  ref.set_tick(700, 50);
  ref.set_tick(700 + kOddLotOffset, 50);

  Pkt p1;
  p1.add(AddOrder{700, 1, 40'000, 100, 0, '2', 0})
      .add(AddOrder{700, 2, 40'000, 200, 0, '2', 0})
      .add(AddOrder{700, 3, 40'000, 300, 0, '2', 0})
      .add(AddOrder{700, 4, 40'050, 500, 1, '2', 0})
      .add(AddOrder{700, 5, 40'010, 100, 1, '2', 0});  // off grid (step 0.05)
  send(1, p1);
  ref.add(700, 1, Side::Buy, 40'000, 100);
  ref.add(700, 2, Side::Buy, 40'000, 200);
  ref.add(700, 3, Side::Buy, 40'000, 300);
  ref.add(700, 4, Side::Sell, 40'050, 500);
  ref.add(700, 5, Side::Sell, 40'010, 100);
  CHECK_EQ(ad.stats().off_grid_price, 1u);

  Pkt p2;
  p2.add(ModifyOrder{700, 1, 50, 0, 0})       // decrease: keeps priority
      .add(ModifyOrder{700, 2, 250, 0, 0})    // increase: to the back of the queue
      .add(Trade{700, 1, 40'050, 200, 0, 0})  // informational only
      .add(ModifyOrder{700, 4, 300, 1, 0})    // remaining after the trade
      .add(ModifyOrder{700, 3, 300, 1, 0})    // wrong side on the wire (qty unchanged)
      .add(DeleteOrder{700, 5, 0})            // wrong side on the wire
      .add(DeleteOrder{700, 99, 0});          // unknown
  send(1, p2);
  ref.modify(700, 1, 40'000, 50, true);
  ref.modify(700, 2, 40'000, 250, false);
  ref.modify(700, 4, 40'050, 300, true);
  ref.modify(700, 3, 40'000, 300, true);
  ref.remove(700, 5);
  CHECK_EQ(ad.stats().modify_increase, 1u);
  CHECK_EQ(ad.stats().side_mismatch, 2u);
  CHECK_EQ(ad.stats().trades, 1u);
  CHECK_EQ(book.stats().unknown_order, 1u);
  CHECK_EQ(book.checksum(), ref.checksum());  // same queue order
  {
    const auto bid = book.depth(700, Side::Buy, 5);
    CHECK_EQ(bid.size(), 1u);
    CHECK_EQ(bid[0].qty, 600u);
    CHECK_EQ(bid[0].count, 3u);
    const auto ask = book.depth(700, Side::Sell, 5);
    CHECK_EQ(ask.size(), 1u);
    CHECK_EQ(ask[0].qty, 300u);
  }

  // Odd-lot book is separate from the board-lot book; same OrderId allowed.
  Pkt p3;
  p3.add(AddOddLotOrder{700, 1, 40'000, 30, 1234, 0}).add(AddOrder{0, 0, 0, 10, 0, '1', 0});  // market order
  send(1, p3);
  ref.add(700 + kOddLotOffset, 1, Side::Buy, 40'000, 30);
  ref.add(0, 0, Side::Buy, 0, 10);
  CHECK_EQ(ad.stats().market_orders, 1u);
  const auto odd = book.depth(700 + kOddLotOffset, Side::Buy, 1);
  CHECK(odd.size() == 1 && odd[0].qty == 30u);
  const auto board = book.depth(700, Side::Buy, 1);
  CHECK(board.size() == 1 && board[0].qty == 600u && board[0].count == 3u);
  CHECK_EQ(book.checksum(), ref.checksum());
  CHECK_EQ(book.state_checksum(), ref.state_checksum());

  // Another security on channel 2; a Sequence Reset on channel 1 must not touch it.
  Pkt q;
  q.add(secdef(5, "01", 1'000)).add(AddOrder{5, 1, 1'000, 1000, 0, '2', 0});
  send2(q);
  Pkt r1;
  r1.add(SequenceReset{1});
  {
    const auto b = r1.finish(1);
    arb.on_datagram(1, 0, 5'000'000'000ull, b.data(), b.size(), ad);
  }
  CHECK_EQ(ad.stats().channel_clears, 1u);
  CHECK(book.depth(700, Side::Buy, 1).empty());
  CHECK(book.depth(700 + kOddLotOffset, Side::Buy, 1).empty());
  CHECK(!ad.security(700).defined);
  CHECK_EQ(book.depth(5, Side::Buy, 1).size(), 1u);

  // DR Signal 1 clears everything.
  Pkt dr;
  dr.add(DisasterRecoverySignal{1});
  send2(dr);
  CHECK_EQ(ad.stats().dr_clears, 1u);
  CHECK(book.depth(5, Side::Buy, 1).empty());
  CHECK_EQ(book.order_count(), 0u);
}

// ---------------------------------------------------------------- refresh recovery

struct RecoveryRec : NullVisitor {
  std::vector<std::string> log;
  void on_add(const MsgContext& c, const AddOrder& m) {
    const char* tag = c.source == Source::Snapshot ? "S" : c.source == Source::Buffered ? "B" : "R";
    log.push_back(tag + std::to_string(c.source == Source::Snapshot ? m.order_id : c.seq));
  }
  void on_channel_clear(std::uint32_t ch) { log.push_back("clear" + std::to_string(ch)); }
  void on_channel_state(std::uint32_t ch, bool live) { log.push_back((live ? "up" : "down") + std::to_string(ch)); }
  void on_gap(std::uint32_t, std::uint32_t first, std::uint32_t last, GapCause) {
    log.push_back("g" + std::to_string(first) + "-" + std::to_string(last));
  }
};

std::vector<std::uint8_t> refresh_packet(std::uint32_t seq, std::vector<OrderId> ids, std::int64_t last_seq = -1) {
  Pkt p;
  for (const OrderId id : ids) p.add(AddOrder{1, id, 1000, 100, 0, '2', 0});
  if (last_seq >= 0) p.add(RefreshComplete{static_cast<std::uint32_t>(last_seq)});
  return p.finish(seq);
}

void test_recovery_late_join() {
  RecoveryRec rec;
  SnapshotSync<RecoveryRec> sync(rec);
  sync.add_refresh_channel(1, 0);
  Arbiter arb;
  const auto rt = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb.on_datagram(0, 0, t, b.data(), b.size(), sync); };
  const auto rf = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb.on_datagram(1, 0, t, b.data(), b.size(), sync); };

  rt(1, seq_packet(10, 3));                // joined mid-stream: 10..12 buffered
  CHECK(!sync.is_live(0));
  rf(2, refresh_packet(1, {}, 5));         // first Refresh Complete: start collecting
  rf(3, refresh_packet(2, {100, 101}));
  rf(4, refresh_packet(4, {}, 8));         // synced to 8 but buffer starts at 10: hole at 9, skip
  rt(5, seq_packet(13, 2));
  rf(6, refresh_packet(5, {200}));
  rf(7, refresh_packet(6, {}, 11));        // synced to 11: drop 10..11, replay 12..14
  CHECK(sync.is_live(0));
  rt(8, seq_packet(15, 1));
  rf(9, refresh_packet(7, {300}, 15));     // live: ignored
  sync.finish();

  const std::vector<std::string> want = {"down0", "clear0", "S200", "B12", "B13", "B14", "up0", "R15"};
  CHECK(rec.log == want);
  const RecoveryStats& st = sync.stats();
  CHECK_EQ(st.recoveries_late_join, 1u);
  CHECK_EQ(st.snapshots_complete, 2u);
  CHECK_EQ(st.snapshots_too_old, 1u);
  CHECK_EQ(st.snapshot_messages, 1u);
  CHECK_EQ(st.buffered_discarded, 2u);
  CHECK_EQ(st.buffered_applied, 3u);
  CHECK_EQ(st.recovered, 1u);
  CHECK_EQ(st.refresh_ignored, 2u);
  CHECK_EQ(st.still_recovering, 0u);
}

void test_recovery_gaps() {
  RecoveryRec rec;
  SnapshotSync<RecoveryRec> sync(rec);
  sync.add_refresh_channel(1, 0);
  ArbiterConfig cfg;
  cfg.hold_ns = 100;
  Arbiter arb(cfg);
  const auto rt = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb.on_datagram(0, 0, t, b.data(), b.size(), sync); };
  const auto rf = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb.on_datagram(1, 0, t, b.data(), b.size(), sync); };

  rt(0, Pkt().add(SequenceReset{1}).add(AddOrder{1, 2, 1000, 100, 0, '2', 0}).finish(1));  // start of day: live
  rt(1, seq_packet(3, 2));
  rf(2, refresh_packet(1, {}, 3));         // live: ignored
  rt(10, seq_packet(6, 1));                // 5 missing: held
  arb.advance(200, sync);                  // gap 5-5 declared -> recovery (needs LastSeqNum >= 5), 6 buffered
  CHECK(!sync.is_live(0));
  rf(210, refresh_packet(2, {}, 3));       // Refresh Complete: start collecting
  rf(211, refresh_packet(3, {300}));
  rf(212, refresh_packet(5, {}, 6));       // refresh 4 missing: held
  arb.advance(400, sync);                  // refresh gap: the snapshot is broken; 5's Refresh Complete restarts collecting
  rf(410, refresh_packet(6, {400}, 4));    // synced to 4 < 5: too old
  rf(411, refresh_packet(8, {500}));
  rf(412, refresh_packet(9, {}, 6));       // synced to 6: apply, buffered 6 already covered
  CHECK(sync.is_live(0));
  rt(413, seq_packet(7, 1));
  rt(414, Pkt().add(DisasterRecoverySignal{2}).finish(8));  // DR completed: rebuild from refresh
  CHECK(!sync.is_live(0));
  rt(415, seq_packet(9, 1));               // buffered
  rf(416, refresh_packet(10, {}, 8));
  rf(417, refresh_packet(11, {600}, 9));   // synced to 9: replay nothing
  rt(418, seq_packet(10, 1));
  sync.finish();

  const std::vector<std::string> want = {"R2",    "R3",   "R4",   "g5-5", "down0", "clear0", "S500", "up0",
                                         "R7",    "down0", "clear0", "S600", "up0",  "R10"};
  CHECK(rec.log == want);
  const RecoveryStats& st = sync.stats();
  CHECK_EQ(st.recoveries_gap, 1u);
  CHECK_EQ(st.recoveries_dr, 1u);
  CHECK_EQ(st.snapshots_broken, 1u);
  CHECK_EQ(st.snapshots_too_old, 1u);
  CHECK_EQ(st.buffered_discarded, 2u);
  CHECK_EQ(st.buffered_applied, 0u);
  CHECK_EQ(st.recovered, 2u);
  CHECK_EQ(st.still_recovering, 0u);

  // A gap while recovering voids the buffer and raises the bar for the snapshot.
  RecoveryRec rec2;
  SnapshotSync<RecoveryRec> sync2(rec2);
  sync2.add_refresh_channel(1, 0);
  Arbiter arb2(cfg);
  const auto rt2 = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb2.on_datagram(0, 0, t, b.data(), b.size(), sync2); };
  const auto rf2 = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb2.on_datagram(1, 0, t, b.data(), b.size(), sync2); };
  rt2(0, seq_packet(20, 2));               // late join: 20, 21 buffered
  rt2(1, heartbeat(23));                   // 22..23 missing, nothing after them buffered
  arb2.advance(500, sync2);                // gap -> buffer (20, 21) dropped; the snapshot must reach 23
  rf2(501, refresh_packet(1, {}, 0));
  rf2(502, refresh_packet(2, {700}, 22));  // too old (would lose 23)
  rf2(503, refresh_packet(4, {800}, 23));  // apply
  rt2(504, seq_packet(24, 1));
  sync2.finish();
  const std::vector<std::string> want2 = {"down0", "g22-23", "clear0", "S800", "up0", "R24"};
  CHECK(rec2.log == want2);
  CHECK_EQ(sync2.stats().buffered_discarded, 2u);
  CHECK_EQ(sync2.stats().snapshots_too_old, 1u);

  // Tail gap on a live channel, found by a heartbeat: nothing is buffered, so
  // only the gap's end tells a stale snapshot apart.
  RecoveryRec rec5;
  SnapshotSync<RecoveryRec> sync5(rec5);
  sync5.add_refresh_channel(1, 0);
  Arbiter arb5(cfg);
  const auto rt5 = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb5.on_datagram(0, 0, t, b.data(), b.size(), sync5); };
  const auto rf5 = [&](std::uint64_t t, const std::vector<std::uint8_t>& b) { arb5.on_datagram(1, 0, t, b.data(), b.size(), sync5); };
  rt5(0, Pkt().add(SequenceReset{1}).add(AddOrder{1, 2, 1000, 100, 0, '2', 0}).finish(1));
  rt5(1, heartbeat(4));                    // 3..4 missing
  arb5.advance(500, sync5);
  rf5(501, refresh_packet(1, {}, 0));
  rf5(502, refresh_packet(2, {900}, 3));   // too old (would lose 4)
  rf5(503, refresh_packet(4, {901}, 4));   // apply
  sync5.finish();
  const std::vector<std::string> want5 = {"R2", "g3-4", "down0", "clear0", "S901", "up0"};
  CHECK(rec5.log == want5);
  CHECK_EQ(sync5.stats().snapshots_too_old, 1u);

  // Never recovered: reported by finish().
  RecoveryRec rec3;
  SnapshotSync<RecoveryRec> sync3(rec3);
  sync3.add_refresh_channel(1, 0);
  Arbiter arb3;
  const auto b = seq_packet(50, 4);
  arb3.on_datagram(0, 0, 0, b.data(), b.size(), sync3);
  sync3.finish();
  CHECK_EQ(sync3.stats().still_recovering, 1u);
  CHECK_EQ(sync3.stats().pending_at_end, 4u);

  // Without a refresh mapping everything passes straight through.
  RecoveryRec rec4;
  SnapshotSync<RecoveryRec> sync4(rec4);
  Arbiter arb4;
  arb4.on_datagram(0, 0, 0, b.data(), b.size(), sync4);
  const std::vector<std::string> want4 = {"R50", "R51", "R52", "R53"};
  CHECK(rec4.log == want4);
}

// ---------------------------------------------------------------- end to end

struct CaptureOut {
  struct P {
    int line;
    std::uint64_t ts;
    std::vector<std::uint8_t> bytes;
  };
  std::vector<P> packets;
  void packet(int line, std::uint64_t ts, const std::uint8_t* p, std::size_t n) {
    packets.push_back({line, ts, std::vector<std::uint8_t>(p, p + n)});
  }
};

struct XdpCapture {
  std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> packets;
  void packet(std::uint64_t ts, const std::uint8_t* p, std::size_t n) { packets.push_back({ts, {p, p + n}}); }
};

void test_translation_equivalence() {
  sim::GenConfig cfg;
  cfg.symbols = 40;
  cfg.messages = 150'000;
  cfg.target_orders = 400;
  cfg.symbol_clear_prob = 0.0005;
  cfg.seed = 99;

  // The XDP order flow, once.
  XdpCapture xdp_cap;
  {
    sim::PacketBuilder<XdpCapture> pb(xdp_cap, cfg.max_msgs_per_packet, cfg.seed);
    sim::FlowGenerator<sim::PacketBuilder<XdpCapture>> gen(cfg, pb);
    gen.run();
  }

  // Reference: XDP events with prices rescaled to 3 decimals (scale 4 -> 3).
  using Book = book::MapStdBook;
  Book ref;
  {
    std::vector<book::Event> ev;
    xdp::EventRecorder rec(ev, xdp::TickPolicy::Cent);
    xdp::SequenceTracker seq;
    xdp::DecodeStats st;
    for (const auto& [ts, b] : xdp_cap.packets) xdp::process_datagram(seq, 1, b.data(), b.size(), rec, st);
    for (auto e : ev) {
      e.price /= 10;
      book::apply(ref, e);
    }
  }
  CHECK(ref.order_count() > 1000);

  // checksum() covers every book slot, so build no odd-lot books (the
  // reference has none).
  AdapterConfig acfg_books;
  acfg_books.odd_lot = false;

  // 0: line A only; 1: A drops 5%, B complete; 2: B drops 5%, A complete;
  // 3: both lines lose the same messages (real gaps).
  for (const int scenario : {0, 1, 2, 3}) {
    tools::OmdcLineConfig lc;
    lc.line_b = scenario > 0;
    lc.drop_a = scenario == 1 ? 0.05 : 0;
    lc.drop_b = scenario == 2 ? 0.05 : 0;
    lc.drop_both = scenario == 3 ? 0.002 : 0;
    lc.skew_ns = 2'000;
    CaptureOut out;
    tools::OmdcLines<CaptureOut> lines(out, lc);
    tools::XdpToOmdc<tools::OmdcLines<CaptureOut>> tr(lines);
    for (const auto& [ts, b] : xdp_cap.packets) tr.packet(ts, b.data(), b.size());
    lines.finish();
    std::stable_sort(out.packets.begin(), out.packets.end(),
                     [](const CaptureOut::P& a, const CaptureOut::P& b) { return a.ts < b.ts; });

    ArbiterConfig acfg;
    acfg.hold_ns = 50'000;
    Book book;
    BookAdapter<Book> ad(book, acfg_books);
    Arbiter arb(acfg);
    for (const auto& p : out.packets)
      arb.on_datagram(0, static_cast<std::uint8_t>(p.line), p.ts, p.bytes.data(), p.bytes.size(), ad);
    arb.finish(ad);

    // Events path (what obl_bench replays) must agree with the adapter.
    std::vector<book::Event> ev;
    {
      EventRecorder rec(ev, acfg_books);
      Arbiter arb2(acfg);
      for (const auto& p : out.packets)
        arb2.on_datagram(0, static_cast<std::uint8_t>(p.line), p.ts, p.bytes.data(), p.bytes.size(), rec);
      arb2.finish(rec);
    }
    Book replay;
    for (const auto& e : ev) book::apply(replay, e);
    CHECK_EQ(replay.checksum(), book.checksum());

    if (scenario < 3) {
      CHECK_EQ(arb.stats().gaps, 0u);
      CHECK_EQ(book.stats().unknown_order, 0u);
      CHECK_EQ(book.stats().duplicate_add, 0u);
      CHECK_EQ(ad.stats().side_mismatch, 0u);
      CHECK_EQ(book.checksum(), ref.checksum());  // identical, including queue order
      if (scenario == 1) {  // line A (first) loses packets: B fills the holes
        CHECK(arb.stats().held_packets > 0);
        CHECK(arb.stats().filled_holes > 0);
        CHECK(arb.stats().partial_overlaps > 0);
      }
    } else {
      CHECK(arb.stats().gaps > 0);
      CHECK_EQ(arb.stats().missing_messages, lines.stats().lost_messages);
      CHECK(book.checksum() != ref.checksum());
    }
  }
}

// Real-time (lines 0/1) plus refresh (lines 2/3) through one Arbiter and
// SnapshotSync: a receiver that joins late, or loses messages on both lines,
// must end with exactly the lossless book (queue order included).
void test_recovery_end_to_end() {
  sim::GenConfig cfg;
  cfg.symbols = 30;
  cfg.messages = 120'000;
  cfg.target_orders = 300;
  cfg.symbol_clear_prob = 0.0005;
  cfg.seed = 1234;
  XdpCapture xdp_cap;
  {
    sim::PacketBuilder<XdpCapture> pb(xdp_cap, cfg.max_msgs_per_packet, cfg.seed);
    sim::FlowGenerator<sim::PacketBuilder<XdpCapture>> gen(cfg, pb);
    gen.run();
  }
  using Book = book::MapStdBook;
  AdapterConfig acfg_books;
  acfg_books.odd_lot = false;

  // 0: lossless, from the start (reference); 1: joins at 40% of the session;
  // 2: real-time gaps; 3: real-time gaps and a lossy refresh channel.
  std::uint64_t ref_checksum = 0;
  for (const int scenario : {0, 1, 2, 3}) {
    tools::OmdcLineConfig lc;
    lc.line_b = true;
    lc.drop_a = 0.01;
    lc.drop_both = scenario >= 2 ? 0.001 : 0;
    lc.seed = 11 + scenario;
    tools::OmdcLineConfig rc = lc;
    rc.first_line = 2;
    rc.drop_both = scenario == 3 ? 0.02 : 0;
    rc.seed = 101 + scenario;
    CaptureOut out;
    tools::OmdcLines<CaptureOut> lines(out, lc), refresh(out, rc);
    tools::XdpToOmdc<tools::OmdcLines<CaptureOut>> tr(lines);
    tools::OmdcRefreshConfig rcfg;
    rcfg.every = 4'000;
    rcfg.msgs_per_batch = 40;
    tr.enable_refresh(refresh, rcfg);
    for (const auto& [ts, b] : xdp_cap.packets) tr.packet(ts, b.data(), b.size());
    tr.finish();
    CHECK(tr.snapshots() > 10);
    std::stable_sort(out.packets.begin(), out.packets.end(),
                     [](const CaptureOut::P& a, const CaptureOut::P& b) { return a.ts < b.ts; });
    const std::uint64_t join_ts = scenario == 1 ? out.packets[out.packets.size() * 2 / 5].ts : 0;

    ArbiterConfig acfg;
    acfg.hold_ns = 50'000;
    Book book;
    BookAdapter<Book> ad(book, acfg_books);
    SnapshotSync<BookAdapter<Book>> sync(ad);
    sync.add_refresh_channel(1, 0);
    std::vector<book::Event> ev;
    EventRecorder rec(ev, acfg_books);
    SnapshotSync<EventRecorder> sync_ev(rec);
    sync_ev.add_refresh_channel(1, 0);
    Arbiter arb(acfg), arb_ev(acfg);
    for (const auto& p : out.packets) {
      if (p.ts < join_ts) continue;
      const std::uint32_t ch = p.line < 2 ? 0 : 1;
      const auto line = static_cast<std::uint8_t>(p.line % 2);
      arb.on_datagram(ch, line, p.ts, p.bytes.data(), p.bytes.size(), sync);
      arb_ev.on_datagram(ch, line, p.ts, p.bytes.data(), p.bytes.size(), sync_ev);
    }
    arb.finish(sync);
    arb_ev.finish(sync_ev);
    sync.finish();
    const RecoveryStats& st = sync.stats();
    Book replay;
    for (const auto& e : ev) book::apply(replay, e);

    CHECK_EQ(st.still_recovering, 0u);
    CHECK_EQ(book.stats().duplicate_add, 0u);
    CHECK_EQ(ad.stats().side_mismatch, 0u);
    CHECK_EQ(replay.checksum(), book.checksum());
    if (scenario == 0) {
      ref_checksum = book.checksum();
      CHECK(book.order_count() > 1000);
      CHECK_EQ(st.recovered, 0u);
      CHECK_EQ(book.stats().unknown_order, 0u);
      CHECK(st.refresh_ignored > 0);
      continue;
    }
    CHECK_EQ(book.checksum(), ref_checksum);
    CHECK(st.recovered > 0);
    CHECK(st.snapshot_messages > 0);
    if (scenario == 1) {
      CHECK_EQ(st.recoveries_late_join, 1u);
      CHECK_EQ(st.recovered, 1u);
      CHECK_EQ(book.stats().unknown_order, 0u);
      CHECK(st.buffered_applied > 0);
    } else {
      CHECK(arb.stats().gaps > 0);
      CHECK_EQ(st.recoveries_gap, st.recovered);
    }
    if (scenario == 3) CHECK(st.snapshots_broken > 0);
    std::printf("  recovery scenario %d: recovered %llu, snapshots complete %llu (too old %llu, broken %llu), "
                "buffered applied %llu / discarded %llu\n",
                scenario, static_cast<unsigned long long>(st.recovered),
                static_cast<unsigned long long>(st.snapshots_complete),
                static_cast<unsigned long long>(st.snapshots_too_old),
                static_cast<unsigned long long>(st.snapshots_broken),
                static_cast<unsigned long long>(st.buffered_applied),
                static_cast<unsigned long long>(st.buffered_discarded));
  }
}

}  // namespace

int main() {
  test_layouts();
  test_validation();
  test_spec_example();
  test_hold_and_fill();
  test_held_copy_upgrade();
  test_hold_timeout();
  test_heartbeat();
  test_sequence_reset();
  test_random_arbitration();
  test_spread_table();
  test_adapter();
  test_translation_equivalence();
  test_recovery_late_join();
  test_recovery_gaps();
  test_recovery_end_to_end();
  return test_result("test_omdc");
}
