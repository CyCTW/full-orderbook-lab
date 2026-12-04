#pragma once
// omdc::Arbiter visitor -> hwmodel::Event, the fields hw/rtl/omdc_decode.sv
// emits for the messages the book engine uses (order messages, Sequence
// Reset, DR Signal, gaps). Other messages are not forwarded.

#include "obl/hwmodel/book_engine.hpp"
#include "obl/omdc/decoder.hpp"

namespace obl::hwmodel {

template <class Sink>  // Sink: void(const Event&)
class OmdcEventSink : public omdc::NullVisitor {
 public:
  explicit OmdcEventSink(Sink sink) : sink_(std::move(sink)) {}

  void on_add(const omdc::MsgContext& c, const omdc::AddOrder& m) {
    emit(c, Op::Add, m.security_code, m.order_id, m.price, m.quantity, m.side_raw);
  }
  void on_modify(const omdc::MsgContext& c, const omdc::ModifyOrder& m) {
    emit(c, Op::Modify, m.security_code, m.order_id, 0, m.quantity, m.side_raw);
  }
  void on_delete(const omdc::MsgContext& c, const omdc::DeleteOrder& m) {
    emit(c, Op::Delete, m.security_code, m.order_id, 0, 0, m.side_raw);
  }
  void on_add_odd_lot(const omdc::MsgContext& c, const omdc::AddOddLotOrder& m) {
    emit(c, Op::AddOdd, m.security_code, m.order_id, m.price, m.quantity, m.side_raw);
  }
  void on_delete_odd_lot(const omdc::MsgContext& c, const omdc::DeleteOddLotOrder& m) {
    emit(c, Op::DeleteOdd, m.security_code, m.order_id, 0, 0, m.side_raw);
  }
  void on_sequence_reset(const omdc::MsgContext& c, const omdc::SequenceReset& m) {
    Event e = base(c, Op::SeqReset);
    e.aux = m.new_seq_no;
    sink_(e);
  }
  void on_disaster_recovery(const omdc::MsgContext& c, const omdc::DisasterRecoverySignal& m) {
    Event e = base(c, Op::Dr);
    e.aux = m.dr_status;
    sink_(e);
  }
  void on_refresh_complete(const omdc::MsgContext& c, const omdc::RefreshComplete& m) {
    Event e = base(c, Op::RefreshEnd);
    e.aux = m.last_seq_num;
    sink_(e);
  }
  void on_gap(std::uint32_t channel, std::uint32_t first, std::uint32_t last, omdc::GapCause cause) {
    Event e;
    e.op = Op::Gap;
    e.ch = channel;
    e.seq = first;
    e.sec = last;
    e.aux = static_cast<std::uint32_t>(cause);
    sink_(e);
  }

 private:
  static Event base(const omdc::MsgContext& c, Op op) {
    Event e;
    e.op = op;
    e.ch = c.channel;
    e.seq = c.seq;
    e.ts = c.rx_ns;
    return e;
  }
  void emit(const omdc::MsgContext& c, Op op, std::uint32_t sec, std::uint64_t id, std::int32_t price,
            std::uint32_t qty, std::uint16_t side) {
    Event e = base(c, op);
    e.sec = sec;
    e.id = id;
    e.price = price;
    e.qty = qty;
    e.side = side;
    sink_(e);
  }

  Sink sink_;
};

}  // namespace obl::hwmodel
