// obl_gen: write a synthetic NYSE XDP Integrated Feed or HKEX OMD-C SF capture (pcap).
//
//   obl_gen --out data/synth.pcap [--messages 5e6] [--symbols 200] [--seed 42]
//           [--target-orders 1500] [--zipf 1.0] [--far 0.01] [--clear 0]
//           [--ab]   also write every packet on a B line (second multicast group)
//
//   OMD-C (same order flow, translated; see tools/omdc_synth.hpp):
//   obl_gen --format omdc --out data/omdc.pcap [...] [--ab] [--skew-ns 2000]
//           [--drop-a P] [--drop-b P] [--drop-both P]
//           [--refresh-every N [--refresh-msgs K] [--drop-refresh P]]
//     --ab        line B frames the messages differently and arrives --skew-ns later
//     --drop-*    drop packets on one line (recoverable) or on both (a real gap)
//     --refresh-every  also write a refresh channel (port 51100, groups 233.238.3.1 /
//                 233.238.4.1 with --ab): a snapshot every N real-time messages, sent
//                 K messages per real-time packet; --drop-refresh drops refresh packets
//                 on both refresh lines (breaks the snapshot in flight)

#include <chrono>
#include <cstdio>

#include "args.hpp"
#include "obl/pcap/pcap.hpp"
#include "obl/sim/generator.hpp"
#include "omdc_synth.hpp"

