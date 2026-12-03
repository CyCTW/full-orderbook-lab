#pragma once
// HKEX OMD-C (Securities Market & Index Datafeed Products) wire layouts.
//
// Source: "HKEX Orion Market Data Platform - Securities Market & Index Datafeed
// Products, OMD-C Binary Interface Specifications" v1.47 (public, hkex.com.hk).
// Section numbers below refer to that document.
//
// All integers are little-endian (spec 3.1). Every message starts with
//   MsgSize (u16, includes these 4 bytes) | MsgType (u16)      (spec Table 1)
// Messages are packed back to back after a 16-byte packet header and never span
// packets (spec 3.2).
//
// Only the messages the Securities FullTick (SF) book needs are decoded into
// structs; everything else is passed through as raw bytes. Encoders exist for
// the synthetic capture generator and the tests and use the same offset
// constants as the decoders, so the two cannot drift apart.

#include <cstdint>
#include <cstring>
#include <string_view>

#include "obl/common.hpp"

namespace obl::omdc {

// ---------------------------------------------------------------- packet header (3.3)
// PktSize u16 @0 | MsgCount u8 @2 | Filler @3 | SeqNum u32 @4 | SendTime u64 @8
inline constexpr std::size_t kPacketHeaderSize = 16;
inline constexpr std::size_t kMaxPacketSize = 1500;  // including the multicast (IP/UDP) headers

struct PacketHeader {
  std::uint16_t pkt_size;
  std::uint8_t msg_count;  // 0 = heartbeat (3.4.1)
  std::uint32_t seq_num;   // sequence number of the first message; heartbeat: the previous message's
  std::uint64_t send_time; // ns since the UNIX epoch, millisecond precision
};

inline PacketHeader decode_packet_header(const std::uint8_t* p) {
  return {load_le<std::uint16_t>(p + 0), p[2], load_le<std::uint32_t>(p + 4), load_le<std::uint64_t>(p + 8)};
}

inline void encode_packet_header(std::uint8_t* p, const PacketHeader& h) {
  store_le<std::uint16_t>(p + 0, h.pkt_size);
  p[2] = h.msg_count;
  p[3] = 0;
  store_le<std::uint32_t>(p + 4, h.seq_num);
  store_le<std::uint64_t>(p + 8, h.send_time);
}

// ---------------------------------------------------------------- message types (Table 1)
inline constexpr std::size_t kMsgHeaderSize = 4;

enum MsgType : std::uint16_t {
  kMarketDefinition = 10,
  kSecurityDefinition = 11,
  kLiquidityProvider = 13,
  kCurrencyRate = 14,
  kTradingSessionStatus = 20,
  kSecurityStatus = 21,
  kNews = 22,
  kVcmTrigger = 23,
  kAddOrder = 30,
  kModifyOrder = 31,
  kDeleteOrder = 32,
  kAddOddLotOrder = 33,
  kDeleteOddLotOrder = 34,
  kNominalPrice = 40,
  kIndicativeEquilibriumPrice = 41,
  kReferencePrice = 43,
  kYield = 44,
  kTrade = 50,
  kTradeCancel = 51,
  kTradeTicker = 52,
  kAggregateOrderBookUpdate = 53,
  kBrokerQueue = 54,
  kOrderImbalance = 56,
  kStatistics = 60,
  kMarketTurnover = 61,
  kClosingPrice = 62,
  kIndexDefinition = 70,
  kIndexData = 71,
  kStockConnectDailyQuotaBalance = 80,
  kStockConnectMarketTurnover = 81,
  kSequenceReset = 100,
  kLogon = 101,
  kLogonResponse = 102,
  kDisasterRecoverySignal = 105,
  kRetransmissionRequest = 201,
  kRetransmissionResponse = 202,
  kRefreshComplete = 203,
};

inline constexpr std::string_view msg_type_name(std::uint16_t t) {
  switch (t) {
    case kMarketDefinition: return "MarketDefinition";
    case kSecurityDefinition: return "SecurityDefinition";
    case kLiquidityProvider: return "LiquidityProvider";
    case kCurrencyRate: return "CurrencyRate";
    case kTradingSessionStatus: return "TradingSessionStatus";
    case kSecurityStatus: return "SecurityStatus";
    case kNews: return "News";
    case kVcmTrigger: return "VCMTrigger";
    case kAddOrder: return "AddOrder";
    case kModifyOrder: return "ModifyOrder";
    case kDeleteOrder: return "DeleteOrder";
    case kAddOddLotOrder: return "AddOddLotOrder";
    case kDeleteOddLotOrder: return "DeleteOddLotOrder";
    case kNominalPrice: return "NominalPrice";
    case kIndicativeEquilibriumPrice: return "IndicativeEquilibriumPrice";
    case kReferencePrice: return "ReferencePrice";
    case kYield: return "Yield";
    case kTrade: return "Trade";
    case kTradeCancel: return "TradeCancel";
    case kTradeTicker: return "TradeTicker";
    case kAggregateOrderBookUpdate: return "AggregateOrderBookUpdate";
    case kBrokerQueue: return "BrokerQueue";
    case kOrderImbalance: return "OrderImbalance";
    case kStatistics: return "Statistics";
    case kMarketTurnover: return "MarketTurnover";
    case kClosingPrice: return "ClosingPrice";
    case kIndexDefinition: return "IndexDefinition";
    case kIndexData: return "IndexData";
    case kStockConnectDailyQuotaBalance: return "StockConnectDailyQuotaBalance";
    case kStockConnectMarketTurnover: return "StockConnectMarketTurnover";
    case kSequenceReset: return "SequenceReset";
    case kLogon: return "Logon";
    case kLogonResponse: return "LogonResponse";
    case kDisasterRecoverySignal: return "DisasterRecoverySignal";
    case kRetransmissionRequest: return "RetransmissionRequest";
    case kRetransmissionResponse: return "RetransmissionResponse";
    case kRefreshComplete: return "RefreshComplete";
    default: return "Unknown";
  }
}

// On-wire sizes of the decoded messages. A longer MsgSize is accepted
// (forward-compatible growth); a shorter one means malformed.
inline constexpr std::uint16_t kSequenceResetSize = 8;
inline constexpr std::uint16_t kDisasterRecoverySignalSize = 8;
inline constexpr std::uint16_t kRefreshCompleteSize = 8;
inline constexpr std::uint16_t kSecurityDefinitionSize = 544;  // + 8 per underlying
inline constexpr std::uint16_t kTradingSessionStatusSize = 32;
inline constexpr std::uint16_t kSecurityStatusSize = 12;
inline constexpr std::uint16_t kAddOrderSize = 32;
inline constexpr std::uint16_t kModifyOrderSize = 28;
inline constexpr std::uint16_t kDeleteOrderSize = 20;
inline constexpr std::uint16_t kAddOddLotOrderSize = 28;
inline constexpr std::uint16_t kDeleteOddLotOrderSize = 20;
inline constexpr std::uint16_t kTradeSize = 32;
inline constexpr std::uint16_t kTradeCancelSize = 12;
inline constexpr std::uint16_t kLogonSize = 16;
inline constexpr std::uint16_t kLogonResponseSize = 8;
inline constexpr std::uint16_t kRetransmissionRequestSize = 16;
inline constexpr std::uint16_t kRetransmissionResponseSize = 16;

inline constexpr std::uint16_t min_msg_size(std::uint16_t t) {
  switch (t) {
    case kSequenceReset: return kSequenceResetSize;
    case kDisasterRecoverySignal: return kDisasterRecoverySignalSize;
    case kRefreshComplete: return kRefreshCompleteSize;
    case kSecurityDefinition: return kSecurityDefinitionSize;
    case kTradingSessionStatus: return kTradingSessionStatusSize;
    case kSecurityStatus: return kSecurityStatusSize;
    case kAddOrder: return kAddOrderSize;
    case kModifyOrder: return kModifyOrderSize;
    case kDeleteOrder: return kDeleteOrderSize;
    case kAddOddLotOrder: return kAddOddLotOrderSize;
    case kDeleteOddLotOrder: return kDeleteOddLotOrderSize;
    case kTrade: return kTradeSize;
    case kTradeCancel: return kTradeCancelSize;
    case kLogon: return kLogonSize;
    case kLogonResponse: return kLogonResponseSize;
    case kRetransmissionRequest: return kRetransmissionRequestSize;
    case kRetransmissionResponse: return kRetransmissionResponseSize;
    default: return kMsgHeaderSize;
  }
}

inline void encode_msg_header(std::uint8_t* p, std::uint16_t size, std::uint16_t type) {
  store_le<std::uint16_t>(p + 0, size);
  store_le<std::uint16_t>(p + 2, type);
}

// Side u16: 0 Bid, 1 Offer. Any other value is reported via `side_raw`.
inline constexpr bool valid_side(std::uint16_t raw) { return raw <= 1; }
inline constexpr Side decode_side(std::uint16_t raw) { return raw == 1 ? Side::Sell : Side::Buy; }
inline constexpr std::uint16_t encode_side(Side s) { return s == Side::Sell ? 1 : 0; }

// Prices are Int32 with 3 implied decimals (HK$12.340 = 12340).
inline constexpr std::int32_t kPriceScale = 1000;

// Fixed-width space-padded ASCII field -> view without trailing spaces/NULs.
inline std::string_view trimmed(const char* s, std::size_t n) {
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\0')) --n;
  return {s, n};
}

inline void put_string(std::uint8_t* p, std::size_t n, std::string_view s, char pad = ' ') {
  std::memset(p, pad, n);
  std::memcpy(p, s.data(), s.size() < n ? s.size() : n);
}

// ---------------------------------------------------------------- 100: Sequence Reset (3.4.2)
// NewSeqNo u32 @4 (always 1)
struct SequenceReset {
  std::uint32_t new_seq_no;
};

inline SequenceReset decode_sequence_reset(const std::uint8_t* p) { return {load_le<std::uint32_t>(p + 4)}; }

inline std::size_t encode(std::uint8_t* p, const SequenceReset& m) {
  encode_msg_header(p, kSequenceResetSize, kSequenceReset);
  store_le<std::uint32_t>(p + 4, m.new_seq_no);
  return kSequenceResetSize;
}

// ---------------------------------------------------------------- 105: Disaster Recovery Signal (3.4.3)
// DRStatus u32 @4: 1 = DR in progress (clear everything), 2 = DR completed (rebuild from refresh)
struct DisasterRecoverySignal {
  std::uint32_t dr_status;
};

inline DisasterRecoverySignal decode_disaster_recovery_signal(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4)};
}

