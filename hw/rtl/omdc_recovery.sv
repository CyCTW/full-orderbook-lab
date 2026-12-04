// Refresh recovery between the event FIFO and the book engine (plan section
// 6.3); bit-accurate with include/obl/hwmodel/recovery.hpp (hwmodel::Recovery),
// which documents the rules. In short, per pair (refresh channel R ->
// real-time channel C), up to NREC pairs:
//
//   * a gap / late join on C: RECOVERY begin (C's books stale, then quiet),
//     C's real-time order events are buffered (2^BUF_AW per pair);
//   * the next Refresh Complete on R: RECOVERY clear, the snapshot that follows
//     on R is sent to the engine as order events on C (applied to the quiet
//     books as it arrives, no snapshot buffer);
//   * the Refresh Complete closing it: usable (LastSeqNum >= min_sync and the
//     buffer starts no later than LastSeqNum + 1) -> the buffered events after
//     LastSeqNum are replayed, then RECOVERY live (C's books published);
//     otherwise RECOVERY clear and the next snapshot is tried.
//
// One event at a time: the stage takes an event (in_ready while idle), sends
// the events it causes in order through a one-entry output register, and
// only then takes the next. A replay therefore blocks every channel while it
// runs (about 2 cycles per buffered event plus the engine's time); events
// queue in the event FIFO meanwhile. The order of events at the engine is
// exactly the model's, which keeps the order table layout identical.
//
// Configuration (cfg_rec_*) is written while the stage is idle; writing a
// pair resets its state (live, not started, empty buffer).

module omdc_recovery
  import omdc_pkg::*;
