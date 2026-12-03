// Ethernet (+ optional 802.1Q tag) / IPv4 / UDP receive parser, 32-bit datapath.
//
// Input: AXI-Stream from the MAC without preamble and FCS, frame byte 0 in
// s_data[7:0]; s_ts is the start-of-frame timestamp (first beat), s_err the
// MAC's bad-frame flag (last beat). No backpressure (a MAC cannot wait).
//
// Accepted: IPv4 without options (IHL 5), unfragmented, protocol UDP, and a
// (destination group, UDP port) found in the channel table, which gives the
// arbitration channel and line (A/B). Everything else is dropped and counted.
//
// Output: the UDP payload realigned so payload byte 0 is in m_data[7:0] of the
// first word, exactly ceil(len/4) words for a complete frame, length taken
// from the UDP header (Ethernet padding is not passed on). Meta (channel,
// line, len, ts) is valid with m_sop. Cut-through: every word leaves as soon as
// its bytes have arrived, except the final word, which is released when the
// frame ends so that m_err (MAC error, or frame shorter than the UDP length) can
// travel with m_last. A truncated frame ends early with m_last & m_err.

module eth_udp_rx #(
  parameter int NTAB = 8,
  parameter int CH_W = 4
) (
  input  logic                    clk,
  input  logic                    rst,
  input  logic                    s_valid,
  input  logic [31:0]             s_data,
  input  logic [3:0]              s_keep,
  input  logic                    s_last,
  input  logic                    s_err,
  input  logic [63:0]             s_ts,
  // channel table write port
  input  logic                    tab_we,
  input  logic [$clog2(NTAB)-1:0] tab_idx,
  input  logic                    tab_valid,
  input  logic [31:0]             tab_ip,
  input  logic [15:0]             tab_port,
  input  logic [CH_W-1:0]         tab_ch,
  input  logic                    tab_line,
  // realigned UDP payload
  output logic                    m_valid,
  output logic [31:0]             m_data,
  output logic                    m_sop,
  output logic                    m_last,
  output logic                    m_err,
  output logic [CH_W-1:0]         m_ch,
  output logic                    m_line,
  output logic [15:0]             m_len,
  output logic [63:0]             m_ts,
  output logic                    idle,
  output logic [31:0]             cnt_frames,
  output logic [31:0]             cnt_accepted,
  output logic [31:0]             cnt_errors
);

  // ---------------------------------------------------------------- channel table
  logic                tv [NTAB];
  logic [31:0]         tip [NTAB];
  logic [15:0]         tport [NTAB];
  logic [CH_W-1:0]     tch [NTAB];
  logic                tline [NTAB];

  always_ff @(posedge clk) begin
    if (rst) begin
      for (int i = 0; i < NTAB; i++) tv[i] <= 1'b0;
    end else if (tab_we) begin
      tv[tab_idx]    <= tab_valid;
      tip[tab_idx]   <= tab_ip;
      tport[tab_idx] <= tab_port;
      tch[tab_idx]   <= tab_ch;
      tline[tab_idx] <= tab_line;
    end
  end

  // ---------------------------------------------------------------- frame parsing
  logic [15:0] w;          // beat index in the frame
  logic        in_frame;   // a frame has started (w > 0)
  logic        vlan;
  logic        ok;         // headers acceptable so far
  logic [15:0] dst_ip_hi, dst_ip_lo;
  logic        acc;        // frame accepted (decided at normalized beat 9)
  logic [15:0] len;        // UDP payload length
  logic [13:0] nwords;     // ceil(len / 4)
  logic        short_last; // the last payload word holds 1 or 2 bytes
  logic [15:0] prev_hi;    // bytes 2..3 of the previous beat
  logic        sop_pend;   // next emitted word is the first
  logic        fin_formed; // the final word has been formed (staged or sent)
  logic        fin_pend;   // final word staged, waiting for the end of frame / a free output
  logic        fin_ready;  // the frame has ended: the staged final word may go
  logic [31:0] fin_data;
  logic        fin_err;
  logic        fin_sop;

  // Normalized beat index: the beat number the same bytes would have without a VLAN tag.
  wire [15:0] n = (vlan && w >= 16'd4) ? w - 16'd1 : w;
  wire        tag_beat = (w == 16'd3) || (w == 16'd4 && vlan);  // carries an EtherType + IP byte 0
  wire [15:0] etype = {s_data[7:0], s_data[15:8]};

  // Table lookup on beat 9 (destination port is in this beat).
  wire [15:0] port_now = {s_data[7:0], s_data[15:8]};
  wire [15:0] udp_len_now = {s_data[23:16], s_data[31:24]};
  logic            hit;
  logic [CH_W-1:0] hit_ch;
  logic            hit_line;
  always_comb begin
    hit = 1'b0;
    hit_ch = '0;
    hit_line = 1'b0;
    for (int i = 0; i < NTAB; i++)
      if (!hit && tv[i] && tip[i] == {dst_ip_hi, dst_ip_lo} && tport[i] == port_now) begin
        hit = 1'b1;
        hit_ch = tch[i];
        hit_line = tline[i];
      end
  end

  // Output word selection for the current beat (only meaningful when acc).
  wire [15:0] j_cur  = n - 16'd11;  // word completed by bytes 0..1 of this beat
  wire [15:0] j_next = n - 16'd10;  // word whose bytes 0..1 are bytes 2..3 of this beat
  // acc is cleared on beat 0 and valid from beat 1; it only turns on at beat 9.
  wire        beat_payload = s_valid && w != 16'd0 && acc && !tag_beat;
  wire        reg_word   = beat_payload && n >= 16'd11 && j_cur < {2'b0, nwords} - 16'd1;
  wire        fin_reg    = beat_payload && n >= 16'd11 && j_cur == {2'b0, nwords} - 16'd1 && !short_last && !fin_formed;
  wire        fin_short  = beat_payload && n >= 16'd10 && j_next == {2'b0, nwords} - 16'd1 && short_last && !fin_formed;
  wire [31:0] word_full  = {s_data[15:0], prev_hi};
  wire [31:0] word_short = {16'h0, s_data[31:16]};
  // Truncated: the frame ends before its final payload word was formed.
  wire        trunc      = s_valid && w != 16'd0 && s_last && acc && !fin_formed && !fin_reg && !fin_short;

  always_ff @(posedge clk) begin
    if (rst) begin
      w <= '0;
      in_frame <= 1'b0;
      vlan <= 1'b0;
      ok <= 1'b1;
      acc <= 1'b0;
      fin_formed <= 1'b0;
      fin_pend <= 1'b0;
      fin_ready <= 1'b0;
      m_valid <= 1'b0;
      cnt_frames <= '0;
      cnt_accepted <= '0;
      cnt_errors <= '0;
      sop_pend <= 1'b0;
    end else begin
      m_valid <= 1'b0;
      m_sop <= 1'b0;
      m_last <= 1'b0;
      m_err <= 1'b0;

      // Staged final word goes out once the frame has ended and the output is free.
      if (fin_pend && fin_ready && !reg_word) begin
        m_valid <= 1'b1;
        m_data <= fin_data;
        m_sop <= fin_sop;
        m_last <= 1'b1;
        m_err <= fin_err;
        fin_pend <= 1'b0;
        fin_ready <= 1'b0;
      end

      if (s_valid) begin
        prev_hi <= s_data[31:16];
        if (w == 16'd0) begin
          m_ts <= s_ts;
          vlan <= 1'b0;
          ok <= 1'b1;
          acc <= 1'b0;
          fin_formed <= 1'b0;
          sop_pend <= 1'b1;
        end

        // ---- header checks
        if (w == 16'd3) begin
          if (etype == 16'h8100) vlan <= 1'b1;
          else if (etype != 16'h0800 || s_data[23:16] != 8'h45) ok <= 1'b0;
        end
        if (w == 16'd4 && vlan && (etype != 16'h0800 || s_data[23:16] != 8'h45)) ok <= 1'b0;
        if (!tag_beat) begin
          if (n == 16'd5 && ((({s_data[7:0], s_data[15:8]}) & 16'h3FFF) != 16'h0 || s_data[31:24] != 8'd17)) ok <= 1'b0;
          if (n == 16'd7) dst_ip_hi <= {s_data[23:16], s_data[31:24]};
          if (n == 16'd8) dst_ip_lo <= {s_data[7:0], s_data[15:8]};
          if (n == 16'd9) begin
            acc <= ok && hit && udp_len_now > 16'd8;
            m_ch <= hit_ch;
            m_line <= hit_line;
            len <= udp_len_now - 16'd8;
            m_len <= udp_len_now - 16'd8;
            nwords <= 14'((udp_len_now - 16'd8 + 16'd3) >> 2);
            short_last <= (udp_len_now[1:0] == 2'd1) || (udp_len_now[1:0] == 2'd2);  // (len - 8) mod 4 in {1, 2}
          end
        end

        // ---- payload words
        if (reg_word) begin
          m_valid <= 1'b1;
          m_data <= word_full;
          m_sop <= sop_pend;
          sop_pend <= 1'b0;
        end
        if (fin_reg || fin_short || trunc) begin
          fin_formed <= 1'b1;
          fin_data <= fin_reg ? word_full : fin_short ? word_short : 32'h0;
          fin_err <= s_err || trunc;
          // sop if no word has been sent before (and none goes out this beat)
          fin_sop <= sop_pend && !reg_word;
          if (reg_word) sop_pend <= 1'b0;
          if (s_last && !reg_word) begin
            // The frame ends here and the output is free: send now.
            m_valid <= 1'b1;
            m_data <= fin_reg ? word_full : fin_short ? word_short : 32'h0;
            m_sop <= sop_pend;
            sop_pend <= 1'b0;
            m_last <= 1'b1;
            m_err <= s_err || trunc;
          end else begin
            fin_pend <= 1'b1;
            fin_ready <= s_last;
          end
        end else if (s_last && fin_pend) begin
          // Final word staged earlier (Ethernet padding followed it).
          fin_ready <= 1'b1;
          fin_err <= fin_err || s_err;
        end

        if (s_last) begin
          w <= '0;
          in_frame <= 1'b0;
          cnt_frames <= cnt_frames + 32'd1;
          if (acc) cnt_accepted <= cnt_accepted + 32'd1;
          if (s_err) cnt_errors <= cnt_errors + 32'd1;
        end else begin
          w <= w + 16'd1;
          in_frame <= 1'b1;
        end
      end
    end
  end

  assign idle = !in_frame && !fin_pend;

  // s_keep is implied by the UDP length; kept for interface completeness.
  wire unused_ok = &{1'b0, s_keep, len};

endmodule
