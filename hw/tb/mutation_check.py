#!/usr/bin/env python3
"""Checks the RTL testbench itself: plants one bug at a time in hw/rtl/,
rebuilds tb_omdc_frontend and expects `tb_omdc_frontend --quick` to fail.

    python3 hw/tb/mutation_check.py [build-dir]     (default: build)

The RTL sources are restored (and the testbench rebuilt) afterwards, also on
Ctrl-C. Every mutation must keep the RTL lint-clean (-Wall), otherwise the
build fails and the mutation is reported as "build failed", not as caught.
"""
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
RTL = ROOT / "hw" / "rtl"

# (description, file, original text, mutated text)
MUTATIONS = [
    ("partial overlap skips one message too few", "omdc_arbiter.sv",
     "start_stream(8'(eff_next - h_sn));", "start_stream(8'(eff_next - h_sn - 32'd1));"),
    ("held copy replaced only by one with 2+ more messages", "omdc_arbiter.sv",
     "if (key_found && key_cnt >= h_mc) begin", "if (key_found && key_cnt + 8'd1 >= h_mc) begin"),
    ("heartbeat placeholder replayed as data", "omdc_arbiter.sv",
     "if (srch_min_cnt == 8'd0) begin", "if (srch_min_cnt == 8'd0 && 1'b0) begin"),
    ("gap cause: heartbeat not reported", "omdc_arbiter.sv",
     "              tok_cause <= GAP_HEARTBEAT;", "              tok_cause <= gap_cause;"),
    ("no drain after an in-order packet", "omdc_arbiter.sv",
     "              if (srch_any) begin\n                drain_now <= p_ts;",
     "              if (1'b0) begin\n                drain_now <= p_ts;"),
    ("hold timeout 1 us late", "omdc_arbiter.sv",
     "now_in - ch_hole_since[c] >= cfg_hold_ns", "now_in - ch_hole_since[c] >= cfg_hold_ns + 64'd1000"),
    ("ports served in fixed order (not oldest first)", "omdc_arbiter.sv",
     "meta_empty[0] || (!meta_empty[1] && meta_ts_1 < meta_ts_0)", "meta_empty[0]"),
    ("frame drop discards one word of the next frame", "pkt_fifo.sv",
     "rp <= fmem[frp[4:0]];", "rp <= fmem[frp[4:0]] + 1'b1;"),
    ("splitter drops the first message after the skip", "omdc_split.sv",
     "if (n_mi >= c_skip) begin", "if (n_mi > c_skip) begin"),
    ("Add Order price read one byte off", "omdc_decode.sv",
     "OP_ADD;\n                ev_sec <= le32(i_buf, 4);\n                ev_id <= le64(i_buf, 8);\n"
     "                ev_price <= le32(i_buf, 16);",
     "OP_ADD;\n                ev_sec <= le32(i_buf, 4);\n                ev_id <= le64(i_buf, 8);\n"
     "                ev_price <= le32(i_buf, 17);"),
    ("UDP payload: 2-byte tail treated as a full word", "eth_udp_rx.sv",
     "short_last <= (udp_len_now[1:0] == 2'd1) || (udp_len_now[1:0] == 2'd2);",
     "short_last <= (udp_len_now[1:0] == 2'd1);"),
    ("VLAN tag: payload offset not shifted", "eth_udp_rx.sv",
     "wire [15:0] n = (vlan && w >= 16'd4) ? w - 16'd1 : w;", "wire [15:0] n = w;"),
]


def build(bdir):
    tb = bdir / "tb_omdc_frontend"
    if tb.exists():
        tb.unlink()
    subprocess.run(["cmake", "--build", str(bdir), "-j8", "--target", "tb_omdc_frontend"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return tb.exists()


def main():
    bdir = (ROOT / (sys.argv[1] if len(sys.argv) > 1 else "build")).resolve()
    originals = {f: (RTL / f).read_text() for f in {m[1] for m in MUTATIONS}}
    survived = 0
    try:
        for desc, f, a, b in MUTATIONS:
            src = originals[f]
            if src.count(a) != 1:
                print(f"  {desc:55s} pattern not found once in {f}")
                survived += 1
                continue
            (RTL / f).write_text(src.replace(a, b))
            if not build(bdir):
                verdict = "build failed"
                survived += 1
            else:
                try:
                    r = subprocess.run([str(bdir / "tb_omdc_frontend"), "--quick"], stdout=subprocess.DEVNULL,
                                       stderr=subprocess.DEVNULL, timeout=600)
                    verdict = "caught" if r.returncode != 0 else "SURVIVED"
                except subprocess.TimeoutExpired:
                    verdict = "caught (testbench timed out)"
                survived += verdict == "SURVIVED"
            print(f"  {desc:55s} {verdict}", flush=True)
            (RTL / f).write_text(src)
    finally:
        for f, src in originals.items():
            (RTL / f).write_text(src)
        build(bdir)
    print("all mutations caught" if survived == 0 else f"{survived} mutation(s) not caught")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