inline std::size_t encode(std::uint8_t* p, const DisasterRecoverySignal& m) {
  encode_msg_header(p, kDisasterRecoverySignalSize, kDisasterRecoverySignal);
  store_le<std::uint32_t>(p + 4, m.dr_status);
  return kDisasterRecoverySignalSize;
}

// ---------------------------------------------------------------- 203: Refresh Complete (3.6.1)
// LastSeqNum u32 @4: real-time sequence number the snapshot is synchronised with
struct RefreshComplete {
  std::uint32_t last_seq_num;
};

inline RefreshComplete decode_refresh_complete(const std::uint8_t* p) { return {load_le<std::uint32_t>(p + 4)}; }

inline std::size_t encode(std::uint8_t* p, const RefreshComplete& m) {
  encode_msg_header(p, kRefreshCompleteSize, kRefreshComplete);
  store_le<std::uint32_t>(p + 4, m.last_seq_num);
  return kRefreshCompleteSize;
}

// ---------------------------------------------------------------- 11: Security Definition (3.7.2)
// Only the fields relevant to book building are decoded.
//   SecurityCode u32 @4 | MarketCode char[4] @8 | ISINCode char[12] @12 | InstrumentType char[4] @24
//   ProductType u8 @28 | SpreadTableCode char[2] @30 | SecurityShortName char[40] @32
//   CurrencyCode char[3] @72 | LotSize u32 @195 | PreviousClosingPrice i32 @203
//   VCMFlag @207 | ShortSellFlag @208 | CASFlag @209 | POSFlag @323
//   POSUpperLimit i32 @324 | POSLowerLimit i32 @328 | NoUnderlyingSecurities u16 @542
struct SecurityDefinition {
  std::uint32_t security_code;
  char market_code[4];
  char isin[12];
  char instrument_type[4];
  std::uint8_t product_type;
  char spread_table_code[2];  // "01" Part A, "03" Part B, "04" Inline Warrant, "05" Part D, "06" Part E
  char short_name[40];
  char currency[3];
  std::uint32_t lot_size;
  std::int32_t previous_closing_price;
  char vcm_flag, short_sell_flag, cas_flag, pos_flag;
  std::int32_t pos_upper_limit, pos_lower_limit;
  std::uint16_t num_underlyings;

