// OMD-C SF front end (plan phase 2): two MAC ports (line A / line B) ->
// Eth/IPv4/UDP parsing and channel mapping -> per-port FIFOs -> message-level
// A/B arbitration with hold slots -> message splitting -> normalized events.
//
// Single clock domain (a real build adds a CDC FIFO per MAC). The event output
// has no backpressure: at most one event per cycle, in order per channel.

module omdc_frontend
  import omdc_pkg::*;
#(
  parameter int CH_W  = 4,
  parameter int NCH   = 4,
  parameter int MAXH  = 7,
  parameter int NTAB  = 8,
  parameter int FIFO_WORDS = 2048
) (
  input  logic                    clk,
  input  logic                    rst,
  // MAC port A / B (AXI-Stream without preamble/FCS; byte 0 in [7:0])
  input  logic                    a_valid,
  input  logic [31:0]             a_data,
  input  logic [3:0]              a_keep,
  input  logic                    a_last,
  input  logic                    a_err,
  input  logic [63:0]             a_ts,
  input  logic                    b_valid,
  input  logic [31:0]             b_data,
  input  logic [3:0]              b_keep,
  input  logic                    b_last,
  input  logic                    b_err,
  input  logic [63:0]             b_ts,
  // configuration
  input  logic                    tab_we,
  input  logic [$clog2(NTAB)-1:0] tab_idx,
  input  logic                    tab_valid,
  input  logic [31:0]             tab_ip,
  input  logic [15:0]             tab_port,
  input  logic [CH_W-1:0]         tab_ch,
  input  logic                    tab_line,
  input  logic [63:0]             cfg_hold_ns,
  input  logic [63:0]             cfg_dedup_ns,
  input  logic [63:0]             now_ns,
  input  logic                    flush,
  // events
  output logic                    ev_valid,
  output logic [3:0]              ev_op,
  output logic [CH_W-1:0]         ev_ch,
  output logic                    ev_line,
  output logic [31:0]             ev_seq,
  output logic [15:0]             ev_type,
  output logic [15:0]             ev_size,
  output logic [31:0]             ev_sec,
  output logic [63:0]             ev_id,
  output logic [31:0]             ev_price,
  output logic [31:0]             ev_qty,
  output logic [15:0]             ev_side,
  output logic [31:0]             ev_aux,
  output logic [63:0]             ev_aux64,
  output logic [63:0]             ev_ts,
  output logic                    idle,
  // counters
  output logic [31:0]             cnt_frames_a, cnt_frames_b,
  output logic [31:0]             cnt_accepted_a, cnt_accepted_b,
  output logic [31:0]             cnt_frame_errors,
  output logic [31:0]             cnt_fifo_overflows,
  output logic [31:0]             cnt_packets,
  output logic [31:0]             cnt_heartbeats,
  output logic [31:0]             cnt_malformed,
  output logic [31:0]             cnt_duplicate,
  output logic [31:0]             cnt_partial,
  output logic [31:0]             cnt_held,
  output logic [31:0]             cnt_filled,
  output logic [31:0]             cnt_gaps,
  output logic [31:0]             cnt_missing,
  output logic [31:0]             cnt_hb_gaps,
  output logic [31:0]             cnt_resets,
  output logic [31:0]             cnt_dup_resets,
  output logic [31:0]             cnt_reset_plus_one,
  output logic [31:0]             cnt_late_joins,
  output logic [31:0]             cnt_dropped_held,
  output logic [31:0]             cnt_pool_exhausted,
  output logic [31:0]             cnt_store_errors,
  output logic [31:0]             cnt_messages,
  output logic [31:0]             cnt_short,
  output logic [31:0]             cnt_bad_side,
  output logic [31:0]             cnt_malformed_stream
);
  localparam int MW = CH_W + 1 + 16 + 64;  // meta FIFO word: ch, line, len, ts

  // ---------------------------------------------------------------- parsers + FIFOs
  logic            p_valid [2];
  logic [31:0]     p_data  [2];
  logic            p_sop   [2];
  logic            p_last  [2];
  logic            p_err   [2];
  logic [CH_W-1:0] p_ch    [2];
  logic            p_line  [2];
  logic [15:0]     p_len   [2];
  logic [63:0]     p_ts    [2];
  logic            p_idle  [2];
  logic [31:0]     p_err_cnt [2];

  logic [1:0]      meta_empty, meta_pop;
  logic [MW-1:0]   meta_head [2];
  logic [2:0]      avail [2], pop_n [2];
  logic [1:0]      fend, fdrop;
  logic [4*34-1:0] heads [2];
  logic [31:0]     dropped [2];

  eth_udp_rx #(.NTAB(NTAB), .CH_W(CH_W)) u_rx_a (
    .clk, .rst, .s_valid(a_valid), .s_data(a_data), .s_keep(a_keep), .s_last(a_last), .s_err(a_err), .s_ts(a_ts),
    .tab_we, .tab_idx, .tab_valid, .tab_ip, .tab_port, .tab_ch, .tab_line,
    .m_valid(p_valid[0]), .m_data(p_data[0]), .m_sop(p_sop[0]), .m_last(p_last[0]), .m_err(p_err[0]),
    .m_ch(p_ch[0]), .m_line(p_line[0]), .m_len(p_len[0]), .m_ts(p_ts[0]), .idle(p_idle[0]),
    .cnt_frames(cnt_frames_a), .cnt_accepted(cnt_accepted_a), .cnt_errors(p_err_cnt[0]));
  eth_udp_rx #(.NTAB(NTAB), .CH_W(CH_W)) u_rx_b (
    .clk, .rst, .s_valid(b_valid), .s_data(b_data), .s_keep(b_keep), .s_last(b_last), .s_err(b_err), .s_ts(b_ts),
    .tab_we, .tab_idx, .tab_valid, .tab_ip, .tab_port, .tab_ch, .tab_line,
    .m_valid(p_valid[1]), .m_data(p_data[1]), .m_sop(p_sop[1]), .m_last(p_last[1]), .m_err(p_err[1]),
    .m_ch(p_ch[1]), .m_line(p_line[1]), .m_len(p_len[1]), .m_ts(p_ts[1]), .idle(p_idle[1]),
    .cnt_frames(cnt_frames_b), .cnt_accepted(cnt_accepted_b), .cnt_errors(p_err_cnt[1]));

  for (genvar g = 0; g < 2; g++) begin : g_port
    pkt_fifo #(.DEPTH(FIFO_WORDS), .MW(MW)) u_fifo (
      .clk, .rst, .in_valid(p_valid[g]), .in_sop(p_sop[g]), .in_words(14'((p_len[g] + 16'd3) >> 2)),
      .in_meta({p_ch[g], p_line[g], p_len[g], p_ts[g]}), .in_word({p_err[g], p_last[g], p_data[g]}),
      .meta_empty(meta_empty[g]), .meta_head(meta_head[g]), .meta_pop(meta_pop[g]),
      .avail(avail[g]), .heads(heads[g]), .pop_n(pop_n[g]), .frame_end(fend[g]), .drop(fdrop[g]),
      .dropped_frames(dropped[g]));
  end

  assign cnt_frame_errors   = p_err_cnt[0] + p_err_cnt[1];
  assign cnt_fifo_overflows = dropped[0] + dropped[1];  // whole frames refused for lack of room

  // ---------------------------------------------------------------- arbiter
  logic              t_valid, t_last, t_err, t_line;
  logic [1:0]        t_kind, t_cause;
  logic [CH_W-1:0]   t_ch;
  logic [31:0]       t_seq, t_data, t_gap_last;
  logic [7:0]        t_skip, t_mc;
  logic [15:0]       t_psize;
  logic [63:0]       t_ts;
  logic              arb_idle, split_idle;

  omdc_arbiter #(.CH_W(CH_W), .NCH(NCH), .MAXH(MAXH)) u_arb (
    .clk, .rst, .cfg_hold_ns, .cfg_dedup_ns, .now_ns, .flush,
    .meta_empty,
    .meta_ch_0(meta_head[0][MW-1 -: CH_W]), .meta_ch_1(meta_head[1][MW-1 -: CH_W]),
    .meta_line_0(meta_head[0][80]), .meta_line_1(meta_head[1][80]),
    .meta_len_0(meta_head[0][79:64]), .meta_len_1(meta_head[1][79:64]),
    .meta_ts_0(meta_head[0][63:0]), .meta_ts_1(meta_head[1][63:0]),
    .meta_pop,
    .data_avail_0(avail[0]), .data_avail_1(avail[1]), .data_heads_0(heads[0]), .data_heads_1(heads[1]),
    .data_pop_n_0(pop_n[0]), .data_pop_n_1(pop_n[1]),
    .data_fend_0(fend[0]), .data_fend_1(fend[1]), .data_drop_0(fdrop[0]), .data_drop_1(fdrop[1]),
    .tok_valid(t_valid), .tok_kind(t_kind), .tok_ch(t_ch), .tok_line(t_line), .tok_seq(t_seq), .tok_skip(t_skip),
    .tok_mc(t_mc), .tok_psize(t_psize), .tok_ts(t_ts), .tok_data(t_data), .tok_last(t_last), .tok_err(t_err),
    .tok_gap_last(t_gap_last), .tok_cause(t_cause), .idle(arb_idle),
    .cnt_packets, .cnt_heartbeats, .cnt_malformed, .cnt_duplicate, .cnt_partial, .cnt_held, .cnt_filled,
    .cnt_gaps, .cnt_missing, .cnt_hb_gaps, .cnt_resets, .cnt_dup_resets, .cnt_reset_plus_one, .cnt_late_joins,
    .cnt_dropped_held, .cnt_pool_exhausted, .cnt_store_errors);

  // ---------------------------------------------------------------- splitter + decoder
  logic [1:0]      s_kind, s_cause;
  logic [CH_W-1:0] s_ch;
  logic            s_line;
  logic [63:0]     s_ts;
  logic [31:0]     s_seq, s_last;
  logic [15:0]     s_size;
  logic [255:0]    s_buf;

  omdc_split #(.CH_W(CH_W)) u_split (
    .clk, .rst, .tok_valid(t_valid), .tok_kind(t_kind), .tok_ch(t_ch), .tok_line(t_line), .tok_seq(t_seq),
    .tok_skip(t_skip), .tok_mc(t_mc), .tok_psize(t_psize), .tok_ts(t_ts), .tok_data(t_data), .tok_last(t_last),
    .tok_err(t_err), .tok_gap_last(t_gap_last), .tok_cause(t_cause),
    .o_kind(s_kind), .o_ch(s_ch), .o_line(s_line), .o_ts(s_ts), .o_seq(s_seq), .o_last(s_last), .o_cause(s_cause),
    .o_size(s_size), .o_buf(s_buf), .idle(split_idle));

  omdc_decode #(.CH_W(CH_W)) u_dec (
    .clk, .rst, .i_kind(s_kind), .i_ch(s_ch), .i_line(s_line), .i_ts(s_ts), .i_seq(s_seq), .i_last(s_last),
    .i_cause(s_cause), .i_size(s_size), .i_buf(s_buf),
    .ev_valid, .ev_op, .ev_ch, .ev_line, .ev_seq, .ev_type, .ev_size, .ev_sec, .ev_id, .ev_price, .ev_qty,
    .ev_side, .ev_aux, .ev_aux64, .ev_ts, .cnt_messages, .cnt_short, .cnt_bad_side, .cnt_malformed_stream);

  // Idle: nothing in flight anywhere (the pipeline after the arbiter is 2 stages).
  logic [1:0] tail_busy;
  always_ff @(posedge clk) tail_busy <= {tail_busy[0], t_valid || s_kind != 2'd0};
  assign idle = arb_idle && split_idle && p_idle[0] && p_idle[1] && meta_empty == 2'b11 &&
                avail[0] == 3'd0 && avail[1] == 3'd0 &&
                !t_valid && s_kind == 2'd0 && !ev_valid && tail_busy == 2'b00;

endmodule
