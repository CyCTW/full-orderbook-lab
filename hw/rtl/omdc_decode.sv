// OMD-C message decoder: splitter records -> normalized events.
//
// Event fields by opcode (all others zero):
//   ADD         sec, id = OrderId, price, qty, side, aux = OrderType, aux64 = OrderBookPosition
//   MODIFY      sec, id, qty, side, aux64 = OrderBookPosition
//   DELETE      sec, id, side
//   ADD_ODD     sec, id, price, qty, side, aux = BrokerID
//   DELETE_ODD  sec, id, side, aux = BrokerID
//   TRADE       sec, id = TradeID, price, qty, aux = TrdType (raw 16 bits), aux64 = TradeTime
//   TRADE_CXL   sec, id = TradeID
//   SEQ_RESET   aux = NewSeqNo;  DR: aux = DRStatus;  REFRESH_END: aux = LastSeqNum
//   OTHER       type and size only
//   GAP         seq = first, sec = last lost sequence number, aux = cause
//   MALFORMED   seq = first, sec = last sequence number not delivered
// Every message event carries channel, line, seq, type, size and the packet's
// rx timestamp. A message shorter than the spec size of its type is counted
// and not emitted (omdc::dispatch_messages).

module omdc_decode
  import omdc_pkg::*;
#(
  parameter int CH_W = 4
) (
  input  logic              clk,
  input  logic              rst,
  input  logic [1:0]        i_kind,
  input  logic [CH_W-1:0]   i_ch,
  input  logic              i_line,
  input  logic [63:0]       i_ts,
  input  logic [31:0]       i_seq,
  input  logic [31:0]       i_last,
  input  logic [1:0]        i_cause,
  input  logic [15:0]       i_size,
  input  logic [255:0]      i_buf,
  output logic              ev_valid,
  output logic [3:0]        ev_op,
  output logic [CH_W-1:0]   ev_ch,
  output logic              ev_line,
  output logic [31:0]       ev_seq,
  output logic [15:0]       ev_type,
  output logic [15:0]       ev_size,
  output logic [31:0]       ev_sec,
  output logic [63:0]       ev_id,
  output logic [31:0]       ev_price,
  output logic [31:0]       ev_qty,
  output logic [15:0]       ev_side,
  output logic [31:0]       ev_aux,
  output logic [63:0]       ev_aux64,
  output logic [63:0]       ev_ts,
  output logic [31:0]       cnt_messages,
  output logic [31:0]       cnt_short,
  output logic [31:0]       cnt_bad_side,
  output logic [31:0]       cnt_malformed_stream
);
  localparam logic [1:0] K_MSG = 2'd1, K_GAP = 2'd2, K_MALF = 2'd3;

  wire [15:0] typ   = le16(i_buf, 2);
  wire [4:0]  so    = side_offset(typ);
  wire [15:0] sidev = so == 5'd0 ? 16'd0 : i_buf[so*8 +: 16];

  always_ff @(posedge clk) begin
    if (rst) begin
      ev_valid <= 1'b0;
      cnt_messages <= '0;
      cnt_short <= '0;
      cnt_bad_side <= '0;
      cnt_malformed_stream <= '0;
    end else begin
      ev_valid <= 1'b0;
      ev_op <= OP_NONE;
      ev_ch <= i_ch;
      ev_line <= 1'b0;
      ev_seq <= i_seq;
      ev_type <= '0;
      ev_size <= '0;
      ev_sec <= '0;
      ev_id <= '0;
      ev_price <= '0;
      ev_qty <= '0;
      ev_side <= '0;
      ev_aux <= '0;
      ev_aux64 <= '0;
      ev_ts <= '0;
      case (i_kind)
        K_MSG: begin
          cnt_messages <= cnt_messages + 32'd1;
          if (i_size < min_msg_size(typ)) begin
            cnt_short <= cnt_short + 32'd1;
          end else begin
            if (so != 5'd0 && sidev > 16'd1) cnt_bad_side <= cnt_bad_side + 32'd1;
            ev_valid <= 1'b1;
            ev_line <= i_line;
            ev_ts <= i_ts;
            ev_type <= typ;
            ev_size <= i_size;
            case (typ)
              T_ADD: begin
                ev_op <= OP_ADD;
                ev_sec <= le32(i_buf, 4);
                ev_id <= le64(i_buf, 8);
                ev_price <= le32(i_buf, 16);
                ev_qty <= le32(i_buf, 20);
                ev_side <= le16(i_buf, 24);
                ev_aux <= {24'd0, i_buf[26*8 +: 8]};
                ev_aux64 <= {32'd0, le32(i_buf, 28)};
              end
              T_MODIFY: begin
                ev_op <= OP_MODIFY;
                ev_sec <= le32(i_buf, 4);
                ev_id <= le64(i_buf, 8);
                ev_qty <= le32(i_buf, 16);
                ev_side <= le16(i_buf, 20);
                ev_aux64 <= {32'd0, le32(i_buf, 24)};
              end
              T_DELETE: begin
                ev_op <= OP_DELETE;
                ev_sec <= le32(i_buf, 4);
                ev_id <= le64(i_buf, 8);
                ev_side <= le16(i_buf, 16);
              end
              T_ADD_ODD: begin
                ev_op <= OP_ADD_ODD;
                ev_sec <= le32(i_buf, 4);
                ev_id <= le64(i_buf, 8);
                ev_price <= le32(i_buf, 16);
                ev_qty <= le32(i_buf, 20);
                ev_aux <= {16'd0, le16(i_buf, 24)};
                ev_side <= le16(i_buf, 26);
              end
              T_DELETE_ODD: begin
                ev_op <= OP_DELETE_ODD;
                ev_sec <= le32(i_buf, 4);
                ev_id <= le64(i_buf, 8);
                ev_aux <= {16'd0, le16(i_buf, 16)};
                ev_side <= le16(i_buf, 18);
              end
              T_TRADE: begin
                ev_op <= OP_TRADE;
                ev_sec <= le32(i_buf, 4);
                ev_id <= {32'd0, le32(i_buf, 8)};
                ev_price <= le32(i_buf, 12);
                ev_qty <= le32(i_buf, 16);
                ev_aux <= {16'd0, le16(i_buf, 20)};
                ev_aux64 <= le64(i_buf, 24);
              end
              T_TRADE_CXL: begin
                ev_op <= OP_TRADE_CXL;
                ev_sec <= le32(i_buf, 4);
                ev_id <= {32'd0, le32(i_buf, 8)};
              end
              T_SEQ_RESET: begin
                ev_op <= OP_SEQ_RESET;
                ev_aux <= le32(i_buf, 4);
              end
              T_DR: begin
                ev_op <= OP_DR;
                ev_aux <= le32(i_buf, 4);
              end
              T_REFRESH_END: begin
                ev_op <= OP_REFRESH_END;
                ev_aux <= le32(i_buf, 4);
              end
              default: ev_op <= OP_OTHER;
            endcase
          end
        end
        K_GAP: begin
          ev_valid <= 1'b1;
          ev_op <= OP_GAP;
          ev_sec <= i_last;
          ev_aux <= {30'd0, i_cause};
        end
        K_MALF: begin
          cnt_malformed_stream <= cnt_malformed_stream + 32'd1;
          ev_valid <= 1'b1;
          ev_op <= OP_MALFORMED;
          ev_line <= i_line;
          ev_ts <= i_ts;
          ev_sec <= i_last;
        end
        default: ;
      endcase
    end
  end

endmodule