namespace {

constexpr std::uint32_t kLineA = 0xE0003B01;  // 224.0.59.1
constexpr std::uint32_t kLineB = 0xE0003C01;  // 224.0.60.1
constexpr std::uint32_t kSource = 0x0A000001;
constexpr std::uint16_t kPort = 11001;

struct PcapOut {
  obl::pcap::Writer& w;
  bool ab;
  std::uint64_t bytes = 0;
  void packet(std::uint64_t ts, const std::uint8_t* p, std::size_t n) {
    w.write_udp(ts, kSource, kLineA, kPort, kPort, p, n);
    if (ab) w.write_udp(ts + 3000, kSource + 1, kLineB, kPort, kPort, p, n);
    bytes += n;
  }
};

constexpr std::uint32_t kOmdcLineA = 0xE9EE0101;  // 233.238.1.1
constexpr std::uint32_t kOmdcLineB = 0xE9EE0201;  // 233.238.2.1
constexpr std::uint32_t kOmdcRefreshA = 0xE9EE0301;  // 233.238.3.1
constexpr std::uint32_t kOmdcRefreshB = 0xE9EE0401;  // 233.238.4.1
constexpr std::uint16_t kOmdcPort = 51000;
constexpr std::uint16_t kOmdcRefreshPort = 51100;

// Lines 0/1: real-time A/B; 2/3: refresh A/B.
struct OmdcPcapOut {
  obl::pcap::Writer& w;
  std::uint64_t bytes = 0;
  void packet(int line, std::uint64_t ts, const std::uint8_t* p, std::size_t n) {
    static constexpr std::uint32_t groups[4] = {kOmdcLineA, kOmdcLineB, kOmdcRefreshA, kOmdcRefreshB};
    const std::uint16_t port = line < 2 ? kOmdcPort : kOmdcRefreshPort;
    w.write_udp(ts, kSource + static_cast<std::uint32_t>(line), groups[line & 3], port, port, p, n);
    bytes += n;
  }
};

int run_omdc(const obl::tools::Args& args, const obl::sim::GenConfig& cfg, const std::string& out) {
  using namespace obl;
  const auto t0 = std::chrono::steady_clock::now();
  pcap::Writer writer(out);
  OmdcPcapOut sink{writer};
  tools::OmdcLineConfig lc;
  lc.line_b = args.has("ab");
  lc.skew_ns = args.u64("skew-ns", lc.skew_ns);
  lc.drop_a = args.num("drop-a", 0);
  lc.drop_b = args.num("drop-b", 0);
  lc.drop_both = args.num("drop-both", 0);
  lc.seed = cfg.seed ^ 0x5EED;
  tools::OmdcLines<OmdcPcapOut> lines(sink, lc);
  tools::OmdcLineConfig rc = lc;
  rc.first_line = 2;
  rc.drop_a = rc.drop_b = 0;
  rc.drop_both = args.num("drop-refresh", 0);
  rc.seed = lc.seed ^ 0xF00D;
  tools::OmdcLines<OmdcPcapOut> refresh(sink, rc);
  tools::XdpToOmdc<tools::OmdcLines<OmdcPcapOut>> translate(lines);
  tools::OmdcRefreshConfig rcfg;
  rcfg.every = args.u64("refresh-every", 0);
  rcfg.msgs_per_batch = args.u64("refresh-msgs", rcfg.msgs_per_batch);
  if (rcfg.every) translate.enable_refresh(refresh, rcfg);
  sim::PacketBuilder<decltype(translate)> packets(translate, cfg.max_msgs_per_packet, cfg.seed);
  sim::FlowGenerator<decltype(packets)> gen(cfg, packets);
  gen.run();
  translate.finish();
  const auto& st = lines.stats();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("wrote %s: %llu OMD-C messages, line A %llu packets (%llu dropped), line B %llu packets (%llu dropped), "
              "%llu messages on neither line, %.1f MB payload, %llu live orders at end, %.1fs\n",
              out.c_str(), static_cast<unsigned long long>(st.messages), static_cast<unsigned long long>(st.packets_a),
              static_cast<unsigned long long>(st.dropped_a), static_cast<unsigned long long>(st.packets_b),
              static_cast<unsigned long long>(st.dropped_b), static_cast<unsigned long long>(st.lost_messages),
              sink.bytes / 1e6, static_cast<unsigned long long>(gen.live_orders()), secs);
  if (rcfg.every) {
    const auto& rs = refresh.stats();
    std::printf("refresh channel (port %u): %llu snapshots, %llu messages, line A %llu packets (%llu dropped)%s; "
                "decode with --refresh %u:%u\n",
                kOmdcRefreshPort, static_cast<unsigned long long>(translate.snapshots()),
                static_cast<unsigned long long>(rs.messages), static_cast<unsigned long long>(rs.packets_a),
                static_cast<unsigned long long>(rs.dropped_a), lc.line_b ? ", plus line B" : "", kOmdcRefreshPort,
                kOmdcPort);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  obl::tools::Args args(argc, argv);
  if (args.has("help")) {
    std::puts("usage: obl_gen --out FILE.pcap [--messages N] [--symbols N] [--seed N] [--target-orders N]\n"
              "               [--zipf S] [--far P] [--clear P] [--ab]\n"
              "               [--format omdc [--skew-ns N] [--drop-a P] [--drop-b P] [--drop-both P]\n"
              "                              [--refresh-every N [--refresh-msgs K] [--drop-refresh P]]]");
    return 0;
  }
  obl::sim::GenConfig cfg;
  cfg.messages = args.u64("messages", cfg.messages);
  cfg.symbols = static_cast<std::uint32_t>(args.u64("symbols", cfg.symbols));
  cfg.seed = args.u64("seed", cfg.seed);
  cfg.target_orders = static_cast<std::uint32_t>(args.u64("target-orders", cfg.target_orders));
  cfg.zipf_s = args.num("zipf", cfg.zipf_s);
  cfg.far_order_prob = args.num("far", cfg.far_order_prob);
  cfg.symbol_clear_prob = args.num("clear", cfg.symbol_clear_prob);
  const std::string out = args.str("out", "synth.pcap");
  if (args.str("format", "xdp") == "omdc") return run_omdc(args, cfg, out);

  const auto t0 = std::chrono::steady_clock::now();
  obl::pcap::Writer writer(out);
  PcapOut sink{writer, args.has("ab")};
  obl::sim::PacketBuilder<PcapOut> packets(sink, cfg.max_msgs_per_packet, cfg.seed);
  obl::sim::FlowGenerator<obl::sim::PacketBuilder<PcapOut>> gen(cfg, packets);
  gen.run();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("wrote %s: %llu messages in %llu packets (%.1f MB payload), %llu live orders at end, %.1fs\n",
              out.c_str(), static_cast<unsigned long long>(cfg.messages),
              static_cast<unsigned long long>(packets.packets()), sink.bytes / 1e6,
              static_cast<unsigned long long>(gen.live_orders()), secs);
  return 0;
}