  // Numeric spread table code (1, 3, 4, 5, 6), 0 if not two digits.
  int spread_table() const {
    const char a = spread_table_code[0], b = spread_table_code[1];
    if (a < '0' || a > '9' || b < '0' || b > '9') return 0;
    return (a - '0') * 10 + (b - '0');
  }
  std::string_view name() const { return trimmed(short_name, sizeof(short_name)); }
  std::string_view market() const { return trimmed(market_code, sizeof(market_code)); }
};

inline SecurityDefinition decode_security_definition(const std::uint8_t* p) {
  SecurityDefinition m{};
  m.security_code = load_le<std::uint32_t>(p + 4);
  std::memcpy(m.market_code, p + 8, 4);
  std::memcpy(m.isin, p + 12, 12);
  std::memcpy(m.instrument_type, p + 24, 4);
  m.product_type = p[28];
  std::memcpy(m.spread_table_code, p + 30, 2);
  std::memcpy(m.short_name, p + 32, 40);
  std::memcpy(m.currency, p + 72, 3);
  m.lot_size = load_le<std::uint32_t>(p + 195);
  m.previous_closing_price = load_le<std::int32_t>(p + 203);
  m.vcm_flag = static_cast<char>(p[207]);
  m.short_sell_flag = static_cast<char>(p[208]);
  m.cas_flag = static_cast<char>(p[209]);
  m.pos_flag = static_cast<char>(p[323]);
  m.pos_upper_limit = load_le<std::int32_t>(p + 324);
  m.pos_lower_limit = load_le<std::int32_t>(p + 328);
  m.num_underlyings = load_le<std::uint16_t>(p + 542);
  return m;
}

