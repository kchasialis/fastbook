#pragma once

#include "buf_reader.hpp"
#include "parser.hpp"
#include "types.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <limits>
#include <span>
#include <string_view>

class ITCHParser {
  static_assert(std::numeric_limits<uint16_t>::max() < MAX_INSTRUMENTS,
                "every 2-byte stock locate must be a valid instrument index");

private:
  struct AddOrder {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
    char side;
    uint32_t shares;
    char stock[8];
    uint32_t price;
  };

  struct AddOrderMPID {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
    char side;
    uint32_t shares;
    char stock[8];
    uint32_t price;
    char attribution[4];
  };

  struct OrderExecuted {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
    uint32_t executed_shares;
    uint64_t match_number;
  };

  struct OrderExecutedWithPrice {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
    uint32_t executed_shares;
    uint64_t match_number;
    char printable;
    uint32_t execution_price;
  };

  struct OrderCancel {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
    uint32_t cancelled_shares;
  };

  struct OrderDelete {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref_num;
  };

  struct OrderReplace {
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t orig_order_ref_num;
    uint64_t new_order_ref_num;
    uint32_t shares;
    uint32_t price;
  };

  struct StockDirectory {
    uint16_t stock_locate;
    uint16_t tracking;
    uint64_t timestamp;
    char stock[8];
    char market_category;
    char financial_status;
    uint32_t lot_size;
    bool lots_only;
    char issue_classification;
    char issue_sub_type[2];
    char authenticity;
    char short_sale_threshold;
    char ipo_flag;
    char luld_price_tier;
    char etp_flag;
    uint32_t etp_leverage;
    char inverse_indicator;
  };

  enum class EventCode : char {
    StartOfMessages = 'O',
    StartOfSystemHours = 'S',
    StartOfMarketHours = 'Q',
    EndOfMarketHours = 'M',
    EndOfSystemHours = 'E',
    EndOfMessages = 'C',
  };

  struct SystemEvent {
    uint16_t stock_locate;
    uint16_t tracking;
    uint64_t timestamp;
    EventCode event_code;
  };

  enum class MsgType : char {
    AddOrder = 'A',
    AddOrderMPID = 'F',
    OrderExecuted = 'E',
    OrderExecutedPrice = 'C',
    OrderCancel = 'X',
    OrderDelete = 'D',
    OrderReplace = 'U',
    StockDirectory = 'R',
    SystemEvent = 'S',
    Unknown = '\0',
  };

  struct ItchMessage {
    MsgType type = MsgType::Unknown;
    union {
      AddOrder add_order;
      AddOrderMPID add_order_mpid;
      OrderExecuted order_executed;
      OrderExecutedWithPrice order_executed_price;
      OrderCancel order_cancel;
      OrderDelete order_delete;
      OrderReplace order_replace;
      StockDirectory stock_directory;
      SystemEvent system_event;
    };
  };

  static ItchMessage parse_msg(BufReader &reader) noexcept {
    ItchMessage msg;
    char msg_type = reader.read_num<char>();
    switch (static_cast<MsgType>(msg_type)) {
    case MsgType::AddOrder: {
      parse_add_order_msg(reader, msg);
      break;
    }
    case MsgType::AddOrderMPID: {
      parse_add_order_mpid_msg(reader, msg);
      break;
    }
    case MsgType::OrderExecuted: {
      parse_order_executed_msg(reader, msg);
      break;
    }
    case MsgType::OrderExecutedPrice: {
      parse_order_executed_price_msg(reader, msg);
      break;
    }
    case MsgType::OrderCancel: {
      parse_order_cancel_msg(reader, msg);
      break;
    }
    case MsgType::OrderDelete: {
      parse_order_delete_msg(reader, msg);
      break;
    }
    case MsgType::OrderReplace: {
      parse_order_replace_msg(reader, msg);
      break;
    }
    case MsgType::StockDirectory: {
      parse_stock_directory_msg(reader, msg);
      break;
    }
    case MsgType::SystemEvent: {
      parse_system_event_msg(reader, msg);
      break;
    }
    default: {
      break;
    }
    }

    return msg;
  }

