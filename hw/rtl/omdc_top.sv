// OMD-C SF market data path: two MAC ports -> front end (omdc_frontend:
// parsing, A/B arbitration, message decoding) -> event FIFO -> book engine
// (book_engine: top-N price-level snapshots per book).
//
// The front end has no backpressure (at most one event per cycle); the book
// engine takes one event at a time (several cycles each). The FIFO between
// them holds only the events the book engine uses (order messages, Sequence
// Reset, DR Signal, gaps, malformed packets) and absorbs bursts. If it is
// full, events are dropped: from the first drop until there is a cycle with
// room and no new event, every arriving event is dropped, then a marker with
// the meaning of DR Signal status 2 is queued (all books stale), in order with
// the events around it, so no book looks valid after messages were lost.
//
// cfg_pause holds the book engine (it finishes the event in hand) so software
// can rewrite its tables while frames keep arriving; the FIFO fills meanwhile.

module omdc_top
  import omdc_pkg::*;
#(
  parameter int CH_W   = 4,
  parameter int NCH    = 4,
  parameter int MAXH   = 7,
  parameter int NTAB   = 8,
  parameter int FIFO_WORDS = 2048,
  parameter int EVQ_AW = 9,     // event FIFO: 2^EVQ_AW events
  parameter int SLOT_W = 5,
  parameter int TB     = 15,
  parameter int BB_MAX = 12,
  parameter int NSTASH = 16,
  parameter int DMAX   = 10
) (
  input  logic                    clk,
  input  logic                    rst,
  // MAC port A / B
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
  // front end configuration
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
  // book engine configuration (written while the engine is idle: hold it
  // with cfg_pause -- events queue up in the event FIFO meanwhile)
  input  logic                    cfg_pause,
  input  logic [3:0]              cfg_depth,
  input  logic [4:0]              cfg_bucket_bits,
  input  logic                    cfg_sec_we,
  input  logic [16:0]             cfg_sec_addr,
  input  logic                    cfg_sec_valid,
  input  logic [SLOT_W-1:0]       cfg_sec_slot,
  input  logic                    cfg_slot_we,
  input  logic [SLOT_W-1:0]       cfg_slot_idx,
  input  logic                    cfg_slot_valid,
  input  logic [16:0]             cfg_slot_sec,
  input  logic [2:0]              cfg_slot_tab,
  input  logic [CH_W-1:0]         cfg_slot_ch,
  input  logic                    cfg_band_we,
  input  logic [2:0]              cfg_band_tab,
  input  logic [3:0]              cfg_band_idx,
  input  logic                    cfg_band_valid,
  input  logic [31:0]             cfg_band_lo,
  input  logic [31:0]             cfg_band_upper,
  input  logic [31:0]             cfg_band_step,
  input  logic [31:0]             cfg_band_base,
  input  logic [32:0]             cfg_band_recip,
  // snapshots
  output logic                    snap_valid,
  output logic [SLOT_W-1:0]       snap_slot,
  output logic                    snap_odd,
  output logic [16:0]             snap_sec,
  output logic [CH_W-1:0]         snap_ch,
  output logic [31:0]             snap_seq,
  output logic [3:0]              snap_op,
  output logic                    snap_stale,
  output logic [63:0]             snap_ts,
  output logic [3:0]              snap_nb,
  output logic [3:0]              snap_na,
  output logic [DMAX*32-1:0]      snap_bid_price,
  output logic [DMAX*44-1:0]      snap_bid_qty,
  output logic [DMAX*20-1:0]      snap_bid_cnt,
  output logic [DMAX*32-1:0]      snap_ask_price,
  output logic [DMAX*44-1:0]      snap_ask_qty,
  output logic [DMAX*20-1:0]      snap_ask_cnt,
  output logic                    idle,          // nothing in flight anywhere
  // counters
  output logic [31:0]             cnt_frames_a, cnt_frames_b,
  output logic [31:0]             cnt_fifo_overflows,   // frames refused by the front end
  output logic [31:0]             cnt_gaps,
  output logic [31:0]             cnt_messages,
  output logic [31:0]             cnt_ev_queued,        // events into the event FIFO (markers included)
  output logic [31:0]             cnt_ev_dropped,       // events dropped at the full event FIFO
  output logic [31:0]             cnt_ev_markers,       // all-books-stale markers queued
  output logic [EVQ_AW:0]         ev_fifo_high,         // event FIFO high-water mark
  output logic [31:0]             cnt_unsubscribed,
  output logic [31:0]             cnt_adds,
  output logic [31:0]             cnt_modifies,
  output logic [31:0]             cnt_deletes,
  output logic [31:0]             cnt_unknown_order,
  output logic [31:0]             cnt_duplicate_add,
  output logic [31:0]             cnt_side_mismatch,
  output logic [31:0]             cnt_bad_price,
  output logic [31:0]             cnt_market_orders,
  output logic [31:0]             cnt_table_full,
  output logic [31:0]             cnt_book_clears,
  output logic [31:0]             cnt_snapshots,
  output logic [31:0]             cnt_stash_used,
  output logic [31:0]             cnt_stash_high,
  output logic [31:0]             cnt_kicks,
  output logic [31:0]             cnt_busy_cycles
);
  // ---------------------------------------------------------------- front end
  logic              ev_valid, fe_idle;
  logic [3:0]        ev_op;
  logic [CH_W-1:0]   ev_ch;
  logic [31:0]       ev_seq, ev_sec, ev_price, ev_qty, ev_aux;
  logic [63:0]       ev_id, ev_ts;
  logic [15:0]       ev_side;

  /* verilator lint_off PINCONNECTEMPTY */
  omdc_frontend #(.CH_W(CH_W), .NCH(NCH), .MAXH(MAXH), .NTAB(NTAB), .FIFO_WORDS(FIFO_WORDS)) u_fe (
    .clk, .rst,
    .a_valid, .a_data, .a_keep, .a_last, .a_err, .a_ts,
    .b_valid, .b_data, .b_keep, .b_last, .b_err, .b_ts,
    .tab_we, .tab_idx, .tab_valid, .tab_ip, .tab_port, .tab_ch, .tab_line,
    .cfg_hold_ns, .cfg_dedup_ns, .now_ns, .flush,
    .ev_valid, .ev_op, .ev_ch, .ev_line(), .ev_seq, .ev_type(), .ev_size(), .ev_sec, .ev_id, .ev_price, .ev_qty,
    .ev_side, .ev_aux, .ev_aux64(), .ev_ts, .idle(fe_idle),
    .cnt_frames_a, .cnt_frames_b, .cnt_accepted_a(), .cnt_accepted_b(), .cnt_frame_errors(), .cnt_fifo_overflows,
    .cnt_packets(), .cnt_heartbeats(), .cnt_malformed(), .cnt_duplicate(), .cnt_partial(), .cnt_held(),
    .cnt_filled(), .cnt_gaps, .cnt_missing(), .cnt_hb_gaps(), .cnt_resets(), .cnt_dup_resets(),
    .cnt_reset_plus_one(), .cnt_late_joins(), .cnt_dropped_held(), .cnt_pool_exhausted(), .cnt_store_errors(),
    .cnt_messages, .cnt_short(), .cnt_bad_side(), .cnt_malformed_stream());
  /* verilator lint_on PINCONNECTEMPTY */

  // ---------------------------------------------------------------- event FIFO
  typedef struct packed {
    logic [3:0]      op;
    logic [CH_W-1:0] ch;
    logic [31:0]     seq;
    logic [31:0]     sec;
    logic [63:0]     id;
    logic [31:0]     price;
    logic [31:0]     qty;
    logic [15:0]     side;
    logic [31:0]     aux;
    logic [63:0]     ts;
  } bev_t;

  localparam int EVQ = 1 << EVQ_AW;
  bev_t            q_mem [EVQ];
  logic [EVQ_AW:0] q_wp, q_rp;
  wire  [EVQ_AW:0] q_count = q_wp - q_rp;
  wire             q_full  = q_count == (EVQ_AW+1)'(EVQ);
  wire             q_empty = q_count == '0;
  logic            lost;

  wire fwd = ev_valid && (ev_op == OP_ADD || ev_op == OP_MODIFY || ev_op == OP_DELETE || ev_op == OP_ADD_ODD ||
                          ev_op == OP_DELETE_ODD || ev_op == OP_SEQ_RESET || ev_op == OP_DR || ev_op == OP_GAP ||
                          ev_op == OP_MALFORMED);
  wire bev_t in_ev = '{op: ev_op, ch: ev_ch, seq: ev_seq, sec: ev_sec, id: ev_id, price: ev_price, qty: ev_qty,
                       side: ev_side, aux: ev_aux, ts: ev_ts};
  wire bev_t marker = '{op: OP_DR, aux: 32'd2, default: '0};

  logic be_valid, be_ready, be_idle;
  wire  bev_t head = q_mem[q_rp[EVQ_AW-1:0]];
  assign be_valid = !q_empty && !cfg_pause;
  wire  pop = be_valid && be_ready;

  logic            push;
  bev_t            push_ev;
  always_comb begin
    push = 1'b0;
    push_ev = in_ev;
    if (fwd) begin
      push = !q_full && !lost;
    end else if (lost && !q_full) begin
      push = 1'b1;
      push_ev = marker;
    end
  end

  always_ff @(posedge clk) begin
    if (push) q_mem[q_wp[EVQ_AW-1:0]] <= push_ev;
    if (rst) begin
      q_wp <= '0;
      q_rp <= '0;
      lost <= 1'b0;
      cnt_ev_queued <= '0;
      cnt_ev_dropped <= '0;
      cnt_ev_markers <= '0;
      ev_fifo_high <= '0;
    end else begin
      q_wp <= q_wp + (EVQ_AW+1)'(push);
      q_rp <= q_rp + (EVQ_AW+1)'(pop);
      if (push) cnt_ev_queued <= cnt_ev_queued + 32'd1;
      if (fwd && !push) begin
        cnt_ev_dropped <= cnt_ev_dropped + 32'd1;
        lost <= 1'b1;
      end else if (push && !fwd) begin
        cnt_ev_markers <= cnt_ev_markers + 32'd1;
        lost <= 1'b0;
      end
      if (q_count > ev_fifo_high) ev_fifo_high <= q_count;
    end
  end

  // ---------------------------------------------------------------- book engine
  book_engine #(.CH_W(CH_W), .SLOT_W(SLOT_W), .TB(TB), .BB_MAX(BB_MAX), .NSTASH(NSTASH), .DMAX(DMAX)) u_be (
    .clk, .rst,
    .in_valid(be_valid), .in_ready(be_ready), .in_op(head.op), .in_ch(head.ch), .in_seq(head.seq),
    .in_sec(head.sec), .in_id(head.id), .in_price(head.price), .in_qty(head.qty), .in_side(head.side),
    .in_aux(head.aux), .in_ts(head.ts),
    .cfg_depth, .cfg_bucket_bits, .cfg_sec_we, .cfg_sec_addr, .cfg_sec_valid, .cfg_sec_slot,
    .cfg_slot_we, .cfg_slot_idx, .cfg_slot_valid, .cfg_slot_sec, .cfg_slot_tab, .cfg_slot_ch,
    .cfg_band_we, .cfg_band_tab, .cfg_band_idx, .cfg_band_valid, .cfg_band_lo, .cfg_band_upper, .cfg_band_step,
    .cfg_band_base, .cfg_band_recip,
    .snap_valid, .snap_slot, .snap_odd, .snap_sec, .snap_ch, .snap_seq, .snap_op, .snap_stale, .snap_ts,
    .snap_nb, .snap_na, .snap_bid_price, .snap_bid_qty, .snap_bid_cnt, .snap_ask_price, .snap_ask_qty,
    .snap_ask_cnt, .idle(be_idle),
    .cnt_unsubscribed, .cnt_adds, .cnt_modifies, .cnt_deletes, .cnt_unknown_order, .cnt_duplicate_add,
    .cnt_side_mismatch, .cnt_bad_price, .cnt_market_orders, .cnt_table_full, .cnt_book_clears, .cnt_snapshots,
    .cnt_stash_used, .cnt_stash_high, .cnt_kicks, .cnt_busy_cycles);

  assign idle = fe_idle && q_empty && !lost && be_idle;

endmodule
