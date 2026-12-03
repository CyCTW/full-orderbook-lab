#pragma once
// Shared capture loading / decoding for obl_dump and obl_bench.

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "args.hpp"
#include <unordered_map>

#include "obl/omdc/decoder.hpp"
#include "obl/pcap/pcap.hpp"
#include "obl/xdp/decoder.hpp"
#include "obl/xdp/event_recorder.hpp"

namespace obl::tools {

enum class Format { Xdp, Omdc };

struct FeedOptions {
  Format format = Format::Xdp;
  int port = -1;              // only this UDP destination port (-1 = all)
  bool key_by_group = false;  // sequence-track per group:port instead of per port
  xdp::TickPolicy tick = xdp::TickPolicy::Cent;
  std::uint64_t hold_ns = 1'000'000;  // OMD-C: how long a hole waits for the other line

  explicit FeedOptions(const Args& a) {
    format = a.str("format", "xdp") == "omdc" ? Format::Omdc : Format::Xdp;
    port = static_cast<int>(a.num("port", -1));
    key_by_group = a.has("key-by-group");
    const std::string t = a.str("tick", "cent");
    tick = t == "mpv" ? xdp::TickPolicy::Mpv : t == "none" ? xdp::TickPolicy::None : xdp::TickPolicy::Cent;
    hold_ns = static_cast<std::uint64_t>(a.num("hold-us", 1000) * 1000);
  }

  bool accept(const pcap::Datagram& d) const { return port < 0 || d.dst_port == port; }
};

// Loads one or more captures and concatenates them in the given order
// (e.g. the hourly files of one session).
inline pcap::Capture load_capture(const std::vector<std::string>& paths) {
  const auto t0 = std::chrono::steady_clock::now();
  pcap::Capture cap;
  for (const auto& path : paths) {
    pcap::Capture part = pcap::load(path);
    if (cap.bytes.empty()) {
      cap = std::move(part);
      continue;
    }
    const std::size_t base = cap.bytes.size();
    if (base + part.bytes.size() > 0xFFFFFFFFull) throw std::runtime_error("combined captures exceed 4 GiB");
    cap.bytes.resize(base + part.bytes.size());
    if (!part.bytes.empty()) std::memcpy(cap.bytes.data() + base, part.bytes.data(), part.bytes.size());
    for (auto d : part.datagrams) {
      d.offset += static_cast<std::uint32_t>(base);
      cap.datagrams.push_back(d);
    }
    cap.frames += part.frames;
    cap.non_udp += part.non_udp;
    cap.truncated += part.truncated;
  }
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("capture %s%s: %.1f MB, %llu frames, %llu UDP datagrams, %llu non-UDP, %llu truncated (%.2fs)\n",
              paths.empty() ? "" : paths[0].c_str(), paths.size() > 1 ? (" (+" + std::to_string(paths.size() - 1) + " more)").c_str() : "",
              cap.bytes.size() / 1e6, static_cast<unsigned long long>(cap.frames),
              static_cast<unsigned long long>(cap.datagrams.size()),
              static_cast<unsigned long long>(cap.non_udp), static_cast<unsigned long long>(cap.truncated), s);
  return cap;
}

// Runs every accepted datagram through sequence arbitration + decoding.
template <class Visitor>
xdp::DecodeStats decode_capture(const pcap::Capture& cap, const FeedOptions& opt, Visitor& v) {
  xdp::DecodeStats st;
  xdp::SequenceTracker seq;
  for (const auto& d : cap.datagrams) {
    if (!opt.accept(d)) continue;
    xdp::process_datagram(seq, d.stream_key(opt.key_by_group), cap.payload(d), d.length, v, st);
  }
  return st;
}

// OMD-C: each stream key (UDP port, or group:port with --key-by-group) is one
// arbitration channel; the distinct multicast groups seen on it are its lines.
struct OmdcChannels {
  std::vector<std::uint64_t> keys;  // channel id -> stream key
  std::unordered_map<std::uint64_t, std::uint32_t> ids;
  std::unordered_map<std::uint64_t, std::uint8_t> lines;  // (channel, group) -> line id
  std::vector<std::uint8_t> line_count;

  std::uint32_t channel(std::uint64_t key) {
    const auto [it, inserted] = ids.try_emplace(key, static_cast<std::uint32_t>(keys.size()));
    if (inserted) {
      keys.push_back(key);
      line_count.push_back(0);
    }
    return it->second;
  }
  std::uint8_t line(std::uint32_t ch, std::uint32_t group) {
    const auto [it, inserted] = lines.try_emplace((std::uint64_t(ch) << 32) | group, line_count[ch]);
    if (inserted) ++line_count[ch];
    return it->second;
  }
};

template <class Visitor>
omdc::DecodeStats decode_capture_omdc(const pcap::Capture& cap, const FeedOptions& opt, Visitor& v,
                                      OmdcChannels* channels_out = nullptr) {
  omdc::ArbiterConfig cfg;
  cfg.hold_ns = opt.hold_ns;
  omdc::Arbiter arb(cfg);
  OmdcChannels channels;
  for (const auto& d : cap.datagrams) {
    if (!opt.accept(d)) continue;
    const std::uint32_t ch = channels.channel(d.stream_key(opt.key_by_group));
    arb.on_datagram(ch, channels.line(ch, d.dst_ip), d.ts_ns, cap.payload(d), d.length, v);
  }
  arb.finish(v);
  if (channels_out) *channels_out = std::move(channels);
  return arb.stats();
}

inline void print_decode_stats(const omdc::DecodeStats& st) {
  const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
  std::printf("packets %llu (heartbeats %llu, duplicates %llu, partial overlaps %llu, malformed %llu, "
              "trailing bytes %llu), messages %llu\n",
              u(st.packets), u(st.heartbeats), u(st.duplicate_packets), u(st.partial_overlaps),
              u(st.malformed_packets), u(st.trailing_bytes), u(st.messages));
  std::printf("arbitration: held %llu, holes filled by the other line %llu, gaps %llu (%llu msgs missing, "
              "%llu found via heartbeat)\n",
              u(st.held_packets), u(st.filled_holes), u(st.gaps), u(st.missing_messages), u(st.heartbeat_gaps));
  std::printf("resets %llu (duplicate %llu, data numbered NewSeqNo+1 after reset %llu), late joins %llu, "
              "short msgs %llu, bad side %llu\n",
              u(st.resets), u(st.duplicate_resets), u(st.reset_plus_one), u(st.late_joins), u(st.short_messages),
              u(st.bad_side));
}

inline void print_decode_stats(const xdp::DecodeStats& st) {
  std::printf("packets %llu (heartbeats %llu, duplicates %llu, malformed %llu), messages %llu, "
              "gaps %llu (%llu msgs missing), short msgs %llu\n",
              static_cast<unsigned long long>(st.packets), static_cast<unsigned long long>(st.heartbeats),
              static_cast<unsigned long long>(st.duplicate_packets),
              static_cast<unsigned long long>(st.malformed_packets), static_cast<unsigned long long>(st.messages),
              static_cast<unsigned long long>(st.gaps), static_cast<unsigned long long>(st.missing_messages),
              static_cast<unsigned long long>(st.short_messages));
}

}  // namespace obl::tools