  static void parse_add_order_msg(BufReader &reader,
                                  ItchMessage &msg) noexcept {
    msg.type = MsgType::AddOrder;
    msg.add_order.stock_locate = reader.read_num<uint16_t>();
    msg.add_order.tracking_number = reader.read_num<uint16_t>();
    msg.add_order.timestamp = reader.read_timestamp();
    msg.add_order.order_ref_num = reader.read_num<uint64_t>();
    msg.add_order.side = reader.read_num<char>();
    msg.add_order.shares = reader.read_num<uint32_t>();
    reader.read_chars(msg.add_order.stock);
    msg.add_order.price = reader.read_num<uint32_t>();
  }

  static void parse_add_order_mpid_msg(BufReader &reader,
                                       ItchMessage &msg) noexcept {
    msg.type = MsgType::AddOrderMPID;
    msg.add_order_mpid.stock_locate = reader.read_num<uint16_t>();
    msg.add_order_mpid.tracking_number = reader.read_num<uint16_t>();
    msg.add_order_mpid.timestamp = reader.read_timestamp();
    msg.add_order_mpid.order_ref_num = reader.read_num<uint64_t>();
    msg.add_order_mpid.side = reader.read_num<char>();
    msg.add_order_mpid.shares = reader.read_num<uint32_t>();
    reader.read_chars(msg.add_order_mpid.stock);
    msg.add_order_mpid.price = reader.read_num<uint32_t>();
    reader.read_chars(msg.add_order_mpid.attribution);
  }

  static void parse_order_executed_msg(BufReader &reader,
                                       ItchMessage &msg) noexcept {
    msg.type = MsgType::OrderExecuted;
    msg.order_executed.stock_locate = reader.read_num<uint16_t>();
    msg.order_executed.tracking_number = reader.read_num<uint16_t>();
    msg.order_executed.timestamp = reader.read_timestamp();
    msg.order_executed.order_ref_num = reader.read_num<uint64_t>();
    msg.order_executed.executed_shares = reader.read_num<uint32_t>();
    msg.order_executed.match_number = reader.read_num<uint64_t>();
  }

  static void parse_order_executed_price_msg(BufReader &reader,
                                             ItchMessage &msg) noexcept {
    msg.type = MsgType::OrderExecutedPrice;
    msg.order_executed_price.stock_locate = reader.read_num<uint16_t>();
    msg.order_executed_price.tracking_number = reader.read_num<uint16_t>();
    msg.order_executed_price.timestamp = reader.read_timestamp();
    msg.order_executed_price.order_ref_num = reader.read_num<uint64_t>();
    msg.order_executed_price.executed_shares = reader.read_num<uint32_t>();
    msg.order_executed_price.match_number = reader.read_num<uint64_t>();
    msg.order_executed_price.printable = reader.read_num<char>();
    msg.order_executed_price.execution_price = reader.read_num<uint32_t>();
  }

  static void parse_order_cancel_msg(BufReader &reader,
                                     ItchMessage &msg) noexcept {
    msg.type = MsgType::OrderCancel;
    msg.order_cancel.stock_locate = reader.read_num<uint16_t>();
    msg.order_cancel.tracking_number = reader.read_num<uint16_t>();
    msg.order_cancel.timestamp = reader.read_timestamp();
    msg.order_cancel.order_ref_num = reader.read_num<uint64_t>();
    msg.order_cancel.cancelled_shares = reader.read_num<uint32_t>();
  }

  static void parse_order_delete_msg(BufReader &reader,
                                     ItchMessage &msg) noexcept {
    msg.type = MsgType::OrderDelete;
    msg.order_delete.stock_locate = reader.read_num<uint16_t>();
    msg.order_delete.tracking_number = reader.read_num<uint16_t>();
    msg.order_delete.timestamp = reader.read_timestamp();
    msg.order_delete.order_ref_num = reader.read_num<uint64_t>();
  }

