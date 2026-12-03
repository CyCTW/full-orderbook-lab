// Per-port packet data FIFO between the UDP parser and the arbiter.
//
// * Admission per frame: a frame is written only if all of its words fit
//   (checked on its first word, whose meta carries the length). Overflow thus
//   loses whole packets, which the other line or a declared gap covers; a
//   partial packet would leave the arbiter waiting for words that never come.
// * The four oldest words are visible at once and up to four can be popped per
//   cycle (the arbiter reads a packet header in two cycles). In an FPGA build
//   the memory is four banks interleaved by word address.
// * The end of every frame written is queued. Once the head frame has been
//   written completely, `drop` discards the rest of it in one cycle: a
//   duplicate packet (normally the slower line's copy) costs the arbiter its
//   header read only. Popping a frame's last word dequeues its end as well.

module pkt_fifo #(
  parameter int DEPTH = 1024,  // words, power of two
  parameter int MW = 85        // meta width
) (
  input  logic          clk,
  input  logic          rst,
  // from the parser
  input  logic          in_valid,
  input  logic          in_sop,
  input  logic [13:0]   in_words,  // with in_sop: words in this frame
  input  logic [MW-1:0] in_meta,   // with in_sop
  input  logic [33:0]   in_word,   // {err, last, data}
  // to the arbiter
  output logic          meta_empty,
  output logic [MW-1:0] meta_head,
  input  logic          meta_pop,
  output logic [2:0]    avail,     // min(words stored, 4)
  output logic [4*34-1:0] heads,   // word k at [34k +: 34]
  input  logic [2:0]    pop_n,
  output logic          frame_end, // the head frame has been written completely
  input  logic          drop,      // with frame_end: discard the rest of the head frame
  output logic [31:0]   dropped_frames
);
  localparam int AW = $clog2(DEPTH);
  localparam int MD = 16;  // meta entries
  logic [33:0]   mem [DEPTH];
  logic [AW:0]   wp, rp;
  logic [MW-1:0] mmem [MD];
  logic [4:0]    mwp, mrp;
  logic          admit;  // current frame is being written
  // Frame ends (pointer after the last word). Frames with data in the FIFO:
  // at most MD unpicked plus the one being read, so 32 entries never fill.
  localparam int FD = 32;
  logic [AW:0]   fmem [FD];
  logic [5:0]    fwp, frp;
  logic          popped_last;

  wire [AW:0] used  = wp - rp;
  wire [AW:0] room  = (AW+1)'(DEPTH) - used;
  wire        mfull = (mwp - mrp) == 5'(MD);
  wire        fits  = {2'b0, in_words} <= 16'(room) && !mfull;
  wire        wr    = in_valid && (in_sop ? fits : admit);

  assign meta_empty = mwp == mrp;
  assign meta_head  = mmem[mrp[3:0]];
  assign avail      = used >= (AW+1)'(4) ? 3'd4 : 3'(used);
  for (genvar k = 0; k < 4; k++) begin : g_head
    assign heads[34*k +: 34] = mem[AW'(rp + (AW+1)'(k))];
  end
  assign frame_end = fwp != frp;
  always_comb begin
    popped_last = 1'b0;
    for (int k = 0; k < 4; k++)
      if (3'(k) < pop_n && heads[34*k + 32]) popped_last = 1'b1;
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      wp <= '0;
      rp <= '0;
      mwp <= '0;
      mrp <= '0;
      admit <= 1'b0;
      fwp <= '0;
      frp <= '0;
      dropped_frames <= '0;
    end else begin
      if (in_valid && in_sop) begin
        admit <= fits;
        if (fits) begin
          mmem[mwp[3:0]] <= in_meta;
          mwp <= mwp + 5'd1;
        end else begin
          dropped_frames <= dropped_frames + 32'd1;
        end
      end
      if (wr) begin
        mem[wp[AW-1:0]] <= in_word;
        wp <= wp + 1'b1;
        if (in_word[32]) begin
          fmem[fwp[4:0]] <= wp + 1'b1;
          fwp <= fwp + 6'd1;
        end
      end
      if (meta_pop && !meta_empty) mrp <= mrp + 5'd1;
      if (drop && frame_end) begin
        rp <= fmem[frp[4:0]];
        frp <= frp + 6'd1;
      end else begin
        rp <= rp + (AW+1)'(pop_n);
        if (popped_last) frp <= frp + 6'd1;
      end
    end
  end
endmodule
