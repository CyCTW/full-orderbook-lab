#!/usr/bin/env python3
"""Checks the RTL testbenches themselves: plants one bug at a time in hw/rtl/,
rebuilds the testbench of that file (book_engine.sv: tb_book_engine,
omdc_recovery.sv: tb_omdc_recovery, omdc_top.sv: tb_omdc_top, the front end:
tb_omdc_frontend) and expects `<tb> --quick` to fail.

    python3 hw/tb/mutation_check.py [build-dir] [frontend|book|rec|top]   (default: build, all)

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
    # book engine
    ("insert: tie goes to table 2", "book_engine.sv",
     "if (occ1_q < occ0_q) begin", "if (occ1_q <= occ0_q) begin"),
    ("insert: highest free way", "book_engine.sv",
     "for (int w = 3; w >= 0; w--)\n      if (!live(way(bkt, 2'(w)))) r = 2'(w);",
     "for (int w = 0; w < 4; w++)\n      if (!live(way(bkt, 2'(w)))) r = 2'(w);"),
    ("kick counter steps by 3", "book_engine.sv",
     "kick_ctr <= kick_ctr + 32'd1;", "kick_ctr <= kick_ctr + 32'd3;"),
    ("one kick fewer before the stash", "book_engine.sv",
     "kn == 5'(MAXKICK)", "kn == 5'(MAXKICK - 1)"),
    ("second hash constant", "book_engine.sv",
     "f = fmix32(t ? (k ^ 32'h5BD1E995) : k);", "f = fmix32(t ? (k ^ 32'h5BD1E996) : k);"),
    ("stash not drained on delete", "book_engine.sv",
     "if (del && dp[SI_W]) begin", "if (del && dp[SI_W] && e_op != OP_DELETE) begin"),
    ("stash drain takes the highest entry", "book_engine.sv",
     "for (int i = NSTASH - 1; i >= 0; i--)\n      if (live(st_e[i]) && (t ?",
     "for (int i = 0; i < NSTASH; i++)\n      if (live(st_e[i]) && (t ?"),
    ("price band: upper edge excluded", "book_engine.sv",
     "$signed(e_price) <= $signed(band_upper[tab][b])", "$signed(e_price) < $signed(band_upper[tab][b])"),
    ("tick 2^TB accepted", "book_engine.sv",
     "pr_tick < (32'd1 << TB)", "pr_tick <= (32'd1 << TB)"),
    ("code >= 2^17 aliases a subscribed one", "book_engine.sv",
     "e_sec[31:17] != 15'd0", "e_sec[31:17] > 15'd1"),
    ("Modify/Delete use the event's side", "book_engine.sv",
     "lv_side <= hit_e.side;", "lv_side <= e_side == 16'd1;"),
    ("Modify to non-zero drops the order count", "book_engine.sv",
     "lv_dc_sub <= del ? 20'd1 : 20'd0;", "lv_dc_sub <= 20'd1;"),
    ("market order put on a level", "book_engine.sv",
     "lv_go <= e_price != 32'd0;", "lv_go <= 1'b1;"),
    ("refill: start tick searched too (bids)", "book_engine.sv",
     "if (v[i] && (all || 6'(i) < pos)) r = {1'b1, 6'(i)};", "if (v[i] && (all || 6'(i) <= pos)) r = {1'b1, 6'(i)};"),
    ("refill: start L1 word searched too (asks)", "book_engine.sv",
     "if (v[i] && (all || WI_W'(i) > pos)) r = {1'b1, WI_W'(i)};",
     "if (v[i] && (all || WI_W'(i) >= pos)) r = {1'b1, WI_W'(i)};"),
    ("refill only when the cache side is empty", "book_engine.sv",
     "ca_found && lv_nc_q == 20'd0 && cur_side.n == depth;", "ca_found && lv_nc_q == 20'd0 && cur_side.n == 4'd1;"),
    ("clear leaves the ask L1 bitmap", "book_engine.sv",
     "l1_wa <= {mb_book, 1'b1};", "l1_wa <= {mb_book, 1'b0};"),
    ("clear: no snapshot for a stale empty book", "book_engine.sv",
     "if ((cache_rd != '0 || stale[mb_book]) && !quiet[", "if ((cache_rd != '0) && !quiet["),
    ("stale mark republishes stale books", "book_engine.sv",
     "if (!stale[mb_book] && !quiet[", "if ((!stale[mb_book] || mb_book[0]) && !quiet["),
    ("clear does not step the generation", "book_engine.sv",
     "slot_gen[mb_book[BK_W-1:1]] + 1'b1;", "slot_gen[mb_book[BK_W-1:1]] + GEN_W'(mb_book[0]);"),
    ("an entry of an old generation counts as live", "book_engine.sv",
     "return x.valid && x.gen == slot_gen[x.slot];", "return x.valid && (x.gen == slot_gen[x.slot] || x.slot[0]);"),
    ("RECOVERY begin does not quiet the channel", "book_engine.sv",
     "if (mb_quiet) quiet[e_ch] <= 1'b1;", "if (mb_quiet) quiet[e_ch] <= 1'b0;"),
    ("RECOVERY live does not end the quiet", "book_engine.sv",
     "REC_LIVE) quiet[in_ch] <= 1'b0;", "REC_LIVE) quiet[in_ch] <= 1'b1;"),
    ("quiet channel still publishes order updates", "book_engine.sv",
     "(cur_c != old_c || stale_new != stale_old) && !quiet[slot_ch[slot]])",
     "(cur_c != old_c || stale_new != stale_old))"),
    ("RECOVERY live publishes only valid books", "book_engine.sv",
     "emit(mb_book[BK_W-1:1], mb_book[0], cache_rd, stale[mb_book]);",
     "if (!stale[mb_book]) emit(mb_book[BK_W-1:1], mb_book[0], cache_rd, stale[mb_book]);"),
    # refresh recovery
    ("usable: snapshot must reach the buffer start exactly", "omdc_recovery.sv",
     "p_front[rp] <= e.aux + 32'd1", "p_front[rp] <= e.aux"),
    ("min_sync off by one", "omdc_recovery.sv",
     "e.aux >= p_min[rp]", "e.aux + 32'd1 >= p_min[rp]"),
    ("replay keeps the event at LastSeqNum", "omdc_recovery.sv",
     "if (rd_q.seq <= rlast) begin", "if (rd_q.seq < rlast) begin"),
    ("RECOVERY live carries LastSeqNum, not the last replayed", "omdc_recovery.sv",
     "rec(p_rt[cp], REC_LIVE, rseq, e.ts)", "rec(p_rt[cp], REC_LIVE, rlast, e.ts)"),
    ("buffer full one event early", "omdc_recovery.sv",
     "end else if (p_cnt[cp] == (BUF_AW+1)'(CAP)) begin", "end else if (p_cnt[cp] == (BUF_AW+1)'(CAP - 1)) begin"),
    ("gap while recovering keeps the buffer", "omdc_recovery.sv",
     "              p_cnt[cp] <= '0;\n              p_min[cp] <= max32(p_min[cp], e.sec);",
     "              p_min[cp] <= max32(p_min[cp], e.sec);"),
    ("DR status 1 does not break a snapshot", "omdc_recovery.sv",
     "for (int i = 0; i < NREC; i++) p_coll[i] <= 1'b0;", "for (int i = 0; i < NREC; i++) p_coll[i] <= p_coll[i];"),
    ("DR status 2 begins only pair 0", "omdc_recovery.sv",
     "if (di == PW'(NREC - 1)) state <= S_IDLE;", "if (di == PW'(NREC - 1) || 1'b1) state <= S_IDLE;"),
    ("late join on a Sequence Reset", "omdc_recovery.sv",
     "if (e.op != OP_SEQ_RESET && cfg_late_join) begin", "if (cfg_late_join) begin"),
    ("snapshot orders keep the refresh channel", "omdc_recovery.sv",
     "ob.ch <= p_rt[rp];", "ob.ch <= e.ch;"),
    ("refresh events applied while live", "omdc_recovery.sv",
     "if (p_live[rp]) begin", "if (p_live[rp] && e.op == OP_REFRESH_END) begin"),
    ("Sequence Reset during recovery: no RECOVERY live", "omdc_recovery.sv",
     "state <= S_SLIVE;", "state <= S_IDLE;"),
    # integration
    ("event FIFO filters out gaps", "omdc_top.sv",
     "ev_op == OP_REFRESH_END || ev_op == OP_GAP ||", "ev_op == OP_REFRESH_END ||"),
    ("event FIFO filters out Refresh Complete", "omdc_top.sv",
     "ev_op == OP_REFRESH_END || ev_op == OP_GAP ||", "ev_op == OP_GAP ||"),
    ("a drop is not remembered (no marker)", "omdc_top.sv",
     "        lost <= 1'b1;\n", "        lost <= lost;\n"),
    ("marker carries DR status 1 (clear) instead of 2", "omdc_top.sv",
     "marker = '{op: OP_DR, ch: '1, aux: 32'd2", "marker = '{op: OP_DR, ch: '1, aux: 32'd1"),
]

TB_OF = {"book_engine.sv": "tb_book_engine", "omdc_recovery.sv": "tb_omdc_recovery", "omdc_top.sv": "tb_omdc_top"}


def target(f):
    return TB_OF.get(f, "tb_omdc_frontend")


def build(bdir, tbname):
    tb = bdir / tbname
    if tb.exists():
        tb.unlink()
    subprocess.run(["cmake", "--build", str(bdir), "-j8", "--target", tbname],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return tb.exists()


def main():
    args = sys.argv[1:]
    only = args.pop() if args and args[-1] in ("frontend", "book", "rec", "top") else None
    bdir = (ROOT / (args[0] if args else "build")).resolve()
    want = {"frontend": "tb_omdc_frontend", "book": "tb_book_engine", "rec": "tb_omdc_recovery",
            "top": "tb_omdc_top"}.get(only)
    muts = [m for m in MUTATIONS if want is None or target(m[1]) == want]
    originals = {f: (RTL / f).read_text() for f in {m[1] for m in muts}}
    survived = 0
    try:
        for desc, f, a, b in muts:
            src = originals[f]
            if src.count(a) != 1:
                print(f"  {desc:55s} pattern not found once in {f}")
                survived += 1
                continue
            (RTL / f).write_text(src.replace(a, b))
            tbname = target(f)
            if not build(bdir, tbname):
                verdict = "build failed"
                survived += 1
            else:
                try:
                    r = subprocess.run([str(bdir / tbname), "--quick"], stdout=subprocess.DEVNULL,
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
        for tbname in {target(f) for f in originals}:
            build(bdir, tbname)
    print("all mutations caught" if survived == 0 else f"{survived} mutation(s) not caught")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