// Encodes the decoded fields; the rest is space/zero filled. No underlyings.
inline std::size_t encode(std::uint8_t* p, const SecurityDefinition& m) {
  std::memset(p, 0, kSecurityDefinitionSize);
  encode_msg_header(p, kSecurityDefinitionSize, kSecurityDefinition);
  store_le<std::uint32_t>(p + 4, m.security_code);
  std::memcpy(p + 8, m.market_code, 4);
  std::memcpy(p + 12, m.isin, 12);
  std::memcpy(p + 24, m.instrument_type, 4);
  p[28] = m.product_type;
  std::memcpy(p + 30, m.spread_table_code, 2);
  std::memcpy(p + 32, m.short_name, 40);
  std::memcpy(p + 72, m.currency, 3);
  store_le<std::uint32_t>(p + 195, m.lot_size);
  store_le<std::int32_t>(p + 203, m.previous_closing_price);
  p[207] = static_cast<std::uint8_t>(m.vcm_flag);
  p[208] = static_cast<std::uint8_t>(m.short_sell_flag);
  p[209] = static_cast<std::uint8_t>(m.cas_flag);
  p[323] = static_cast<std::uint8_t>(m.pos_flag);
  store_le<std::int32_t>(p + 324, m.pos_upper_limit);
  store_le<std::int32_t>(p + 328, m.pos_lower_limit);
  store_le<std::uint16_t>(p + 542, 0);
  return kSecurityDefinitionSize;
}

// ---------------------------------------------------------------- 20: Trading Session Status (3.8.1)
// MarketCode char[4] @4 | TradingSessionSubID u8 @9 | TradingSesStatus u8 @10 | TradingSesControlFlag @11
// StartDateTime u64 @16 | EndDateTime u64 @24
struct TradingSessionStatus {
  char market_code[4];
  std::uint8_t session_sub_id;  // e.g. 1 POS order input, 3 continuous trading, 5 CAS order input
  std::uint8_t session_status;  // 0 unknown, 10 halted, 20 pre-open, 30 open, 40 pre-close, 50 closed, 100 day closed
  char control_flag;
  std::uint64_t start_time, end_time;