  static void parse_order_replace_msg(BufReader &reader,
                                      ItchMessage &msg) noexcept {
    msg.type = MsgType::OrderReplace;
    msg.order_replace.stock_locate = reader.read_num<uint16_t>();
    msg.order_replace.tracking_number = reader.read_num<uint16_t>();
    msg.order_replace.timestamp = reader.read_timestamp();
    msg.order_replace.orig_order_ref_num = reader.read_num<uint64_t>();
    msg.order_replace.new_order_ref_num = reader.read_num<uint64_t>();
    msg.order_replace.shares = reader.read_num<uint32_t>();
    msg.order_replace.price = reader.read_num<uint32_t>();
  }

  static void parse_stock_directory_msg(BufReader &reader,
                                        ItchMessage &msg) noexcept {
    msg.type = MsgType::StockDirectory;
    msg.stock_directory.stock_locate = reader.read_num<uint16_t>();
    msg.stock_directory.tracking = reader.read_num<uint16_t>();
    msg.stock_directory.timestamp = reader.read_timestamp();
    reader.read_chars(msg.stock_directory.stock);
    msg.stock_directory.market_category = reader.read_num<char>();
    msg.stock_directory.financial_status = reader.read_num<char>();
    msg.stock_directory.lot_size = reader.read_num<uint32_t>();
    msg.stock_directory.lots_only = reader.read_num<char>() == 'Y';
    msg.stock_directory.issue_classification = reader.read_num<char>();
    reader.read_chars(msg.stock_directory.issue_sub_type);
    msg.stock_directory.authenticity = reader.read_num<char>();
    msg.stock_directory.short_sale_threshold = reader.read_num<char>();
    msg.stock_directory.ipo_flag = reader.read_num<char>();
    msg.stock_directory.luld_price_tier = reader.read_num<char>();
    msg.stock_directory.etp_flag = reader.read_num<char>();
    msg.stock_directory.etp_leverage = reader.read_num<uint32_t>();
    msg.stock_directory.inverse_indicator = reader.read_num<char>();
  }

  static void parse_system_event_msg(BufReader &reader,
                                     ItchMessage &msg) noexcept {
    msg.type = MsgType::SystemEvent;
    msg.system_event.stock_locate = reader.read_num<uint16_t>();
    msg.system_event.tracking = reader.read_num<uint16_t>();
    msg.system_event.timestamp = reader.read_timestamp();
    msg.system_event.event_code =
        static_cast<EventCode>(reader.read_num<char>());
  }

  static MboEvent mbo_from_add_order(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::AddOrder);
    assert(msg.add_order.side == 'B' || msg.add_order.side == 'S');