#(
  parameter int CH_W   = 4,
  parameter int NREC   = 4,
  parameter int BUF_AW = 10     // per pair: 2^BUF_AW buffered real-time events
) (
  input  logic                    clk,
  input  logic                    rst,
  // events in (from the event FIFO)
  input  logic                    in_valid,
  output logic                    in_ready,
  input  logic [3:0]              in_op,
  input  logic [CH_W-1:0]         in_ch,
  input  logic [31:0]             in_seq,
  input  logic [31:0]             in_sec,
  input  logic [63:0]             in_id,
  input  logic [31:0]             in_price,
  input  logic [31:0]             in_qty,
  input  logic [15:0]             in_side,
  input  logic [31:0]             in_aux,
  input  logic [63:0]             in_ts,
  // events out (to the book engine)
  output logic                    out_valid,
  input  logic                    out_ready,
  output logic [3:0]              out_op,
  output logic [CH_W-1:0]         out_ch,
  output logic [31:0]             out_seq,
  output logic [31:0]             out_sec,
  output logic [63:0]             out_id,
  output logic [31:0]             out_price,
  output logic [31:0]             out_qty,
  output logic [15:0]             out_side,
  output logic [31:0]             out_aux,
  output logic [63:0]             out_ts,
  // configuration
  input  logic                    cfg_late_join,
  input  logic                    cfg_rec_we,
  input  logic [$clog2(NREC)-1:0] cfg_rec_idx,
  input  logic                    cfg_rec_valid,
  input  logic [CH_W-1:0]         cfg_rec_refresh,
  input  logic [CH_W-1:0]         cfg_rec_rt,
  // status
  output logic                    idle,
  output logic [NREC-1:0]         live,           // per pair: real-time channel live
  // counters (hwmodel::RecoveryCounters)
  output logic [31:0]             cnt_late_joins,
  output logic [31:0]             cnt_gaps,
  output logic [31:0]             cnt_drs,
  output logic [31:0]             cnt_recovered,
  output logic [31:0]             cnt_snapshots_complete,
  output logic [31:0]             cnt_snapshots_too_old,
  output logic [31:0]             cnt_snapshots_broken,
  output logic [31:0]             cnt_refresh_applied,
  output logic [31:0]             cnt_refresh_ignored,
  output logic [31:0]             cnt_buffered,
  output logic [31:0]             cnt_buffered_applied,
  output logic [31:0]             cnt_buffered_discarded,
  output logic [31:0]             cnt_buffer_restarts
);
  localparam int PW  = $clog2(NREC);
  localparam int CAP = 1 << BUF_AW;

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
  } ev_t;

  typedef struct packed {  // buffered real-time event (its channel is the pair's)
    logic [3:0]      op;
    logic [31:0]     seq;
    logic [31:0]     sec;
    logic [63:0]     id;
    logic [31:0]     price;
    logic [31:0]     qty;
    logic [15:0]     side;
    logic [31:0]     aux;
    logic [63:0]     ts;
  } bev_t;

  // ---------------------------------------------------------------- pair state
  logic             p_valid   [NREC];
  logic [CH_W-1:0]  p_refresh [NREC];
  logic [CH_W-1:0]  p_rt      [NREC];
  logic             p_live    [NREC];
  logic             p_started [NREC];
  logic             p_coll    [NREC];
  logic [31:0]      p_min     [NREC];
  logic [BUF_AW:0]  p_cnt     [NREC];
  logic [31:0]      p_front   [NREC];   // seq of the first buffered event

  always_comb for (int i = 0; i < NREC; i++) live[i] = p_live[i];

  // ---------------------------------------------------------------- buffers
  bev_t             buf_mem [NREC * CAP];
  logic [PW-1:0]    cp;                 // pair in hand
  logic [BUF_AW:0]  ri;                 // replay index
  bev_t             rd_q;               // registered read of buf_mem[{cp, ri}]
  logic             wr_en;
  bev_t             wr_data;
  logic [PW+BUF_AW-1:0] wr_addr;

  always_ff @(posedge clk) begin
    rd_q <= buf_mem[{cp, ri[BUF_AW-1:0]}];
    if (wr_en) buf_mem[wr_addr] <= wr_data;
  end

  // ---------------------------------------------------------------- event in hand
  typedef enum logic [3:0] {S_IDLE, S_EV, S_RT, S_BEG, S_DRB, S_RP1, S_RP2, S_RLIVE, S_SLIVE} state_t;
  state_t           state;
  ev_t              e;
  logic [31:0]      rlast, rseq;        // replay: LastSeqNum, last seq applied
  logic [PW-1:0]    di;                 // DR status 2: pair being begun

  wire is_gap   = e.op == OP_GAP || e.op == OP_MALFORMED;
  wire is_order = e.op == OP_ADD || e.op == OP_MODIFY || e.op == OP_DELETE || e.op == OP_ADD_ODD ||
                  e.op == OP_DELETE_ODD;

  // first pair whose refresh / real-time channel is e.ch (hwmodel: by_refresh, by_rt)
  logic          rp_hit, tp_hit;
  logic [PW-1:0] rp, tp;
  always_comb begin
    rp_hit = 1'b0;
    tp_hit = 1'b0;
    rp = '0;
    tp = '0;
    for (int i = NREC - 1; i >= 0; i--) begin
      if (p_valid[i] && p_refresh[i] == e.ch) begin
        rp_hit = 1'b1;
        rp = PW'(i);
      end
      if (p_valid[i] && p_rt[i] == e.ch) begin
        tp_hit = 1'b1;
        tp = PW'(i);
      end
    end
  end

  // snapshot usability at REFRESH_END (aux = LastSeqNum)
  wire usable = e.aux >= p_min[rp] && (p_cnt[rp] == '0 || p_front[rp] <= e.aux + 32'd1);

  wire ofree = !out_valid || out_ready;
  assign in_ready = state == S_IDLE;
  assign idle = state == S_IDLE && !out_valid;

  ev_t ob;   // output register
  assign out_op = ob.op;
  assign out_ch = ob.ch;
  assign out_seq = ob.seq;
  assign out_sec = ob.sec;
  assign out_id = ob.id;
  assign out_price = ob.price;
  assign out_qty = ob.qty;
  assign out_side = ob.side;
  assign out_aux = ob.aux;
  assign out_ts = ob.ts;

  function automatic ev_t rec(input logic [CH_W-1:0] ch, input logic [31:0] what, input logic [31:0] seq,
                              input logic [63:0] ts);
    rec = '0;
    rec.op = OP_RECOVERY;
    rec.ch = ch;
    rec.aux = what;
    rec.seq = seq;
    rec.ts = ts;
  endfunction

  function automatic logic [31:0] max32(input logic [31:0] a, input logic [31:0] b);
    max32 = a > b ? a : b;
  endfunction

  always_comb begin
    wr_en = 1'b0;
    wr_addr = {cp, p_cnt[cp][BUF_AW-1:0]};
    wr_data = '{op: e.op, seq: e.seq, sec: e.sec, id: e.id, price: e.price, qty: e.qty, side: e.side, aux: e.aux,
                ts: e.ts};
    if (state == S_RT && ofree && is_order && !p_live[cp] && p_cnt[cp] != (BUF_AW+1)'(CAP)) wr_en = 1'b1;
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      state <= S_IDLE;
      out_valid <= 1'b0;
      ob <= '0;
      e <= '0;
      cp <= '0;
      ri <= '0;
      di <= '0;
      rlast <= '0;
      rseq <= '0;
      for (int i = 0; i < NREC; i++) begin
        p_valid[i] <= 1'b0;
        p_refresh[i] <= '0;
        p_rt[i] <= '0;
        p_live[i] <= 1'b1;
        p_started[i] <= 1'b0;
        p_coll[i] <= 1'b0;
        p_min[i] <= '0;
        p_cnt[i] <= '0;
        p_front[i] <= '0;
      end
      cnt_late_joins <= '0;
      cnt_gaps <= '0;
      cnt_drs <= '0;
      cnt_recovered <= '0;
      cnt_snapshots_complete <= '0;
      cnt_snapshots_too_old <= '0;
      cnt_snapshots_broken <= '0;
      cnt_refresh_applied <= '0;
      cnt_refresh_ignored <= '0;
      cnt_buffered <= '0;
      cnt_buffered_applied <= '0;
      cnt_buffered_discarded <= '0;
      cnt_buffer_restarts <= '0;
    end else begin
      if (out_valid && out_ready) out_valid <= 1'b0;

      if (cfg_rec_we) begin
        p_valid[cfg_rec_idx] <= cfg_rec_valid;
        p_refresh[cfg_rec_idx] <= cfg_rec_refresh;
        p_rt[cfg_rec_idx] <= cfg_rec_rt;
        p_live[cfg_rec_idx] <= 1'b1;
        p_started[cfg_rec_idx] <= 1'b0;
        p_coll[cfg_rec_idx] <= 1'b0;
        p_min[cfg_rec_idx] <= '0;
        p_cnt[cfg_rec_idx] <= '0;
      end

      unique case (state)
        S_IDLE: if (in_valid) begin
          e <= '{op: in_op, ch: in_ch, seq: in_seq, sec: in_sec, id: in_id, price: in_price, qty: in_qty,
                 side: in_side, aux: in_aux, ts: in_ts};
          state <= S_EV;
        end

        S_EV: if (ofree) begin
          state <= S_IDLE;
          if (rp_hit) begin
            // ------------------------------------------------ refresh channel
            cp <= rp;
            if (p_live[rp]) begin
              cnt_refresh_ignored <= cnt_refresh_ignored + 32'd1;
            end else if (is_gap) begin
              if (p_coll[rp]) cnt_snapshots_broken <= cnt_snapshots_broken + 32'd1;
              p_coll[rp] <= 1'b0;
            end else if (e.op == OP_REFRESH_END) begin
              if (p_coll[rp]) cnt_snapshots_complete <= cnt_snapshots_complete + 32'd1;
              if (p_coll[rp] && usable) begin
                ri <= '0;
                rlast <= e.aux;
                rseq <= e.aux;
                state <= p_cnt[rp] == '0 ? S_RLIVE : S_RP1;
              end else begin
                if (p_coll[rp]) cnt_snapshots_too_old <= cnt_snapshots_too_old + 32'd1;
                ob <= rec(p_rt[rp], REC_CLEAR, e.seq, e.ts);
                out_valid <= 1'b1;
                p_coll[rp] <= 1'b1;
              end
            end else if (p_coll[rp] && is_order) begin
              ob <= e;
              ob.ch <= p_rt[rp];
              out_valid <= 1'b1;
              cnt_refresh_applied <= cnt_refresh_applied + 32'd1;
            end
          end else if (e.op == OP_DR) begin
            // ------------------------------------------------ DR Signal
            ob <= e;
            out_valid <= 1'b1;
            if (e.aux == 32'd1)
              for (int i = 0; i < NREC; i++) p_coll[i] <= 1'b0;
            if (e.aux == 32'd2) begin
              di <= '0;
              state <= S_DRB;
            end
          end else if (tp_hit) begin
            // ------------------------------------------------ real-time channel: late join
            cp <= tp;
            state <= S_RT;
            if (!p_started[tp] && !is_gap) begin
              p_started[tp] <= 1'b1;
              if (e.op != OP_SEQ_RESET && cfg_late_join) begin
                cnt_late_joins <= cnt_late_joins + 32'd1;
                if (p_live[tp]) begin
                  ob <= rec(p_rt[tp], REC_BEGIN, e.seq, e.ts);
                  out_valid <= 1'b1;
                end
                p_live[tp] <= 1'b0;
                p_cnt[tp] <= '0;
                p_min[tp] <= '0;
                p_coll[tp] <= 1'b0;
              end
            end
          end else begin
            ob <= e;
            out_valid <= 1'b1;
          end
        end

        S_RT: if (ofree) begin
          // real-time channel: the event itself
          state <= S_IDLE;
          if (e.op == OP_SEQ_RESET) begin
            ob <= e;
            out_valid <= 1'b1;
            if (!p_live[cp]) begin
              p_cnt[cp] <= '0;
              p_live[cp] <= 1'b1;
              p_coll[cp] <= 1'b0;
              state <= S_SLIVE;
            end
          end else if (is_gap) begin
            if (p_live[cp]) begin
              ob <= e;
              out_valid <= 1'b1;
              cnt_gaps <= cnt_gaps + 32'd1;
              state <= S_BEG;
            end else begin
              cnt_buffered_discarded <= cnt_buffered_discarded + 32'(p_cnt[cp]);
              p_cnt[cp] <= '0;
              p_min[cp] <= max32(p_min[cp], e.sec);
            end
          end else if (is_order) begin
            if (p_live[cp]) begin
              ob <= e;
              out_valid <= 1'b1;
            end else if (p_cnt[cp] == (BUF_AW+1)'(CAP)) begin
              cnt_buffer_restarts <= cnt_buffer_restarts + 32'd1;
              p_cnt[cp] <= '0;
              p_min[cp] <= max32(p_min[cp], e.seq);
            end else begin
              cnt_buffered <= cnt_buffered + 32'd1;
              if (p_cnt[cp] == '0) p_front[cp] <= e.seq;
              p_cnt[cp] <= p_cnt[cp] + 1'b1;
            end
          end
        end

        S_BEG: if (ofree) begin  // begin(C, last lost) after a gap on a live channel
          ob <= rec(p_rt[cp], REC_BEGIN, e.seq, e.ts);
          out_valid <= 1'b1;
          p_live[cp] <= 1'b0;
          p_started[cp] <= 1'b1;
          p_cnt[cp] <= '0;
          p_min[cp] <= e.sec;
          p_coll[cp] <= 1'b0;
          state <= S_IDLE;
        end

        S_DRB: if (ofree) begin  // DR status 2: begin(C, 0) for every pair, in order
          if (p_valid[di]) begin
            cnt_drs <= cnt_drs + 32'd1;
            if (p_live[di]) begin
              ob <= rec(p_rt[di], REC_BEGIN, e.seq, e.ts);
              out_valid <= 1'b1;
            end
            p_live[di] <= 1'b0;
            p_started[di] <= 1'b1;
            p_cnt[di] <= '0;
            p_min[di] <= '0;
            p_coll[di] <= 1'b0;
          end
          di <= di + 1'b1;
          if (di == PW'(NREC - 1)) state <= S_IDLE;
        end

        S_RP1: state <= S_RP2;   // rd_q <= buf_mem[{cp, ri}]

        S_RP2: if (ofree) begin  // replay: buffered events after LastSeqNum
          if (rd_q.seq <= rlast) begin
            cnt_buffered_discarded <= cnt_buffered_discarded + 32'd1;
          end else begin
            ob <= '{op: rd_q.op, ch: p_rt[cp], seq: rd_q.seq, sec: rd_q.sec, id: rd_q.id, price: rd_q.price,
                    qty: rd_q.qty, side: rd_q.side, aux: rd_q.aux, ts: rd_q.ts};
            out_valid <= 1'b1;
            rseq <= max32(rseq, rd_q.seq);
            cnt_buffered_applied <= cnt_buffered_applied + 32'd1;
          end
          ri <= ri + 1'b1;
          state <= ri + 1'b1 == p_cnt[cp] ? S_RLIVE : S_RP1;
        end

        S_RLIVE: if (ofree) begin  // snapshot + buffer applied: live again
          ob <= rec(p_rt[cp], REC_LIVE, rseq, e.ts);
          out_valid <= 1'b1;
          p_cnt[cp] <= '0;
          p_live[cp] <= 1'b1;
          p_coll[cp] <= 1'b0;
          cnt_recovered <= cnt_recovered + 32'd1;
          state <= S_IDLE;
        end

        S_SLIVE: if (ofree) begin  // Sequence Reset during recovery: live again
          ob <= rec(p_rt[cp], REC_LIVE, e.seq, e.ts);
          out_valid <= 1'b1;
          state <= S_IDLE;
        end

        default: state <= S_IDLE;
      endcase
    end
  end

endmodule