  std::string_view market() const { return trimmed(market_code, sizeof(market_code)); }
};

inline TradingSessionStatus decode_trading_session_status(const std::uint8_t* p) {
  TradingSessionStatus m{};
  std::memcpy(m.market_code, p + 4, 4);
  m.session_sub_id = p[9];
  m.session_status = p[10];
  m.control_flag = static_cast<char>(p[11]);
  m.start_time = load_le<std::uint64_t>(p + 16);
  m.end_time = load_le<std::uint64_t>(p + 24);
  return m;
}

inline std::size_t encode(std::uint8_t* p, const TradingSessionStatus& m) {
  std::memset(p, 0, kTradingSessionStatusSize);
  encode_msg_header(p, kTradingSessionStatusSize, kTradingSessionStatus);
  std::memcpy(p + 4, m.market_code, 4);
  p[9] = m.session_sub_id;
  p[10] = m.session_status;
  p[11] = static_cast<std::uint8_t>(m.control_flag);
  store_le<std::uint64_t>(p + 16, m.start_time);
  store_le<std::uint64_t>(p + 24, m.end_time);
  return kTradingSessionStatusSize;
}

// ---------------------------------------------------------------- 21: Security Status (3.8.2)
// SecurityCode u32 @4 | SuspensionIndicator u8 @8 (2 halted/suspended, 3 resume)
struct SecurityStatus {
  std::uint32_t security_code;
  std::uint8_t suspension_indicator;
};

inline SecurityStatus decode_security_status(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4), p[8]};
}

inline std::size_t encode(std::uint8_t* p, const SecurityStatus& m) {
  std::memset(p, 0, kSecurityStatusSize);
  encode_msg_header(p, kSecurityStatusSize, kSecurityStatus);
  store_le<std::uint32_t>(p + 4, m.security_code);
  p[8] = m.suspension_indicator;
  return kSecurityStatusSize;
}

// ---------------------------------------------------------------- 30: Add Order (3.9.1)
// SecurityCode u32 @4 | OrderId u64 @8 | Price i32 @16 | Quantity u32 @20 | Side u16 @24
// OrderType char @26 ('1' market, '2' limit) | Filler @27 | OrderBookPosition i32 @28
// OrderId is unique per security only. OrderBookPosition is always 0 for securities.
struct AddOrder {
  std::uint32_t security_code;
  OrderId order_id;
  std::int32_t price;
  std::uint32_t quantity;
  std::uint16_t side_raw;
  char order_type;
  std::int32_t order_book_position;

  Side side() const { return decode_side(side_raw); }
};

inline AddOrder decode_add_order(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4),  load_le<std::uint64_t>(p + 8),  load_le<std::int32_t>(p + 16),
          load_le<std::uint32_t>(p + 20), load_le<std::uint16_t>(p + 24), static_cast<char>(p[26]),
          load_le<std::int32_t>(p + 28)};
}

inline std::size_t encode(std::uint8_t* p, const AddOrder& m) {
  encode_msg_header(p, kAddOrderSize, kAddOrder);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint64_t>(p + 8, m.order_id);
  store_le<std::int32_t>(p + 16, m.price);
  store_le<std::uint32_t>(p + 20, m.quantity);
  store_le<std::uint16_t>(p + 24, m.side_raw);
  p[26] = static_cast<std::uint8_t>(m.order_type);
  p[27] = 0;
  store_le<std::int32_t>(p + 28, m.order_book_position);
  return kAddOrderSize;
}

// ---------------------------------------------------------------- 31: Modify Order (3.9.2)
// SecurityCode u32 @4 | OrderId u64 @8 | Quantity u32 @16 | Side u16 @20 | Filler @22 | OrderBookPosition i32 @24
// Only the quantity can be modified; the new quantity is absolute (not a delta).
struct ModifyOrder {
  std::uint32_t security_code;
  OrderId order_id;
  std::uint32_t quantity;
  std::uint16_t side_raw;
  std::int32_t order_book_position;

  Side side() const { return decode_side(side_raw); }
};

inline ModifyOrder decode_modify_order(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4), load_le<std::uint64_t>(p + 8), load_le<std::uint32_t>(p + 16),
          load_le<std::uint16_t>(p + 20), load_le<std::int32_t>(p + 24)};
}