    return MboEvent{.etype = EventType::ADDED,
                    .side = msg.add_order.side == 'B' ? Side::BID : Side::ASK,
                    .printable = true,
                    .instrument = msg.add_order.stock_locate,
                    .timestamp = msg.add_order.timestamp,
                    .oid = msg.add_order.order_ref_num,
                    .price = msg.add_order.price,
                    .qty = msg.add_order.shares};
  }

  static MboEvent mbo_from_add_order_mpid(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::AddOrderMPID);

    return MboEvent{.etype = EventType::ADDED,
                    .side =
                        msg.add_order_mpid.side == 'B' ? Side::BID : Side::ASK,
                    .printable = true,
                    .instrument = msg.add_order_mpid.stock_locate,
                    .timestamp = msg.add_order_mpid.timestamp,
                    .oid = msg.add_order_mpid.order_ref_num,
                    .price = msg.add_order_mpid.price,
                    .qty = msg.add_order_mpid.shares};
  }

  static MboEvent mbo_from_order_exec(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::OrderExecuted);

    return MboEvent{.etype = EventType::EXECUTED,
                    .printable = true,
                    .instrument = msg.order_executed.stock_locate,
                    .timestamp = msg.order_executed.timestamp,
                    .oid = msg.order_executed.order_ref_num,
                    .qty = msg.order_executed.executed_shares};
  }

  static MboEvent mbo_from_order_exec_price(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::OrderExecutedPrice);

    return MboEvent{.etype = EventType::EXECUTED,
                    .printable = msg.order_executed_price.printable == 'Y',
                    .instrument = msg.order_executed_price.stock_locate,
                    .timestamp = msg.order_executed_price.timestamp,
                    .oid = msg.order_executed_price.order_ref_num,
                    .price = msg.order_executed_price.execution_price,
                    .qty = msg.order_executed_price.executed_shares};
  }

  static MboEvent mbo_from_order_cancel(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::OrderCancel);

    return MboEvent{.etype = EventType::CANCELLED,
                    .printable = true,
                    .instrument = msg.order_cancel.stock_locate,
                    .timestamp = msg.order_cancel.timestamp,
                    .oid = msg.order_cancel.order_ref_num,
                    .qty = msg.order_cancel.cancelled_shares};
  }

  static MboEvent mbo_from_order_delete(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::OrderDelete);

    return MboEvent{
        .etype = EventType::DELETED,
        .printable = true,
        .instrument = msg.order_delete.stock_locate,
        .timestamp = msg.order_delete.timestamp,
        .oid = msg.order_delete.order_ref_num,
    };
  }

  static MboEvent mbo_from_order_replace(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::OrderReplace);

    return MboEvent{.etype = EventType::REPLACED,
                    .printable = true,
                    .instrument = msg.order_replace.stock_locate,
                    .timestamp = msg.order_replace.timestamp,
                    .oid = msg.order_replace.new_order_ref_num,
                    .orig_oid = msg.order_replace.orig_order_ref_num,
                    .price = msg.order_replace.price,
                    .qty = msg.order_replace.shares};
  }

  static InstrumentInfo
  instrument_info_from_stock_dir(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::StockDirectory);

    InstrumentInfo i_info;
    i_info.instrument = msg.stock_directory.stock_locate;
    std::string_view stock(msg.stock_directory.stock,
                           sizeof(msg.stock_directory.stock));
    stock = stock.substr(0, stock.find_last_not_of(' ') + 1);
    std::ranges::copy(stock, i_info.symbol.begin());
    i_info.is_test = msg.stock_directory.authenticity == 'T';

    return i_info;
  }

  static MboEvent mbo_from_stock_dir(const ItchMessage &msg) noexcept {
    assert(msg.type == MsgType::StockDirectory);

    return MboEvent{.etype = EventType::INSTRUMENT,
                    .instrument = msg.stock_directory.stock_locate};
  }

public:
  template <EventSink Sink>
  static void parse(std::span<const std::byte> data, Sink &sink) noexcept {
    BufReader reader(data);

    ItchMessage msg = parse_msg(reader);
    switch (msg.type) {
    case MsgType::AddOrder:
      sink.on_event(mbo_from_add_order(msg));
      break;
    case MsgType::AddOrderMPID:
      sink.on_event(mbo_from_add_order_mpid(msg));
      break;
    case MsgType::OrderExecuted:
      sink.on_event(mbo_from_order_exec(msg));
      break;
    case MsgType::OrderExecutedPrice:
      sink.on_event(mbo_from_order_exec_price(msg));
      break;
    case MsgType::OrderCancel:
      sink.on_event(mbo_from_order_cancel(msg));
      break;
    case MsgType::OrderDelete:
      sink.on_event(mbo_from_order_delete(msg));
      break;
    case MsgType::OrderReplace:
      sink.on_event(mbo_from_order_replace(msg));
      break;
    case MsgType::StockDirectory:
      sink.on_instrument(instrument_info_from_stock_dir(msg));
      sink.on_event(mbo_from_stock_dir(msg));
      break;
    case MsgType::SystemEvent: {
      if (msg.system_event.event_code == EventCode::EndOfMessages) {
        sink.on_end_of_day();
      }
      break;
    }
    default:
      break;
    }
  }
};
