// OMD-C A/B line arbitration (message level), the RTL of omdc::Arbiter.
//
// Two input ports (one per physical line) deliver UDP payloads with meta
// (channel, line, length, rx timestamp). The arbiter takes one packet at a
// time, reads the 16-byte OMD packet header (plus the first message header and
// 4 more bytes, to recognise a Sequence Reset and its NewSeqNo), and decides
// exactly as omdc::Arbiter::on_packet does:
//
//   heartbeat (MsgCount 0)  SeqNum >= next: a placeholder slot keyed SeqNum + 1
//   Sequence Reset          clear the channel's slots, deliver, next = NewSeqNo
//                           (or SeqNum + MsgCount); the other line's copy within
//                           cfg_dedup_ns is dropped
//   channel not synced      late join: deliver, next = SeqNum + MsgCount
//   after a reset           data numbered NewSeqNo + 1 is accepted
//   SeqNum+MsgCount <= next duplicate: drop
//   SeqNum <= next          deliver, skipping next - SeqNum messages; then drain
//   SeqNum > next           hold: store the packet in a slot (a held copy is
//                           replaced only by one with more messages); more than
//                           MAXH slots on the channel declares the oldest hole lost
//
// Draining replays held packets that have become contiguous (from slot
// memory). After every packet all channels are scanned: a hole older than
// cfg_hold_ns is declared lost (gap) and the held packets behind it replayed.
// `flush` declares every remaining hole lost (omdc::Arbiter::finish). Time is
// the largest rx timestamp seen or `now_ns`, whichever is later.
//
// Throughput: a packet delivered in order costs its words plus about four
// cycles (header read in two cycles, decision, end); a duplicate costs about
// five cycles once its frame has been received (the rest of the frame is
// dropped in one cycle). Both lines at full line rate are thus sustained for
// in-order traffic; packets held out of order cost their words twice.
// Ports are served oldest rx timestamp first.
//
// Output: a token stream for the message splitter, one token per cycle:
// START (packet context), WORD (message bytes, packet bytes 16..PktSize-1,
// 4 per word) and GAP. There is always at least one idle cycle after a
// packet's last WORD token.
//
// Not checked here (cut-through): that the messages fit PktSize. The splitter
// detects it while the packet streams and reports MALFORMED for the messages
// it could not deliver; omdc::Arbiter, which sees whole packets, drops such a
// packet before delivering anything. Well-formed packets behave identically.

module omdc_arbiter
  import omdc_pkg::*;