inline std::size_t encode(std::uint8_t* p, const ModifyOrder& m) {
  encode_msg_header(p, kModifyOrderSize, kModifyOrder);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint64_t>(p + 8, m.order_id);
  store_le<std::uint32_t>(p + 16, m.quantity);
  store_le<std::uint16_t>(p + 20, m.side_raw);
  store_le<std::uint16_t>(p + 22, 0);
  store_le<std::int32_t>(p + 24, m.order_book_position);
  return kModifyOrderSize;
}

// ---------------------------------------------------------------- 32: Delete Order (3.9.3)
// SecurityCode u32 @4 | OrderId u64 @8 | Side u16 @16 | Filler @18
struct DeleteOrder {
  std::uint32_t security_code;
  OrderId order_id;
  std::uint16_t side_raw;

  Side side() const { return decode_side(side_raw); }
};

inline DeleteOrder decode_delete_order(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4), load_le<std::uint64_t>(p + 8), load_le<std::uint16_t>(p + 16)};
}

inline std::size_t encode(std::uint8_t* p, const DeleteOrder& m) {
  encode_msg_header(p, kDeleteOrderSize, kDeleteOrder);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint64_t>(p + 8, m.order_id);
  store_le<std::uint16_t>(p + 16, m.side_raw);
  store_le<std::uint16_t>(p + 18, 0);
  return kDeleteOrderSize;
}

// ---------------------------------------------------------------- 33: Add Odd Lot Order (3.9.4)
// SecurityCode u32 @4 | OrderId u64 @8 | Price i32 @16 | Quantity u32 @20 | BrokerID u16 @24 | Side u16 @26
struct AddOddLotOrder {
  std::uint32_t security_code;
  OrderId order_id;
  std::int32_t price;
  std::uint32_t quantity;
  std::uint16_t broker_id;
  std::uint16_t side_raw;

  Side side() const { return decode_side(side_raw); }
};

inline AddOddLotOrder decode_add_odd_lot_order(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4),  load_le<std::uint64_t>(p + 8),  load_le<std::int32_t>(p + 16),
          load_le<std::uint32_t>(p + 20), load_le<std::uint16_t>(p + 24), load_le<std::uint16_t>(p + 26)};
}

inline std::size_t encode(std::uint8_t* p, const AddOddLotOrder& m) {
  encode_msg_header(p, kAddOddLotOrderSize, kAddOddLotOrder);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint64_t>(p + 8, m.order_id);
  store_le<std::int32_t>(p + 16, m.price);
  store_le<std::uint32_t>(p + 20, m.quantity);
  store_le<std::uint16_t>(p + 24, m.broker_id);
  store_le<std::uint16_t>(p + 26, m.side_raw);
  return kAddOddLotOrderSize;
}

// ---------------------------------------------------------------- 34: Delete Odd Lot Order (3.9.5)
// SecurityCode u32 @4 | OrderId u64 @8 | BrokerID u16 @16 | Side u16 @18
struct DeleteOddLotOrder {
  std::uint32_t security_code;
  OrderId order_id;
  std::uint16_t broker_id;
  std::uint16_t side_raw;

  Side side() const { return decode_side(side_raw); }
};

inline DeleteOddLotOrder decode_delete_odd_lot_order(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4), load_le<std::uint64_t>(p + 8), load_le<std::uint16_t>(p + 16),
          load_le<std::uint16_t>(p + 18)};
}

inline std::size_t encode(std::uint8_t* p, const DeleteOddLotOrder& m) {
  encode_msg_header(p, kDeleteOddLotOrderSize, kDeleteOddLotOrder);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint64_t>(p + 8, m.order_id);
  store_le<std::uint16_t>(p + 16, m.broker_id);
  store_le<std::uint16_t>(p + 18, m.side_raw);
  return kDeleteOddLotOrderSize;
}

