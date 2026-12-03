// OMD-C message splitter: arbiter tokens -> one message per output record.
//
// WORD tokens carry packet bytes 16..PktSize-1, four per cycle. The splitter
// walks MsgSize fields, gathers the first 32 bytes of each message aligned to
// byte 0 (every field of the order/trade messages lies there; longer messages
// are passed on with type and size only), and emits a message as soon as its
// last byte arrives (cut-through). Messages are at least 4 bytes, so at most
// one completes per word. Messages before `skip` (already delivered from the
// other line) are walked but not emitted; bytes after the last message are
// ignored.
//
// Structure errors (MsgSize < 4, a message crossing PktSize, fewer than
// MsgCount messages before the packet ends) stop the packet; the messages
// not delivered are reported once as MALFORMED [first, last]. GAP tokens pass
// through in order.

module omdc_split #(
  parameter int CH_W = 4
) (
  input  logic              clk,
  input  logic              rst,
  input  logic              tok_valid,
  input  logic [1:0]        tok_kind,
  input  logic [CH_W-1:0]   tok_ch,
  input  logic              tok_line,
  input  logic [31:0]       tok_seq,
  input  logic [7:0]        tok_skip,
  input  logic [7:0]        tok_mc,
  input  logic [15:0]       tok_psize,
  input  logic [63:0]       tok_ts,
  input  logic [31:0]       tok_data,
  input  logic              tok_last,
  input  logic              tok_err,
  input  logic [31:0]       tok_gap_last,
  input  logic [1:0]        tok_cause,
  output logic [1:0]        o_kind,      // 0 none, 1 message, 2 gap, 3 malformed
  output logic [CH_W-1:0]   o_ch,
  output logic              o_line,
  output logic [63:0]       o_ts,
  output logic [31:0]       o_seq,       // message seq; gap / malformed: first
  output logic [31:0]       o_last,      // gap / malformed: last
  output logic [1:0]        o_cause,
  output logic [15:0]       o_size,
  output logic [255:0]      o_buf,       // message bytes 0..31, byte 0 in [7:0]
  output logic              idle
);
  localparam logic [1:0] TK_START = 2'd0, TK_WORD = 2'd1, TK_GAP = 2'd2;
  localparam logic [1:0] K_NONE = 2'd0, K_MSG = 2'd1, K_GAP = 2'd2, K_MALF = 2'd3;

  // packet context
  logic [CH_W-1:0] c_ch;
  logic            c_line;
  logic [63:0]     c_ts;
  logic [31:0]     c_base;
  logic [7:0]      c_skip, c_mc;
  logic [15:0]     c_psize;
  // walk state
  logic [15:0]  p;        // packet byte offset of the next word's byte 0
  logic [7:0]   mi;       // index of the message being gathered
  logic [15:0]  moff;     // bytes of it seen so far
  logic [15:0]  msize;
  logic [15:0]  mstart;
  logic [7:0]   size_lo;
  logic         done, bad;
  logic [255:0] buf_q;
  // MALFORMED waiting for a free output cycle
  logic         mf_pend;
  logic [31:0]  mf_first, mf_last;

  // ---------------------------------------------------------------- one word, four bytes
  logic [15:0]  n_p, n_moff, n_msize, n_mstart;
  logic [7:0]   n_mi, n_size_lo;
  logic         n_done, n_bad;
  logic [255:0] n_buf;
  logic         emit;
  logic [255:0] e_buf;
  logic [15:0]  e_size;
  logic [31:0]  e_seq;

  always_comb begin
    logic [7:0]  b;
    logic [15:0] off;
    logic [16:0] end_off;
    b = '0;
    off = '0;
    end_off = '0;
    n_p = p;
    n_mi = mi;
    n_moff = moff;
    n_msize = msize;
    n_mstart = mstart;
    n_size_lo = size_lo;
    n_done = done;
    n_bad = bad;
    n_buf = buf_q;
    emit = 1'b0;
    e_buf = '0;
    e_size = '0;
    e_seq = '0;
    if (tok_valid && tok_kind == TK_WORD) begin
      for (int k = 0; k < 4; k++) begin
        b = tok_data[k*8 +: 8];
        off = p + 16'(k);
        if (!n_done && !n_bad && off < c_psize) begin
          if (n_moff == 16'd0) begin
            n_mstart = off;
            n_size_lo = b;
          end
          if (n_moff == 16'd1) begin
            n_msize = {b, n_size_lo};
            end_off = {1'b0, n_mstart} + {1'b0, b, n_size_lo};
            if ({b, n_size_lo} < 16'd4 || end_off > {1'b0, c_psize}) n_bad = 1'b1;
          end
          if (!n_bad) begin
            if (n_moff < 16'd32) n_buf[n_moff[4:0]*8 +: 8] = b;
            n_moff = n_moff + 16'd1;
            if (n_moff >= 16'd2 && n_moff == n_msize) begin
              if (n_mi >= c_skip) begin
                emit = 1'b1;
                e_buf = n_buf;
                e_size = n_msize;
                e_seq = c_base + {24'd0, n_mi};
              end
              n_mi = n_mi + 8'd1;
              n_moff = 16'd0;
              if (n_mi == c_mc) n_done = 1'b1;
            end
          end
        end
      end
      n_p = p + 16'd4;
      if ((tok_last || tok_err) && !n_done) n_bad = 1'b1;  // packet ended early
    end
  end

  wire        newly_bad = n_bad && !bad;
  wire [7:0]  mf_from   = n_mi > c_skip ? n_mi : c_skip;
  wire        mf_any    = mf_from < c_mc;

  always_ff @(posedge clk) begin
    if (rst) begin
      o_kind <= K_NONE;
      mf_pend <= 1'b0;
      done <= 1'b1;
      bad <= 1'b0;
    end else begin
      o_kind <= K_NONE;
      if (tok_valid && tok_kind == TK_START) begin
        c_ch <= tok_ch;
        c_line <= tok_line;
        c_ts <= tok_ts;
        c_base <= tok_seq;
        c_skip <= tok_skip;
        c_mc <= tok_mc;
        c_psize <= tok_psize;
        p <= 16'd16;
        mi <= '0;
        moff <= '0;
        done <= tok_mc == 8'd0;
        bad <= 1'b0;
      end else if (tok_valid && tok_kind == TK_WORD) begin
        p <= n_p;
        mi <= n_mi;
        moff <= n_moff;
        msize <= n_msize;
        mstart <= n_mstart;
        size_lo <= n_size_lo;
        done <= n_done;
        bad <= n_bad;
        buf_q <= n_buf;
      end

      if (tok_valid && tok_kind == TK_GAP) begin
        o_kind <= K_GAP;
        o_ch <= tok_ch;
        o_seq <= tok_seq;
        o_last <= tok_gap_last;
        o_cause <= tok_cause;
      end else if (emit) begin
        o_kind <= K_MSG;
        o_ch <= c_ch;
        o_line <= c_line;
        o_ts <= c_ts;
        o_seq <= e_seq;
        o_size <= e_size;
        o_buf <= e_buf;
      end else if (mf_pend) begin
        o_kind <= K_MALF;
        o_ch <= c_ch;
        o_line <= c_line;
        o_ts <= c_ts;
        o_seq <= mf_first;
        o_last <= mf_last;
        mf_pend <= 1'b0;
      end

      if (newly_bad && mf_any) begin
        if (!emit && !(tok_valid && tok_kind == TK_GAP) && !mf_pend) begin
          o_kind <= K_MALF;
          o_ch <= c_ch;
          o_line <= c_line;
          o_ts <= c_ts;
          o_seq <= c_base + {24'd0, mf_from};
          o_last <= c_base + {24'd0, c_mc} - 32'd1;
        end else begin
          mf_pend <= 1'b1;
          mf_first <= c_base + {24'd0, mf_from};
          mf_last <= c_base + {24'd0, c_mc} - 32'd1;
        end
      end
    end
  end

  assign idle = !mf_pend;

endmodule