#(
  parameter int CH_W  = 4,
  parameter int NCH   = 4,                    // channels (ids 0..NCH-1)
  parameter int MAXH  = 7,                    // held packets per channel (omdc::ArbiterConfig::max_held_packets)
  parameter int NSLOT = NCH * (MAXH + 1) + 1, // slot pool (never runs out with this size)
  parameter int WPS   = 512                   // words per slot (2 KiB >= 1500-byte packets)
) (
  input  logic              clk,
  input  logic              rst,
  input  logic [63:0]       cfg_hold_ns,
  input  logic [63:0]       cfg_dedup_ns,
  input  logic [63:0]       now_ns,
  input  logic              flush,
  // two input ports: meta FIFO + data FIFO heads
  input  logic [1:0]        meta_empty,
  input  logic [CH_W-1:0]   meta_ch_0, meta_ch_1,
  input  logic              meta_line_0, meta_line_1,
  input  logic [15:0]       meta_len_0, meta_len_1,
  input  logic [63:0]       meta_ts_0, meta_ts_1,
  output logic [1:0]        meta_pop,
  input  logic [2:0]        data_avail_0, data_avail_1,  // words available (max 4)
  input  logic [4*34-1:0]   data_heads_0, data_heads_1,  // oldest 4 words {err, last, data}
  output logic [2:0]        data_pop_n_0, data_pop_n_1,  // words consumed this cycle
  input  logic              data_fend_0, data_fend_1,    // the head frame has been received completely
  output logic              data_drop_0, data_drop_1,    // discard the rest of the head frame
  // token stream to the splitter
  output logic              tok_valid,
  output logic [1:0]        tok_kind,     // 0 START, 1 WORD, 2 GAP
  output logic [CH_W-1:0]   tok_ch,
  output logic              tok_line,
  output logic [31:0]       tok_seq,      // START: SeqNum of the packet; GAP: first lost
  output logic [7:0]        tok_skip,
  output logic [7:0]        tok_mc,
  output logic [15:0]       tok_psize,
  output logic [63:0]       tok_ts,
  output logic [31:0]       tok_data,
  output logic              tok_last,
  output logic              tok_err,
  output logic [31:0]       tok_gap_last,
  output logic [1:0]        tok_cause,
  output logic              idle,
  // counters (omdc::DecodeStats names)
  output logic [31:0]       cnt_packets,
  output logic [31:0]       cnt_heartbeats,
  output logic [31:0]       cnt_malformed,
  output logic [31:0]       cnt_duplicate,
  output logic [31:0]       cnt_partial,
  output logic [31:0]       cnt_held,
  output logic [31:0]       cnt_filled,
  output logic [31:0]       cnt_gaps,
  output logic [31:0]       cnt_missing,
  output logic [31:0]       cnt_hb_gaps,
  output logic [31:0]       cnt_resets,
  output logic [31:0]       cnt_dup_resets,
  output logic [31:0]       cnt_reset_plus_one,
  output logic [31:0]       cnt_late_joins,
  output logic [31:0]       cnt_dropped_held,
  output logic [31:0]       cnt_pool_exhausted,
  output logic [31:0]       cnt_store_errors
);

  localparam int NCHA = 1 << CH_W;  // channel state is indexed by the full channel id
  localparam int SW  = $clog2(NSLOT);
  localparam int WW  = $clog2(WPS);
  localparam int MAXLEN = WPS * 4;
  localparam logic [1:0] TK_START = 2'd0, TK_WORD = 2'd1, TK_GAP = 2'd2;

  typedef enum logic [3:0] {
    S_IDLE, S_HDR, S_DECIDE, S_WALK, S_POST, S_OVF, S_GAP,
    S_DFIND, S_RSTART, S_RWALK, S_DEND, S_SCAN
  } state_t;
  typedef enum logic [1:0] { M_DROP, M_STREAM, M_STORE } mode_t;
  typedef enum logic [1:0] { P_NONE, P_DRAIN, P_COMMIT, P_OVF } post_t;

  state_t state;
  mode_t  mode;
  post_t  post;

  // ---------------------------------------------------------------- current packet
  logic            sel;            // input port
  logic [CH_W-1:0] p_ch;
  logic            p_line;
  logic [15:0]     p_len;
  logic [63:0]     p_ts;
  logic [14:0]     nw;             // words in the packet
  logic [31:0]     hdr [6];        // first six words
  logic [2:0]      nhdr;
  logic            hdr_last_seen;  // the packet's last word is among hdr[]
  logic            hdr_err;
  logic [14:0]     wi;             // walk index (word of the packet)
  logic            fifo_last_done; // the packet's last FIFO word has been consumed
  logic [14:0]     fw;             // words covering PktSize
  logic [31:0]     sseq;
  logic [7:0]      smc, sskip;
  logic [15:0]     spsize;
  logic [SW-1:0]   st_slot;        // STORE: target slot
  logic            st_replace;     // STORE: replaces st_old
  logic [SW-1:0]   st_old;
  logic            st_err;

  // ---------------------------------------------------------------- channels
  logic [31:0] ch_next      [NCHA];
  logic        ch_after_rst [NCHA];
  logic        ch_have_rst  [NCHA];
  logic [31:0] ch_rst_seq   [NCHA];
  logic [63:0] ch_rst_ns    [NCHA];
  logic        ch_hole      [NCHA];  // hole_since != 0
  logic [63:0] ch_hole_since[NCHA];
  logic        ch_hole_hb   [NCHA];

  // ---------------------------------------------------------------- hold slots
  logic          s_valid [NSLOT];
  logic [CH_W-1:0] s_ch  [NSLOT];
  logic [31:0]   s_sn    [NSLOT];
  logic [7:0]    s_cnt   [NSLOT];   // 0 = heartbeat placeholder
  logic          s_line  [NSLOT];
  logic [63:0]   s_rx    [NSLOT];
  logic [15:0]   s_psize [NSLOT];
  logic [31:0]   mem [NSLOT * WPS];
  logic [31:0]   mem_rdata;

  // ---------------------------------------------------------------- misc state
  logic [CH_W-1:0] cur_ch;          // channel the slot search looks at
  logic [63:0]     now;
  logic [63:0]     drain_now;
  logic            progressed;
  logic [1:0]      gap_cause;
  logic            scan_flush;
  logic            scan_clean;      // a full scan found nothing to do since the last change
  logic            flush_done;
  logic [SW-1:0]   r_slot;
  logic [14:0]     r_issue, r_fw;
  logic            r_pv, r_plast;   // replay read pipeline

  // ---------------------------------------------------------------- input mux
  wire [2:0]      in_cnt       = sel ? data_avail_1 : data_avail_0;
  wire [4*34-1:0] in_heads     = sel ? data_heads_1 : data_heads_0;
  wire [31:0]     in_word      = in_heads[31:0];
  wire            in_last      = in_heads[32];
  wire            in_err       = in_heads[33];
  wire            in_avail     = in_cnt != 3'd0;
  wire            in_fend      = sel ? data_fend_1 : data_fend_0;
  wire            pick         = !meta_empty[0] || !meta_empty[1];
  wire            pick_sel     = meta_empty[0] || (!meta_empty[1] && meta_ts_1 < meta_ts_0);  // oldest first
  wire [15:0]     pick_len     = pick_sel ? meta_len_1 : meta_len_0;
  wire [63:0]     pick_ts      = pick_sel ? meta_ts_1 : meta_ts_0;
  wire            pick_line    = pick_sel ? meta_line_1 : meta_line_0;
  wire [CH_W-1:0] pick_ch      = pick_sel ? meta_ch_1 : meta_ch_0;

  // ---------------------------------------------------------------- slot search (for cur_ch)
  logic          srch_any;
  logic [SW-1:0] srch_min;     // slot with the smallest sequence number
  logic [31:0]   srch_min_sn;
  logic [7:0]    srch_min_cnt;
  logic [63:0]   srch_min_rx;  // smallest rx timestamp among the channel's slots
  logic [SW:0]   srch_count;
  logic          free_any;
  logic [SW-1:0] free_idx;
  logic [31:0]   key;
  logic          key_found;
  logic [SW-1:0] key_idx;
  logic [7:0]    key_cnt;

  // packet header fields (valid in S_DECIDE)
  wire [15:0] h_psize = hdr[0][15:0];
  wire [7:0]  h_mc    = hdr[0][23:16];
  wire [31:0] h_sn    = hdr[1];
  wire [15:0] h_fsize = hdr[4][15:0];
  wire [15:0] h_ftype = hdr[4][31:16];
  wire [31:0] h_newseq = hdr[5];
  assign key = (h_mc == 8'd0) ? h_sn + 32'd1 : h_sn;

  always_comb begin
    srch_any = 1'b0;
    srch_min = '0;
    srch_min_sn = '0;
    srch_min_cnt = '0;
    srch_min_rx = '0;
    srch_count = '0;
    free_any = 1'b0;
    free_idx = '0;
    key_found = 1'b0;
    key_idx = '0;
    key_cnt = '0;
    for (int i = 0; i < NSLOT; i++) begin
      if (s_valid[i] && s_ch[i] == cur_ch) begin
        srch_count = srch_count + 1'b1;
        if (!srch_any || s_sn[i] < srch_min_sn) begin
          srch_min = SW'(i);
          srch_min_sn = s_sn[i];
          srch_min_cnt = s_cnt[i];
        end
        if (!srch_any || s_rx[i] < srch_min_rx) srch_min_rx = s_rx[i];
        srch_any = 1'b1;
        if (s_sn[i] == key) begin
          key_found = 1'b1;
          key_idx = SW'(i);
          key_cnt = s_cnt[i];
        end
      end
      if (!s_valid[i] && !free_any) begin
        free_any = 1'b1;
        free_idx = SW'(i);
      end
    end
  end

  // ---------------------------------------------------------------- decision (S_DECIDE)
  wire [31:0] c_next     = ch_next[p_ch];
  wire [63:0] since_rst  = p_ts > ch_rst_ns[p_ch] ? p_ts - ch_rst_ns[p_ch] : 64'd0;
  wire        is_reset   = h_mc != 8'd0 && nhdr >= 3'd5 && h_ftype == T_SEQ_RESET && h_fsize >= 16'd8;
  wire        bad_hdr    = nhdr < 3'd4 || (hdr_last_seen && hdr_err) || h_psize < 16'd16 || h_psize > p_len ||
                           (h_mc != 8'd0 && h_psize < 16'd20) || (is_reset && (h_psize < 16'd24 || nhdr < 3'd6));
  wire        dedup      = ch_have_rst[p_ch] && h_sn == ch_rst_seq[p_ch] && since_rst < cfg_dedup_ns;
  wire        plus_one   = ch_after_rst[p_ch] && h_sn == c_next + 32'd1;
  wire [31:0] eff_next   = plus_one ? h_sn : c_next;
  wire [31:0] h_last     = h_sn + {24'd0, h_mc};
  wire [14:0] h_fw       = 15'((h_psize + 16'd3) >> 2);

  // ---------------------------------------------------------------- word consumption
  wire [2:0]  hdr_need   = (nw < 15'd6) ? nw[2:0] : 3'd6;
  // Header words: up to four per cycle, stopping at the packet's last word.
  logic [2:0] hdr_n;
  logic       hdr_n_last, hdr_n_err;
  always_comb begin
    logic stop;
    stop = 1'b0;
    hdr_n = 3'd0;
    hdr_n_last = 1'b0;
    hdr_n_err = 1'b0;
    for (int k = 0; k < 4; k++)
      if (!stop && 3'(k) < in_cnt && nhdr + 3'(k) < hdr_need) begin
        hdr_n = 3'(k + 1);
        if (in_heads[34*k + 32]) begin
          hdr_n_last = 1'b1;
          hdr_n_err = in_heads[34*k + 33];
          stop = 1'b1;
        end
      end
  end
  wire        hdr_take   = state == S_HDR && hdr_n != 3'd0;
  wire        walk_done  = wi >= nw || (wi >= {12'd0, nhdr} && hdr_last_seen) || fifo_last_done;
  // Words nobody needs (a dropped packet, bytes after PktSize) are skipped up
  // to four per cycle, stopping at the packet's last word.
  wire        skip_mode  = state == S_WALK && !walk_done && wi >= {12'd0, nhdr} && (mode == M_DROP || wi >= fw);
  logic [2:0] skip_n;
  logic       skip_last;
  always_comb begin
    logic stop;
    stop = 1'b0;
    skip_n = 3'd0;
    skip_last = 1'b0;
    for (int k = 0; k < 4; k++)
      if (!stop && 3'(k) < in_cnt && wi + 15'(k) < nw) begin
        skip_n = 3'(k + 1);
        if (in_heads[34*k + 32]) begin
          skip_last = 1'b1;
          stop = 1'b1;
        end
      end
  end
  wire        skip_drop  = skip_mode && in_fend;  // the whole frame is in: drop the rest at once
  wire        walk_fifo  = state == S_WALK && !walk_done && !skip_mode && wi >= {12'd0, nhdr};
  wire        walk_take  = walk_fifo && in_avail;
  wire        walk_step  = state == S_WALK && !walk_done && !skip_mode && (wi < {12'd0, nhdr} || in_avail);
  wire [31:0] walk_word  = wi < {12'd0, nhdr} ? hdr[wi[2:0]] : in_word;
  wire        walk_wlast = wi < {12'd0, nhdr} ? (hdr_last_seen && wi == {12'd0, nhdr} - 15'd1) : in_last;
  wire        walk_werr  = wi < {12'd0, nhdr} ? (walk_wlast && hdr_err) : in_err;
  // This cycle's step ends the walk (S_POST follows directly).
  wire        walk_fin   = skip_mode ? (skip_drop || skip_last || wi + 15'(skip_n) >= nw)
                                     : walk_step && (wi + 15'd1 >= nw || (walk_take && in_last) ||
                                                     (wi < {12'd0, nhdr} && wi + 15'd1 >= {12'd0, nhdr} && hdr_last_seen));

  always_comb begin
    logic [2:0] n;
    meta_pop = 2'b00;
    if (state == S_IDLE && pick) meta_pop[pick_sel] = 1'b1;
    n = hdr_take ? hdr_n : walk_take ? 3'd1 : (skip_mode && !skip_drop) ? skip_n : 3'd0;
    data_pop_n_0 = sel ? 3'd0 : n;
    data_pop_n_1 = sel ? n : 3'd0;
    data_drop_0 = skip_drop && !sel;
    data_drop_1 = skip_drop && sel;
  end

  wire [63:0] now_in = now_ns > now ? now_ns : now;

  // Expiry scan, all channels at once (omdc::Arbiter::expire / finish). A
  // channel has a pending hole exactly when it holds slots, so ch_hole stands
  // for "held is not empty". The lowest due channel goes first (the model's
  // channel order is irrelevant: channels are independent).
  logic            due_any;
  logic [CH_W-1:0] due_ch;
  always_comb begin
    due_any = 1'b0;
    due_ch = '0;
    for (int c = NCH - 1; c >= 0; c--)
      if (ch_hole[c] && (scan_flush || now_in - ch_hole_since[c] >= cfg_hold_ns)) begin
        due_any = 1'b1;
        due_ch = CH_W'(c);
      end
  end
  wire [63:0] dend_since = srch_min_rx < drain_now ? srch_min_rx : drain_now;

  assign idle = state == S_IDLE && !pick && scan_clean && (!flush || flush_done);

  // ---------------------------------------------------------------- slot memory
  logic          mem_we;
  logic [SW+WW-1:0] mem_waddr, mem_raddr;
  logic          mem_re;
  assign mem_we    = state == S_WALK && mode == M_STORE && walk_step && wi < fw;
  assign mem_waddr = {st_slot, wi[WW-1:0]};
  assign mem_re    = state == S_RWALK && r_issue < r_fw;
  assign mem_raddr = {r_slot, r_issue[WW-1:0]};
  always_ff @(posedge clk) begin
    if (mem_we) mem[mem_waddr] <= walk_word;
    if (mem_re) mem_rdata <= mem[mem_raddr];
  end

  // ---------------------------------------------------------------- main FSM
  task automatic note_hole(input logic [CH_W-1:0] c, input logic [63:0] ts, input logic hb);
    if (!ch_hole[c]) begin
      ch_hole[c] <= 1'b1;
      ch_hole_since[c] <= ts == 64'd0 ? 64'd1 : ts;
      ch_hole_hb[c] <= hb;
    end
  endtask

  // Packet delivered from the line (S_DECIDE): START token, then its words.
  task automatic start_stream(input logic [7:0] skip);
    tok_valid <= 1'b1;
    tok_kind <= TK_START;
    tok_ch <= p_ch;
    tok_line <= p_line;
    tok_seq <= h_sn;
    tok_skip <= skip;
    tok_mc <= h_mc;
    tok_psize <= h_psize;
    tok_ts <= p_ts;
    mode <= M_STREAM;
    wi <= 15'd4;
  endtask

  // omdc::Arbiter::expire after a packet, when the packet changed no slots.
  task automatic scan_now();
    if (due_any) begin
      cur_ch <= due_ch;
      gap_cause <= GAP_HOLD_TIMEOUT;
      state <= S_GAP;
    end else begin
      scan_clean <= 1'b1;
      state <= S_IDLE;
    end
  endtask

  always_ff @(posedge clk) begin
    if (rst) begin
      state <= S_IDLE;
      now <= '0;
      scan_clean <= 1'b0;
      flush_done <= 1'b0;
      tok_valid <= 1'b0;
      r_pv <= 1'b0;
      cur_ch <= '0;
      for (int c = 0; c < NCHA; c++) begin
        ch_next[c] <= '0;
        ch_after_rst[c] <= 1'b0;
        ch_have_rst[c] <= 1'b0;
        ch_hole[c] <= 1'b0;
      end
      for (int i = 0; i < NSLOT; i++) s_valid[i] <= 1'b0;
      {cnt_packets, cnt_heartbeats, cnt_malformed, cnt_duplicate, cnt_partial, cnt_held, cnt_filled, cnt_gaps,
       cnt_missing, cnt_hb_gaps, cnt_resets, cnt_dup_resets, cnt_reset_plus_one, cnt_late_joins, cnt_dropped_held,
       cnt_pool_exhausted, cnt_store_errors} <= '0;
    end else begin
      tok_valid <= 1'b0;
      if (now_ns > now) begin
        now <= now_ns;
        scan_clean <= 1'b0;
      end
      if (!flush) flush_done <= 1'b0;

      case (state)
        // ------------------------------------------------------------ pick a packet / background scans
        S_IDLE: begin
          if (pick) begin
            sel <= pick_sel;
            p_ch <= pick_ch;
            cur_ch <= pick_ch;
            p_line <= pick_line;
            p_len <= pick_len;
            p_ts <= pick_ts;
            if (pick_ts > now_in) now <= pick_ts;
            nw <= 15'((pick_len + 16'd3) >> 2);
            nhdr <= '0;
            hdr_last_seen <= 1'b0;
            hdr_err <= 1'b0;
            fifo_last_done <= 1'b0;
            scan_clean <= 1'b0;
            scan_flush <= 1'b0;
            cnt_packets <= cnt_packets + 32'd1;
            if (pick_len < 16'd16 || pick_len > 16'(MAXLEN)) begin
              cnt_malformed <= cnt_malformed + 32'd1;
              mode <= M_DROP;
              post <= P_NONE;
              wi <= '0;
              state <= S_WALK;
            end else begin
              state <= S_HDR;
            end
          end else if (flush && !flush_done) begin
            scan_flush <= 1'b1;
            state <= S_SCAN;
          end else if (!scan_clean) begin
            scan_flush <= 1'b0;
            state <= S_SCAN;
          end
        end

        // ------------------------------------------------------------ header words
        S_HDR: begin
          if (hdr_take) begin
            for (int k = 0; k < 4; k++)
              if (3'(k) < hdr_n) hdr[nhdr + 3'(k)] <= in_heads[34*k +: 32];
            nhdr <= nhdr + hdr_n;
            if (hdr_n_last) begin
              hdr_last_seen <= 1'b1;
              hdr_err <= hdr_n_err;
            end
            if (hdr_n_last || nhdr + hdr_n == hdr_need) state <= S_DECIDE;
          end
        end

        // ------------------------------------------------------------ omdc::Arbiter::on_packet
        S_DECIDE: begin
          mode <= M_DROP;
          post <= P_NONE;
          wi <= {12'd0, nhdr};
          fw <= h_fw;
          sseq <= h_sn;
          smc <= h_mc;
          spsize <= h_psize;
          sskip <= '0;
          st_err <= 1'b0;
          state <= S_WALK;
          if (bad_hdr) begin
            cnt_malformed <= cnt_malformed + 32'd1;
          end else if (h_mc == 8'd0) begin
            cnt_heartbeats <= cnt_heartbeats + 32'd1;
            if (c_next != 32'd0 && h_sn >= c_next && h_sn != 32'hFFFF_FFFF && !key_found) begin
              if (free_any) begin
                s_valid[free_idx] <= 1'b1;
                s_ch[free_idx] <= p_ch;
                s_sn[free_idx] <= h_sn + 32'd1;
                s_cnt[free_idx] <= 8'd0;
                s_line[free_idx] <= p_line;
                s_rx[free_idx] <= p_ts;
                s_psize[free_idx] <= 16'd0;
                note_hole(p_ch, p_ts, 1'b1);
                post <= P_OVF;
              end else begin
                cnt_pool_exhausted <= cnt_pool_exhausted + 32'd1;
              end
            end
          end else if (is_reset) begin
            if (dedup) begin
              cnt_dup_resets <= cnt_dup_resets + 32'd1;
            end else begin
              cnt_resets <= cnt_resets + 32'd1;
              cnt_dropped_held <= cnt_dropped_held + 32'(srch_count);
              for (int i = 0; i < NSLOT; i++)
                if (s_ch[i] == p_ch) s_valid[i] <= 1'b0;
              ch_hole[p_ch] <= 1'b0;
              ch_next[p_ch] <= h_mc == 8'd1 ? h_newseq : h_last;
              ch_after_rst[p_ch] <= h_mc == 8'd1;
              ch_have_rst[p_ch] <= 1'b1;
              ch_rst_seq[p_ch] <= h_sn;
              ch_rst_ns[p_ch] <= p_ts;
              start_stream(8'd0);
            end
          end else if (c_next == 32'd0) begin
            cnt_late_joins <= cnt_late_joins + 32'd1;
            ch_next[p_ch] <= h_last;
            start_stream(8'd0);
          end else begin
            if (ch_after_rst[p_ch]) begin
              ch_after_rst[p_ch] <= 1'b0;
              if (plus_one) cnt_reset_plus_one <= cnt_reset_plus_one + 32'd1;
            end
            if (h_last <= eff_next) begin
              cnt_duplicate <= cnt_duplicate + 32'd1;
              ch_next[p_ch] <= eff_next;
            end else if (h_sn <= eff_next) begin
              if (eff_next != h_sn) cnt_partial <= cnt_partial + 32'd1;
              ch_next[p_ch] <= h_last;
              post <= P_DRAIN;
              start_stream(8'(eff_next - h_sn));
            end else begin
              cnt_held <= cnt_held + 32'd1;
              ch_next[p_ch] <= eff_next;
              note_hole(p_ch, p_ts, 1'b0);
              if (key_found && key_cnt >= h_mc) begin
                post <= P_OVF;  // the held copy already covers as much
              end else if (free_any) begin
                mode <= M_STORE;
                post <= P_COMMIT;
                st_slot <= free_idx;
                st_replace <= key_found;
                st_old <= key_idx;
                wi <= '0;
              end else begin
                cnt_pool_exhausted <= cnt_pool_exhausted + 32'd1;
              end
            end
          end
        end

        // ------------------------------------------------------------ stream / store / drop the words
        S_WALK: begin
          if (walk_done) begin
            state <= S_POST;
          end else if (skip_mode) begin
            wi <= wi + 15'(skip_n);
            if (skip_last || skip_drop) fifo_last_done <= 1'b1;
            if (walk_fin) state <= S_POST;
          end else if (walk_step) begin
            if (mode == M_STREAM && wi < fw) begin
              tok_valid <= 1'b1;
              tok_kind <= TK_WORD;
              tok_data <= walk_word;
              tok_last <= wi == fw - 15'd1 || walk_wlast;
              tok_err <= walk_werr;
            end
            if (mode == M_STORE && wi < fw && (walk_werr || (walk_wlast && wi != fw - 15'd1))) st_err <= 1'b1;
            if (walk_take && in_last) fifo_last_done <= 1'b1;
            wi <= wi + 15'd1;
            if (walk_fin) state <= S_POST;
          end
        end

        S_POST: begin
          case (post)
            P_DRAIN: begin
              if (srch_any) begin
                drain_now <= p_ts;
                progressed <= 1'b0;
                state <= S_DFIND;
              end else begin
                ch_hole[cur_ch] <= 1'b0;  // nothing held (kept consistent)
                scan_now();
              end
            end
            P_COMMIT: begin
              if (st_err) begin
                cnt_store_errors <= cnt_store_errors + 32'd1;
                scan_now();
              end else begin
                s_valid[st_slot] <= 1'b1;
                s_ch[st_slot] <= p_ch;
                s_sn[st_slot] <= sseq;
                s_cnt[st_slot] <= smc;
                s_line[st_slot] <= p_line;
                s_rx[st_slot] <= p_ts;
                s_psize[st_slot] <= spsize;
                if (st_replace) s_valid[st_old] <= 1'b0;
                state <= S_OVF;
              end
            end
            P_OVF: state <= S_OVF;
            default: scan_now();
          endcase
        end

        S_OVF: begin
          if (srch_count > (SW+1)'(MAXH)) begin
            gap_cause <= GAP_OVERFLOW;
            state <= S_GAP;
          end else begin
            state <= S_SCAN;
          end
        end

        // ------------------------------------------------------------ omdc::Arbiter::declare_gap
        S_GAP: begin
          if (srch_any && srch_min_sn > ch_next[cur_ch]) begin
            cnt_gaps <= cnt_gaps + 32'd1;
            cnt_missing <= cnt_missing + (srch_min_sn - ch_next[cur_ch]);
            tok_valid <= 1'b1;
            tok_kind <= TK_GAP;
            tok_ch <= cur_ch;
            tok_seq <= ch_next[cur_ch];
            tok_gap_last <= srch_min_sn - 32'd1;
            if (gap_cause == GAP_HOLD_TIMEOUT && ch_hole_hb[cur_ch]) begin
              tok_cause <= GAP_HEARTBEAT;
              cnt_hb_gaps <= cnt_hb_gaps + 32'd1;
            end else begin
              tok_cause <= gap_cause;
            end
            ch_next[cur_ch] <= srch_min_sn;
          end
          ch_hole[cur_ch] <= 1'b0;
          drain_now <= now_in;
          progressed <= 1'b0;
          state <= S_DFIND;
        end

        // ------------------------------------------------------------ omdc::Arbiter::drain
        S_DFIND: begin
          if (!srch_any || srch_min_sn > ch_next[cur_ch]) begin
            state <= S_DEND;
          end else begin
            progressed <= 1'b1;
            if (srch_min_cnt == 8'd0) begin
              s_valid[srch_min] <= 1'b0;  // heartbeat placeholder reached
            end else if (srch_min_sn + {24'd0, srch_min_cnt} <= ch_next[cur_ch]) begin
              cnt_duplicate <= cnt_duplicate + 32'd1;
              s_valid[srch_min] <= 1'b0;
            end else begin
              if (ch_next[cur_ch] != srch_min_sn) cnt_partial <= cnt_partial + 32'd1;
              sskip <= 8'(ch_next[cur_ch] - srch_min_sn);
              ch_next[cur_ch] <= srch_min_sn + {24'd0, srch_min_cnt};
              r_slot <= srch_min;
              state <= S_RSTART;
            end
          end
        end

        S_RSTART: begin
          tok_valid <= 1'b1;
          tok_kind <= TK_START;
          tok_ch <= cur_ch;
          tok_line <= s_line[r_slot];
          tok_seq <= s_sn[r_slot];
          tok_skip <= sskip;
          tok_mc <= s_cnt[r_slot];
          tok_psize <= s_psize[r_slot];
          tok_ts <= s_rx[r_slot];
          r_issue <= 15'd4;
          r_fw <= 15'((s_psize[r_slot] + 16'd3) >> 2);
          r_pv <= 1'b0;
          state <= S_RWALK;
        end

        S_RWALK: begin
          r_pv <= mem_re;
          r_plast <= r_issue == r_fw - 15'd1;
          if (mem_re) r_issue <= r_issue + 15'd1;
          if (r_pv) begin
            tok_valid <= 1'b1;
            tok_kind <= TK_WORD;
            tok_data <= mem_rdata;
            tok_last <= r_plast;
            tok_err <= 1'b0;
          end
          if (!mem_re && !r_pv) begin
            s_valid[r_slot] <= 1'b0;
            state <= S_DFIND;
          end
        end

        S_DEND: begin
          if (!srch_any) begin
            if (progressed && ch_hole[cur_ch]) cnt_filled <= cnt_filled + 32'd1;
            ch_hole[cur_ch] <= 1'b0;
          end else if (progressed) begin
            // A new hole is at the front; known since its packet arrived.
            ch_hole[cur_ch] <= 1'b1;
            ch_hole_since[cur_ch] <= dend_since == 64'd0 ? 64'd1 : dend_since;
            ch_hole_hb[cur_ch] <= srch_min_cnt == 8'd0;
          end
          state <= S_SCAN;
        end

        // ------------------------------------------------------------ omdc::Arbiter::expire / finish
        S_SCAN: begin
          if (due_any) begin
            cur_ch <= due_ch;
            gap_cause <= scan_flush ? GAP_END : GAP_HOLD_TIMEOUT;
            state <= S_GAP;
          end else begin
            if (scan_flush) flush_done <= 1'b1;
            else scan_clean <= 1'b1;
            state <= S_IDLE;
          end
        end

        default: state <= S_IDLE;
      endcase
    end
  end

endmodule