// ---------------------------------------------------------------- 50: Trade (3.10.1)
// SecurityCode u32 @4 | TradeID u32 @8 | Price i32 @12 | Quantity u32 @16 | TrdType i16 @20 | Filler @22
// TradeTime u64 @24. No OrderId: book changes caused by the trade arrive as Modify/Delete Order.
struct Trade {
  std::uint32_t security_code;
  std::uint32_t trade_id;
  std::int32_t price;
  std::uint32_t quantity;
  std::int16_t trd_type;  // 0 automatch normal, 100 internalised, 102 odd lot, 103 auction, ...
  std::uint64_t trade_time;
};

inline Trade decode_trade(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4),  load_le<std::uint32_t>(p + 8), load_le<std::int32_t>(p + 12),
          load_le<std::uint32_t>(p + 16), load_le<std::int16_t>(p + 20), load_le<std::uint64_t>(p + 24)};
}

inline std::size_t encode(std::uint8_t* p, const Trade& m) {
  encode_msg_header(p, kTradeSize, kTrade);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint32_t>(p + 8, m.trade_id);
  store_le<std::int32_t>(p + 12, m.price);
  store_le<std::uint32_t>(p + 16, m.quantity);
  store_le<std::int16_t>(p + 20, m.trd_type);
  store_le<std::uint16_t>(p + 22, 0);
  store_le<std::uint64_t>(p + 24, m.trade_time);
  return kTradeSize;
}

// ---------------------------------------------------------------- 51: Trade Cancel (3.10.2)
// SecurityCode u32 @4 | TradeID u32 @8
struct TradeCancel {
  std::uint32_t security_code;
  std::uint32_t trade_id;
};

inline TradeCancel decode_trade_cancel(const std::uint8_t* p) {
  return {load_le<std::uint32_t>(p + 4), load_le<std::uint32_t>(p + 8)};
}

inline std::size_t encode(std::uint8_t* p, const TradeCancel& m) {
  encode_msg_header(p, kTradeCancelSize, kTradeCancel);
  store_le<std::uint32_t>(p + 4, m.security_code);
  store_le<std::uint32_t>(p + 8, m.trade_id);
  return kTradeCancelSize;
}

// ---------------------------------------------------------------- Retransmission (TCP, 3.5)
// Sent with a 16-byte packet header (PktSize 32, MsgCount 1, SeqNum 0, SendTime 0).
struct Logon {
  char username[12];  // padded with binary NULs
};

inline std::size_t encode(std::uint8_t* p, const Logon& m) {
  encode_msg_header(p, kLogonSize, kLogon);
  std::memcpy(p + 4, m.username, 12);
  return kLogonSize;
}

struct LogonResponse {
  std::uint8_t session_status;  // 0 active, 5 invalid username or IP, 100 already connected
};

inline LogonResponse decode_logon_response(const std::uint8_t* p) { return {p[4]}; }

struct RetransmissionRequest {
  std::uint16_t channel_id;
  std::uint32_t begin_seq_num;
  std::uint32_t end_seq_num;  // inclusive
};

inline std::size_t encode(std::uint8_t* p, const RetransmissionRequest& m) {
  encode_msg_header(p, kRetransmissionRequestSize, kRetransmissionRequest);
  store_le<std::uint16_t>(p + 4, m.channel_id);
  store_le<std::uint16_t>(p + 6, 0);
  store_le<std::uint32_t>(p + 8, m.begin_seq_num);
  store_le<std::uint32_t>(p + 12, m.end_seq_num);
  return kRetransmissionRequestSize;
}

struct RetransmissionResponse {
  std::uint16_t channel_id;
  std::uint8_t retrans_status;  // 0 accepted, 1 unknown channel, 2 not available, 100 range too big, 101 daily limit
  std::uint32_t begin_seq_num;
  std::uint32_t end_seq_num;
};

inline RetransmissionResponse decode_retransmission_response(const std::uint8_t* p) {
  return {load_le<std::uint16_t>(p + 4), p[6], load_le<std::uint32_t>(p + 8), load_le<std::uint32_t>(p + 12)};
}

// Retransmission service limits (4.3).
inline constexpr std::uint32_t kRetransWindowMessages = 50'000;  // last N messages kept per channel
inline constexpr std::uint32_t kRetransMaxRange = 10'000;        // per request
inline constexpr std::uint32_t kRetransMaxRequestsPerDay = 1'000;  // across all channels

}  // namespace obl::omdc
