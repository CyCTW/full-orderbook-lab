// HKEX OMD-C Securities FullTick front end: shared types and constants.
//
// Reference model: include/obl/omdc/ (messages.hpp, decoder.hpp). Every
// behaviour here mirrors omdc::Arbiter + dispatch_messages; the testbench
// (hw/tb/tb_omdc_frontend.cpp) compares the two event by event.

package omdc_pkg;

  // Normalized event opcodes (one event per dispatched message, gap or error).
  localparam logic [3:0] OP_NONE        = 4'd0;
  localparam logic [3:0] OP_ADD         = 4'd1;   // 30 Add Order
  localparam logic [3:0] OP_MODIFY      = 4'd2;   // 31 Modify Order
  localparam logic [3:0] OP_DELETE      = 4'd3;   // 32 Delete Order
  localparam logic [3:0] OP_ADD_ODD     = 4'd4;   // 33 Add Odd Lot Order
  localparam logic [3:0] OP_DELETE_ODD  = 4'd5;   // 34 Delete Odd Lot Order
  localparam logic [3:0] OP_TRADE       = 4'd6;   // 50 Trade
  localparam logic [3:0] OP_TRADE_CXL   = 4'd7;   // 51 Trade Cancel
  localparam logic [3:0] OP_SEQ_RESET   = 4'd8;   // 100 Sequence Reset
  localparam logic [3:0] OP_DR          = 4'd9;   // 105 Disaster Recovery Signal
  localparam logic [3:0] OP_REFRESH_END = 4'd10;  // 203 Refresh Complete
  localparam logic [3:0] OP_OTHER       = 4'd11;  // any other message: type + size only
  localparam logic [3:0] OP_GAP         = 4'd12;  // messages [seq, last] lost
  localparam logic [3:0] OP_MALFORMED   = 4'd13;  // packet structure broken mid-stream: [seq, last] not delivered
  localparam logic [3:0] OP_RECOVERY    = 4'd14;  // book engine only (omdc_recovery -> book_engine); aux:
  localparam logic [31:0] REC_BEGIN = 32'd1;      //   books of the channel stale, then quiet (unpublished)
  localparam logic [31:0] REC_CLEAR = 32'd2;      //   books of the channel cleared
  localparam logic [31:0] REC_LIVE  = 32'd3;      //   not quiet; every book of the channel published

  // Gap causes, same order as omdc::GapCause.
  localparam logic [1:0] GAP_HOLD_TIMEOUT = 2'd0;
  localparam logic [1:0] GAP_HEARTBEAT    = 2'd1;
  localparam logic [1:0] GAP_OVERFLOW     = 2'd2;
  localparam logic [1:0] GAP_END          = 2'd3;

  // Message types.
  localparam logic [15:0] T_SEC_DEF       = 16'd11;
  localparam logic [15:0] T_SESSION       = 16'd20;
  localparam logic [15:0] T_SEC_STATUS    = 16'd21;
  localparam logic [15:0] T_ADD           = 16'd30;
  localparam logic [15:0] T_MODIFY        = 16'd31;
  localparam logic [15:0] T_DELETE        = 16'd32;
  localparam logic [15:0] T_ADD_ODD       = 16'd33;
  localparam logic [15:0] T_DELETE_ODD    = 16'd34;
  localparam logic [15:0] T_TRADE         = 16'd50;
  localparam logic [15:0] T_TRADE_CXL     = 16'd51;
  localparam logic [15:0] T_SEQ_RESET     = 16'd100;
  localparam logic [15:0] T_LOGON         = 16'd101;
  localparam logic [15:0] T_LOGON_RESP    = 16'd102;
  localparam logic [15:0] T_DR            = 16'd105;
  localparam logic [15:0] T_RETX_REQ      = 16'd201;
  localparam logic [15:0] T_RETX_RESP     = 16'd202;
  localparam logic [15:0] T_REFRESH_END   = 16'd203;

  // Spec size of each type (omdc::min_msg_size): shorter messages are counted, not dispatched.
  function automatic logic [15:0] min_msg_size(input logic [15:0] t);
    case (t)
      T_SEQ_RESET, T_DR, T_REFRESH_END, T_LOGON_RESP: return 16'd8;
      T_SEC_DEF:                                      return 16'd544;
      T_SESSION, T_ADD, T_TRADE:                      return 16'd32;
      T_SEC_STATUS, T_TRADE_CXL:                      return 16'd12;
      T_MODIFY, T_ADD_ODD:                            return 16'd28;
      T_DELETE, T_DELETE_ODD:                         return 16'd20;
      T_LOGON, T_RETX_REQ, T_RETX_RESP:               return 16'd16;
      default:                                        return 16'd4;
    endcase
  endfunction

  // Byte offset of the Side field (0 = none), as omdc::side_offset.
  function automatic logic [4:0] side_offset(input logic [15:0] t);
    case (t)
      T_ADD:        return 5'd24;
      T_MODIFY:     return 5'd20;
      T_DELETE:     return 5'd16;
      T_ADD_ODD:    return 5'd26;
      T_DELETE_ODD: return 5'd18;
      default:      return 5'd0;
    endcase
  endfunction

  // Little-endian field extraction from the first 32 bytes of a message.
  function automatic logic [15:0] le16(input logic [255:0] b, input int off);
    return b[off*8 +: 16];
  endfunction
  function automatic logic [31:0] le32(input logic [255:0] b, input int off);
    return b[off*8 +: 32];
  endfunction
  function automatic logic [63:0] le64(input logic [255:0] b, input int off);
    return b[off*8 +: 64];
  endfunction

endpackage
