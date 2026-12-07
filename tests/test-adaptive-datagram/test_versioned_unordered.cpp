// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include <unity.h>

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "aether/adaptive_datagram/adaptive_datagram_protocol.h"
#include "aether/adaptive_datagram/versioned_unordered_stream.h"
#include "aether/transport/emulated/emulated_datagram_socket.h"
#include "aether/transport/system_sockets/udp/udp.h"
#include "tests/test-safe-stream/stream-test-ctx.h"

namespace ae::test_versioned {
using Stream = VersionedUnorderedStream;
using Result = Stream::WriteResult;
using Key = Stream::Key;
using Version = Stream::Version;
using Transport = UdpTransport<EmulatedDatagramSocket, 16>;

struct WireFrame {
  enum Type { kFeedback, kPart, kAck, kOther } type{kOther};
  Key key{};
  Version version{};
  std::uint32_t offset{};
  std::vector<std::pair<Key, Version>> receipts{};
};
template <typename T>
T ReadLE(DataBuffer const& data, std::size_t offset) {
  T value{};
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    value |= static_cast<T>(data.at(offset + i)) << (8 * i);
  }
  return value;
}
WireFrame Inspect(DataBuffer const& bytes) {
  auto copy = bytes;
  auto ar =
      seri::BinaryArchive<MessageBuffer>{MessageBuffer{copy}, copy.size()};
  MessageId method{};
  if (ar.Load(method).IsErr()) {
    return {};
  }
  if (method == 4) {
    return {WireFrame::kFeedback};
  }
  adaptive_datagram::Datagram datagram;
  if (method != 3 || ar.Load(datagram).IsErr()) {
    return {};
  }
  auto const& data = datagram.payload;
  if (data.size() < 17) {
    return {};
  }
  WireFrame frame{WireFrame::kOther, ReadLE<Key>(data, 1),
                  ReadLE<Version>(data, 9)};
  if (data[0] == 0x11 && data.size() >= 25) {
    frame.type = WireFrame::kPart;
    frame.offset = ReadLE<std::uint32_t>(data, 21);
  } else if ((data[0] == 0x12 && data.size() == 17) ||
             (data[0] == 0x13 && (data.size() - 1) % 16 == 0)) {
    frame.type = WireFrame::kAck;
    for (std::size_t pos = 1; pos < data.size(); pos += 16)
      frame.receipts.emplace_back(ReadLE<Key>(data, pos),
                                  ReadLE<Version>(data, pos + 8));
  }
  return frame;
}

// Both directions use the actual Adaptive protocol and UdpTransport. Intercept
// the received wire bytes to drop a specific fragment or ACK independently.
struct Tap final : ByteIStream {
  Tap(TestContext& ctx, EmulatedDatagramNetwork& network, unsigned endpoint)
      : network{network},
        udp{ctx, AddressPort{}, EmulatedDatagramSocket{network, endpoint}},
        output{ctx},
        updates{ctx},
        rx{udp.out_data_event().Subscribe([this](DataBuffer const& packet) {
          if (!allow || allow(Inspect(packet), packet)) {
            output.Emit(packet);
          }
        })},
        update{
            udp.stream_update_event().Subscribe([this] { updates.Emit(); })} {}

  WriteAction& Write(DataBuffer&& data) override {
    wire.emplace_back(network.now(), Inspect(data));
    return udp.Write(std::move(data));
  }
  StreamInfo stream_info() const override {
    auto info = udp.stream_info();
    info.is_writable &= writable;
    info.max_element_size = std::min(mtu, info.max_element_size);
    return info;
  }
  OutDataEvent const& out_data_event() override { return output; }
  StreamUpdateEvent const& stream_update_event() override { return updates; }
  void Restream() override { udp.Restream(); }
  void Writable(bool value) {
    writable = value;
    updates.Emit();
  }
  std::vector<std::pair<TimePoint, WireFrame>> Frames(WireFrame::Type type,
                                                      Key key) const {
    std::vector<std::pair<TimePoint, WireFrame>> result;
    for (auto const& entry : wire) {
      if (entry.second.type != type) continue;
      if (type == WireFrame::kAck) {
        for (auto const& receipt : entry.second.receipts) {
          if (receipt.first != key) continue;
          auto match = entry;
          match.second.key = key;
          match.second.version = receipt.second;
          result.push_back(std::move(match));
          break;
        }
      } else if (entry.second.key == key) {
        result.push_back(entry);
      }
    }
    return result;
  }

  EmulatedDatagramNetwork& network;
  Transport udp;
  OutDataEvent output;
  StreamUpdateEvent updates;
  Subscription rx, update;
  bool writable{true};
  std::size_t mtu{1200};
  std::function<bool(WireFrame, DataBuffer const&)> allow;
  std::vector<std::pair<TimePoint, WireFrame>> wire;
};

struct Pair {
  static adaptive_datagram::Config Config(std::uint64_t session, Duration lifetime = 4s) {
    adaptive_datagram::Config config;
    config.session_id = session;
    config.latency_target = lifetime;
    config.initial_rate_bytes_per_second = config.max_rate_bytes_per_second;
    return config;
  }
  explicit Pair(VersionedUnorderedConfig cfg = {}, Duration reverse_lifetime = 4s)
      : a_wire{context, net, 0},
        b_wire{context, net, 1},
        a{std::make_shared<AdaptiveDatagramStream>(
            context, Config(1), [this] { return net.now(); })},
        b{std::make_shared<AdaptiveDatagramStream>(
            context, Config(2, reverse_lifetime), [this] { return net.now(); })},
        tx{context, a, cfg, [this] { return net.now(); }},
        rx{context, b, cfg, [this] { return net.now(); }} {
    EmulatedDatagramProfile link;
    link.delay = 4ms;
    link.bytes_per_second = 100000000;
    link.queue_bytes = 1024 * 1024;
    net.SetProfile(0, link);
    net.SetProfile(1, link);
    a->LinkOut(a_wire);
    b->LinkOut(b_wire);
    subs += rx.received_event().Subscribe(
        [&](Key key, Version version, DataBuffer const& data) {
          values.emplace_back(key, version, data);
          auto const acks = b_wire.Frames(WireFrame::kAck, key);
          ack_before_application &= std::any_of(
              acks.begin(), acks.end(),
              [&](auto const& p) { return p.second.version == version; });
        });
    subs += tx.acknowledged_event().Subscribe(
        [&](Key k, Version v) { done.emplace_back(k, v); });
  }
  void Run(int ms, int quantum = 1, int updates_per_wake = 4) {
    while (ms > 0) {
      auto const step = std::min(ms, quantum);
      net.AdvanceTo(net.now() + std::chrono::milliseconds{step});
      ms -= step;
      for (int t = 0; t < updates_per_wake; ++t) {
        context.Update(net.now());
      }
    }
  }
  void Send(Key key, Version v, DataBuffer data,
            SendPriority p = SendPriority::kNormal) {
    TEST_ASSERT_TRUE(tx.Write(key, v, std::move(data), p) == Result::kAccepted);
  }

  TestContext context;
  EmulatedDatagramNetwork net{42};
  Tap a_wire, b_wire;
  std::shared_ptr<AdaptiveDatagramStream> a, b;
  Stream tx, rx;
  MultiSubscription subs;
  std::vector<std::tuple<Key, Version, DataBuffer>> values;
  std::vector<std::pair<Key, Version>> done;
  bool ack_before_application{true};
};

void MissingFragmentDoesNotBlockAnotherKey() {
  Pair p;
  p.a_wire.mtu = 420;
  DataBuffer source(1391);
  for (std::size_t i = 0; i < source.size(); ++i) {
    source[i] = static_cast<std::uint8_t>(i);
  }
  bool lose = true;
  p.b_wire.allow = [&](WireFrame f, auto const&) {
    return !(lose && f.type == WireFrame::kPart && f.key == 11 &&
             f.offset == 299);
  };
  p.Send(11, 0, source);
  p.Send(12, 0, {});
  p.Run(75);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT64(12, std::get<0>(p.values.front()));
  TEST_ASSERT_TRUE(std::get<2>(p.values.front()).empty());
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.b_wire.Frames(WireFrame::kAck, 11).size());
  // New MTU produces overlapping ranges at different offsets in the next round.
  p.a_wire.mtu = 340;
  lose = false;
  p.Run(650);
  TEST_ASSERT_EQUAL_UINT32(2, p.values.size());
  TEST_ASSERT_TRUE(std::get<2>(p.values.back()) == source);
  TEST_ASSERT_EQUAL_UINT32(2, p.done.size());
  TEST_ASSERT_TRUE(p.ack_before_application);
  TEST_ASSERT_TRUE(p.tx.statistics().retry_rounds > 0);
}

void LostCompletionAckIsRepeatedWithoutSecondDelivery() {
  Pair p;
  bool lose_ack = true;
  p.a_wire.allow = [&](WireFrame f, auto const&) {
    return !(lose_ack && f.type == WireFrame::kAck);
  };
  p.Send(8, 3, {4, 5});
  p.Run(250);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_TRUE(p.ack_before_application);
  TEST_ASSERT_TRUE(p.done.empty());
  TEST_ASSERT_EQUAL_UINT32(1, p.tx.statistics().rtt_samples);
  TEST_ASSERT_EQUAL_UINT32(1, p.tx.statistics().pending_versions);
  // Suppress all logical reports, including the idle tail repair, until
  // the sender has exercised its data retransmission fallback.
  p.Run(270);
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 8).size());
  lose_ack = false;
  p.Run(790);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 8).size());
  TEST_ASSERT_TRUE(p.b_wire.Frames(WireFrame::kAck, 8).size() >= 2);
  p.Run(1000);
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 8).size());
  TEST_ASSERT_FALSE(p.tx.SetPriority(8, 3, SendPriority::kRealtime));
}

void FullReportCoversEightNewAndSixteenPreviousVersions() {
  Pair p;
  for (Key base = 1; base <= 17; base += 8) {
    p.b_wire.Writable(false);
    for (Key key = base; key < base + 8; ++key) p.Send(key, 1, {1});
    p.Run(35);
    p.b_wire.Writable(true);
    p.Run(35);
  }
  auto reports = p.b_wire.Frames(WireFrame::kAck, 24);
  TEST_ASSERT_FALSE(reports.empty());
  std::set<std::pair<Key, Version>> covered(
      reports.back().second.receipts.begin(),
      reports.back().second.receipts.end());
  TEST_ASSERT_EQUAL_UINT32(24, covered.size());
  TEST_ASSERT_EQUAL_UINT32(24, p.done.size());
  TEST_ASSERT_TRUE(p.ack_before_application);
}

void NextReportRecoversLostCompletionWithoutDataRetry() {
  Pair p;
  bool dropped = false;
  p.a_wire.allow = [&](WireFrame f, auto const&) {
    if (f.type == WireFrame::kAck && f.receipts.size() == 1 &&
        f.key == 1) {
      dropped = true;
      return false;
    }
    return true;
  };
  p.Send(1, 1, {1});
  p.Run(35);
  TEST_ASSERT_TRUE(dropped);
  TEST_ASSERT_TRUE(p.done.empty());
  p.Send(2, 1, {2});
  p.Run(50);
  TEST_ASSERT_EQUAL_UINT32(2, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(2, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
}

void LogicalCompletionSurvivesLossOfAdaptiveFeedback() {
  Pair p;
  p.a_wire.allow = [](WireFrame f, auto const&) {
    return f.type != WireFrame::kFeedback;
  };
  p.Send(6, 2, {7});
  p.Run(700);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().rtt_samples);
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
}

void LostFinalReportIsReplayedWithoutAnotherDataMessage() {
  Pair p;
  bool dropped = false;
  p.a_wire.allow = [&](WireFrame frame, auto const&) {
    if (!dropped && frame.type == WireFrame::kAck) {
      dropped = true;
      return false;
    }
    return true;
  };
  p.Send(123, 1, {9});
  p.Run(490);
  TEST_ASSERT_TRUE(dropped);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
  auto const reports = p.b_wire.Frames(WireFrame::kAck, 123);
  TEST_ASSERT_TRUE(reports.size() >= 2);
  TEST_ASSERT_TRUE(reports.front().second.receipts ==
                   reports.back().second.receipts);
  p.Run(2000);
  TEST_ASSERT_EQUAL_UINT32(reports.size(),
                           p.b_wire.Frames(WireFrame::kAck, 123).size());
}

void IdleReportReplayRecoversMoreThanOneFullBatch() {
  Pair p{{4s}};
  bool drop_reports = true;
  p.a_wire.allow = [&](WireFrame frame, auto const&) {
    return !drop_reports || frame.type != WireFrame::kAck;
  };
  for (Key key = 1; key <= 64; ++key) p.Send(key, 1, {7});
  p.Run(150);
  TEST_ASSERT_EQUAL_UINT32(64, p.values.size());
  TEST_ASSERT_TRUE(p.done.empty());
  drop_reports = false;
  p.Run(2000);
  TEST_ASSERT_EQUAL_UINT32(64, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(64, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().pending_versions);
}

void TransportLateForLogicalReportDoesNotReleaseReceipt() {
  Pair p{{4s}, 20ms};
  // Measure the clock on the initial symmetric path before introducing a
  // delay spike. During bootstrap the receiver cannot prove an ACK is late.
  p.Run(1100);
  auto const clock = p.a->peer_clock_estimate();
  TEST_ASSERT_TRUE(clock.has_value());
  TEST_ASSERT_TRUE(clock->uncertainty < 10ms);
  EmulatedDatagramProfile reverse;
  reverse.delay = 60ms;
  p.net.SetProfile(1, reverse);
  p.Send(1, 1, {7});
  p.Run(160);
  TEST_ASSERT_TRUE(p.b->statistics().late > 0);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_TRUE(p.done.empty());
  reverse.delay = 4ms;
  p.net.SetProfile(1, reverse);
  p.Run(1800);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
}

void ReplacementSuppressesLateFragmentsAndQueuedOldAttempt() {
  Pair p;
  p.a_wire.mtu = 420;
  std::vector<DataBuffer> held;
  p.b_wire.allow = [&](WireFrame f, DataBuffer const& bytes) {
    if (f.key == 4 && f.version == 1 && f.offset > 0) {
      held.push_back(bytes);
      return false;
    }
    return true;
  };
  p.Send(4, 1, DataBuffer(630, 17));
  p.Run(35);
  TEST_ASSERT_FALSE(held.empty());
  TEST_ASSERT_TRUE(p.values.empty());
  p.Send(4, 2, {22});
  // Replace again before Adaptive hands the second version to the carrier.
  p.Send(4, 3, {33});
  p.Run(50);
  for (auto const& f : held) {
    p.b_wire.output.Emit(f);
  }
  p.Run(850);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT64(3, std::get<1>(p.values[0]));
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  for (auto const& f : p.a_wire.Frames(WireFrame::kPart, 4)) {
    TEST_ASSERT_TRUE(f.second.version != 2);
  }
  TEST_ASSERT_TRUE(p.tx.Write(4, 1, {9}) == Result::kStaleVersion);
  TEST_ASSERT_TRUE(p.tx.Write(4, 3, {9}) == Result::kStaleVersion);
}

void LateOldCompleteAckCannotFinishNewVersion() {
  Pair p;
  DataBuffer old_ack;
  p.a_wire.allow = [&](WireFrame f, DataBuffer const& bytes) {
    if (f.type == WireFrame::kAck && f.version == 1) {
      old_ack = bytes;
      return false;
    }
    return true;
  };
  p.Send(9, 1, {1});
  p.Run(40);
  TEST_ASSERT_FALSE(old_ack.empty());
  p.Send(9, 2, {2});
  p.a_wire.output.Emit(old_ack);
  p.a_wire.output.Emit(old_ack);
  TEST_ASSERT_TRUE(p.done.empty());
  TEST_ASSERT_TRUE(p.tx.SetPriority(9, 2, SendPriority::kInteractive));
  p.Run(60);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT64(2, p.done[0].second);
}

void HandoffStartsDeadlineAndPriorityDoesNotMoveIt() {
  Pair p{{180ms}};
  p.a_wire.allow = [](WireFrame, auto const&) { return false; };
  p.Send(7, 1, {0});
  p.a_wire.Writable(false);
  p.Run(300);
  TEST_ASSERT_TRUE(p.a_wire.Frames(WireFrame::kPart, 7).empty());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().retry_rounds);
  p.a_wire.Writable(true);
  p.Run(120);
  TEST_ASSERT_TRUE(p.tx.SetPriority(7, 1, SendPriority::kInteractive));
  p.Run(55);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 7).size());
  p.Run(12);
  auto frames = p.a_wire.Frames(WireFrame::kPart, 7);
  TEST_ASSERT_EQUAL_UINT32(2, frames.size());
  auto const spacing = frames[1].first - frames[0].first;
  TEST_ASSERT_TRUE(spacing >= 180ms && spacing <= 182ms);
}

void ReprioritizationOrdersBothNewDataAndReadyRetries() {
  Pair p{{120ms}};
  p.a_wire.allow = [](WireFrame, auto const&) { return false; };
  p.a_wire.Writable(false);
  p.Send(1, 1, {1}, SendPriority::kNormal);
  p.Send(2, 1, {2}, SendPriority::kBackground);
  TEST_ASSERT_TRUE(p.tx.SetPriority(2, 1, SendPriority::kRealtime));
  p.a_wire.Writable(true);
  p.Run(60);
  std::vector<Key> keys;
  auto read_keys = [&] {
    keys.clear();
    for (auto const& packet : p.a_wire.wire) {
      if (packet.second.type == WireFrame::kPart) {
        keys.push_back(packet.second.key);
      }
    }
  };
  read_keys();
  TEST_ASSERT_TRUE((keys == std::vector<Key>{2, 1}));
  p.a_wire.Writable(false);
  p.Run(80);
  TEST_ASSERT_TRUE(p.tx.SetPriority(1, 1, SendPriority::kInteractive));
  p.a_wire.Writable(true);
  p.Run(10);
  read_keys();
  TEST_ASSERT_TRUE((keys == std::vector<Key>{2, 1, 1, 2}));
}

void OverdueRetryKeepsItsAgeWithinItsPriorityClass() {
  Pair p{{120ms}};
  p.b_wire.allow = [](WireFrame frame, auto const&) {
    return frame.type != WireFrame::kPart;
  };
  p.Send(7, 1, {7});
  p.Run(30);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 7).size());

  // New normal-priority versions enter the ready queue before key 7's
  // retry becomes eligible. All of them are younger than version (7, 1).
  p.a_wire.Writable(false);
  p.Send(8, 1, {8});
  p.Send(9, 1, {9});
  p.Send(10, 1, {10}, SendPriority::kInteractive);
  p.Run(150);
  p.a_wire.Writable(true);
  p.Run(30);

  std::vector<Key> order;
  for (auto const& entry : p.a_wire.wire) {
    if (entry.second.type == WireFrame::kPart) {
      order.push_back(entry.second.key);
    }
  }
  TEST_ASSERT_TRUE((order == std::vector<Key>{7, 10, 7, 8, 9}));
}

void SixfoldTimeoutStartsAtTransportHandoff() {
  VersionedUnorderedConfig config;
  config.initial_retry_delay = 80ms;
  config.retry_delay_multiplier = 6;
  Pair p{config};
  p.a_wire.allow = [](WireFrame, auto const&) { return false; };
  p.a_wire.Writable(false);
  p.Send(17, 1, {17});
  p.Run(600);
  p.a_wire.Writable(true);
  p.Run(450);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 17).size());
  p.Run(45);
  auto const attempts = p.a_wire.Frames(WireFrame::kPart, 17);
  TEST_ASSERT_EQUAL_UINT32(2, attempts.size());
  auto const gap = attempts.back().first - attempts.front().first;
  TEST_ASSERT_TRUE(gap >= 480ms && gap <= 482ms);
}

void ConfirmedSinglePartLossRepairsBeforeCompletionTimeout() {
  VersionedUnorderedConfig config;
  config.initial_retry_delay = 2s;
  config.retry_delay_multiplier = 6;
  Pair p{config};
  p.Send(1, 1, {1});
  p.Run(30);
  bool dropped = false;
  p.b_wire.allow = [&](WireFrame frame, auto const&) {
    if (!dropped && frame.type == WireFrame::kPart && frame.key == 2) {
      dropped = true;
      return false;
    }
    return true;
  };
  p.Send(2, 1, {2});
  p.Run(4030);
  // A report generated past the four-second datagram lifetime covers
  // key 2's sequence as missing. Adaptive then classifies its final loss.
  p.Send(3, 1, {3});
  p.Run(800);
  TEST_ASSERT_TRUE(p.a->statistics().lost >= 1);
  auto const attempts = p.a_wire.Frames(WireFrame::kPart, 2);
  TEST_ASSERT_EQUAL_UINT32(2, attempts.size());
  TEST_ASSERT_TRUE(attempts.back().first - attempts.front().first < 5s);
  TEST_ASSERT_EQUAL_UINT32(3, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(3, p.values.size());
}

void OverlappingReportsCountDistinctLaterCompletionsForEarlyRepair() {
  VersionedUnorderedConfig config;
  config.retry_delay_multiplier = 100;
  Pair p{config};
  for (Key key = 1; key <= 5; ++key) {
    p.Send(key, 1, {1});
    p.Run(30);
  }
  TEST_ASSERT_TRUE(p.tx.statistics().retry_delay >= 500ms);
  bool dropped = false;
  p.b_wire.allow = [&](WireFrame frame, auto const&) {
    if (!dropped && frame.type == WireFrame::kPart && frame.key == 601) {
      dropped = true;
      return false;
    }
    return true;
  };
  p.Send(601, 1, {1});
  p.Run(30);
  // Leave space between messages so each report also contains receipts
  // from earlier reports. Old receipts and numeric key order carry no
  // evidence that an additional later first attempt arrived.
  p.Send(13, 1, {2});
  p.Run(30);
  p.Send(9, 1, {3});
  p.Run(30);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 601).size());
  p.Send(10, 1, {4});
  p.Run(50);
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 601).size());
  TEST_ASSERT_EQUAL_UINT32(9, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(9, p.values.size());
}

void MissingLogicalReceiptOfDeliveredDataWaitsForCompletionTimeout() {
  VersionedUnorderedConfig config;
  config.retry_delay_multiplier = 100;
  Pair p{config};
  for (Key key = 1; key <= 5; ++key) {
    p.Send(key, 1, {1});
    p.Run(30);
  }
  // Drop every logical report that contains key 42 while allowing lower
  // Adaptive delivery feedback. Keep blocking idle report repairs too,
  // until the full-version timer has actually fired on the sender.
  p.a_wire.allow = [](WireFrame frame, auto const&) {
    return std::none_of(frame.receipts.begin(), frame.receipts.end(),
                        [](auto const& receipt) { return receipt.first == 42; });
  };
  p.Send(42, 1, {42});
  p.Run(30);
  for (Key key = 50; key < 74; ++key) p.Send(key, 1, {1});
  p.Run(50);
  p.Send(74, 1, {1});
  p.Run(50);
  TEST_ASSERT_TRUE(p.done.size() >= 9);
  auto target = std::make_pair(Key{42}, Version{1});
  TEST_ASSERT_TRUE(std::find(p.done.begin(), p.done.end(), target) == p.done.end());
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 42).size());
  for (int ms = 0; ms < 5000 && p.a_wire.Frames(WireFrame::kPart, 42).size() == 1; ++ms) {
    p.Run(1);
  }
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 42).size());
  TEST_ASSERT_TRUE(std::find(p.done.begin(), p.done.end(), target) == p.done.end());
  p.a_wire.allow = {};
  p.Run(500);
  TEST_ASSERT_TRUE(std::find(p.done.begin(), p.done.end(), target) != p.done.end());
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 42).size());
  TEST_ASSERT_EQUAL_UINT32(31, p.values.size());
}

void BackpressuredAckPrecedesApplicationAndSupersededCallbacksAreSkipped() {
  Pair p;
  p.b_wire.Writable(false);
  p.Send(2, 1, {1});
  p.Run(35);
  p.Send(2, 2, {2});
  p.Run(35);
  TEST_ASSERT_TRUE(p.values.empty());
  TEST_ASSERT_TRUE(p.done.empty());
  p.b_wire.Writable(true);
  p.Run(70);
  TEST_ASSERT_TRUE(p.ack_before_application);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT64(2, std::get<1>(p.values[0]));
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
}

void UniqueRttSamplesUseActualAttemptAndSlideAtOneHundred() {
  Pair p;
  std::map<std::uint64_t, TimePoint> submitted;
  std::vector<Duration> measured;
  bool unique_and_matching = true;
  MultiSubscription subs;
  subs += p.a->handoff_event().Subscribe(
      [&](std::uint64_t seq, TimePoint t) { submitted.emplace(seq, t); });
  subs += p.a->delivery_event().Subscribe([&](auto const& result) {
    if (!result.ack_timing) {
      return;
    }
    auto it = submitted.find(result.sequence);
    if (it == submitted.end()) {
      unique_and_matching = false;
      return;
    }
    auto const actual =
        std::chrono::duration_cast<Duration>(p.net.now() - it->second);
    unique_and_matching &= actual == result.ack_timing->round_trip;
    measured.push_back(actual);
    submitted.erase(it);
  });
  EmulatedDatagramProfile reverse;
  reverse.delay = 65ms;
  p.net.SetProfile(1, reverse);
  for (Key i = 0; i < 130; ++i) {
    if (i == 30) {
      p.Run(200);
      reverse.delay = 4ms;
      p.net.SetProfile(1, reverse);
    }
    p.Send(i, 1, {7});
    p.Run(2);
  }
  p.Run(300);
  TEST_ASSERT_EQUAL_UINT32(130, p.done.size());
  TEST_ASSERT_TRUE(unique_and_matching);
  TEST_ASSERT_TRUE(measured.size() >= 130);
  TEST_ASSERT_EQUAL_UINT32(100, p.tx.statistics().rtt_samples);
  std::vector<Duration> recent(measured.end() - 100, measured.end());
  std::sort(recent.begin(), recent.end());
  auto const p95 = recent[94];
  TEST_ASSERT_TRUE(p95 <
                   *std::max_element(measured.begin(), measured.begin() + 30));
  auto const statistics = p.tx.statistics();
  TEST_ASSERT_EQUAL_UINT32(100, statistics.completion_ack_samples);
  auto const transport_delay = p95 + std::max(Duration{5ms}, p95 / 8);
  TEST_ASSERT_TRUE(statistics.retry_delay ==
                   std::max(transport_delay, statistics.completion_ack_delay));
}

void test_DelayedVersionAckExtendsAnAlreadyArmedRetry() {
  Pair p;
  for (Key key = 1; key <= 5; ++key) {
    p.Send(key, 1, {1});
    p.Run(35);
  }
  TEST_ASSERT_EQUAL_UINT32(5, p.tx.statistics().completion_ack_samples);
  TEST_ASSERT_TRUE(p.tx.statistics().retry_delay < 80ms);

  // Both first attempts reach the wire. Their full receipts are held while
  // the transport is unwritable, so queued retries cannot bias the sample.
  std::map<Key, DataBuffer> held;
  p.a_wire.allow = [&](WireFrame frame, DataBuffer const& bytes) {
    if (frame.type == WireFrame::kAck) {
      held.try_emplace(frame.key, bytes);
      return false;
    }
    return true;
  };
  p.Send(20, 1, {2});
  p.Run(5);  // Keep the two receipts in separate ACK batches.
  p.Send(21, 1, {3});
  p.Run(5);
  p.a_wire.Writable(false);
  p.Run(160);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 20).size());
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 21).size());
  TEST_ASSERT_EQUAL_UINT32(2, held.size());
  p.a_wire.output.Emit(held.at(20));
  auto const learned = p.tx.statistics();
  TEST_ASSERT_EQUAL_UINT32(6, learned.completion_ack_samples);
  TEST_ASSERT_TRUE(learned.completion_ack_delay >= 150ms);
  TEST_ASSERT_TRUE(learned.retry_delay >= learned.completion_ack_delay);
  // Key 21's old deadline has passed. Unblocking the socket should apply
  // the new completion estimate before handing a retry to the carrier.
  p.a_wire.Writable(true);
  p.Run(5);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 21).size());
  p.a_wire.output.Emit(held.at(21));
  TEST_ASSERT_EQUAL_UINT32(7, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(7, p.values.size());
}

void test_RepeatedlyMissingVersionAckBacksOff() {
  Pair p{{80ms}};
  DataBuffer first_ack;
  p.a_wire.allow = [&](WireFrame frame, DataBuffer const& data) {
    if (frame.type == WireFrame::kAck && first_ack.empty()) {
      first_ack = data;
    }
    return false;
  };
  p.Send(9, 1, {1});
  for (int ms = 0; ms < 380 && p.tx.statistics().retry_rounds < 2; ++ms) {
    p.Run(1);
  }
  auto const frames = p.a_wire.Frames(WireFrame::kPart, 9);
  TEST_ASSERT_TRUE(frames.size() >= 3);
  auto const first_interval = frames[1].first - frames[0].first;
  auto const next_interval = frames[2].first - frames[1].first;
  TEST_ASSERT_TRUE(first_interval >= 80ms);
  TEST_ASSERT_TRUE(next_interval > first_interval);
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().completion_ack_samples);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_TRUE(p.done.empty());
  // The ACK may belong to any copy. A receipt just after the latest retry
  // must not make the sender's own backoff look like path service time.
  TEST_ASSERT_FALSE(first_ack.empty());
  auto const delay_before_ack = p.tx.statistics().completion_ack_delay;
  p.a_wire.output.Emit(first_ack);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().completion_ack_samples);
  TEST_ASSERT_TRUE(p.tx.statistics().completion_ack_delay == delay_before_ack);
}

void RouteSwitchDropsOldRttSamplesAndKeepsPendingDelivery() {
  Pair p;
  for (Key i = 0; i < 8; ++i) {
    p.Send(i, 1, {1});
  }
  p.Run(100);
  TEST_ASSERT_TRUE(p.tx.statistics().rtt_samples >= 8);
  TEST_ASSERT_TRUE(p.tx.statistics().retry_delay < 500ms);
  p.Send(20, 1, {2});
  p.Run(1);
  TEST_ASSERT_EQUAL_UINT32(1, p.a_wire.Frames(WireFrame::kPart, 20).size());
  p.a->OnPathChanged();
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().rtt_samples);
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().completion_ack_samples);
  TEST_ASSERT_TRUE(p.tx.statistics().retry_delay == 500ms);
  p.Run(75);
  TEST_ASSERT_EQUAL_UINT32(9, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().rtt_samples);
  TEST_ASSERT_EQUAL_UINT32(0, p.tx.statistics().completion_ack_samples);
  p.Send(21, 1, {3});
  p.Run(75);
  TEST_ASSERT_EQUAL_UINT32(1, p.tx.statistics().rtt_samples);
  TEST_ASSERT_EQUAL_UINT32(1, p.tx.statistics().completion_ack_samples);
}

void DelayedNetworkAckIsTimedAgainstItsOwnAttempt() {
  Pair p{{120ms}};
  DataBuffer original_report;
  std::vector<std::pair<std::uint64_t, Duration>> samples;
  Subscription obs = p.a->delivery_event().Subscribe([&](auto const& result) {
    if (result.ack_timing) {
      samples.emplace_back(result.sequence, result.ack_timing->round_trip);
    }
  });
  // Keep the first network ACK, then let a retry for the same value go out.
  p.a_wire.allow = [&](WireFrame f, DataBuffer const& bytes) {
    if (f.type == WireFrame::kFeedback && original_report.empty()) {
      original_report = bytes;
    }
    return false;
  };
  p.Send(1, 1, {1});
  p.Run(124);
  TEST_ASSERT_EQUAL_UINT32(2, p.a_wire.Frames(WireFrame::kPart, 1).size());
  TEST_ASSERT_FALSE(original_report.empty());
  p.a_wire.output.Emit(original_report);
  p.a_wire.output.Emit(original_report);
  TEST_ASSERT_EQUAL_UINT32(1, samples.size());
  TEST_ASSERT_TRUE(samples.front().second >= 120ms);
  p.a_wire.allow = {};
  p.Run(65);
  TEST_ASSERT_EQUAL_UINT32(2, samples.size());
  TEST_ASSERT_TRUE(samples.back().first != samples.front().first);
  TEST_ASSERT_TRUE(samples.back().second < 60ms);
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
}

void BidirectionalTrafficCompletesEachKeyInBothDirections() {
  Pair p;
  std::set<Key> reverse_received, reverse_confirmed;
  Subscription recv = p.tx.received_event().Subscribe(
      [&](Key key, Version version, DataBuffer const& bytes) {
        if (version == 3 && bytes == DataBuffer(600, 9)) {
          reverse_received.insert(key);
        }
      });
  Subscription ack =
      p.rx.acknowledged_event().Subscribe([&](Key key, Version version) {
        if (version == 3) {
          reverse_confirmed.insert(key);
        }
      });
  p.a_wire.mtu = p.b_wire.mtu = 350;
  for (Key key = 0; key < 40; ++key) {
    p.Send(key, 4, DataBuffer(870, 7));
    TEST_ASSERT_TRUE(p.rx.Write(key, 3, DataBuffer(600, 9)) ==
                     Result::kAccepted);
  }
  p.Run(750);
  TEST_ASSERT_EQUAL_UINT32(40, p.done.size());
  TEST_ASSERT_EQUAL_UINT32(40, p.values.size());
  TEST_ASSERT_TRUE(p.ack_before_application);
  TEST_ASSERT_EQUAL_UINT32(40, reverse_received.size());
  TEST_ASSERT_TRUE(reverse_received == reverse_confirmed);
}

void CoarseSchedulerAllowsCompletionAckAlongsideAdaptiveFeedback() {
  Pair p{{160ms}};
  p.Send(27, 4, DataBuffer(4097, 0x5a));
  // Feedback is due every 10 ms. Every wake after the first receive can
  // therefore find both a transport report and a complete-version ACK ready.
  p.Run(900, 16, 1);
  TEST_ASSERT_TRUE(p.b->statistics().feedback_sent > 1);
  TEST_ASSERT_TRUE(p.b->statistics().sent > 0);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
}

void ReconnectResumesTheLatestVersion() {
  Pair p{{120ms}};
  p.Send(4, 1, {8});
  p.a->Unlink();
  p.Run(300);
  TEST_ASSERT_TRUE(p.values.empty());
  p.Send(4, 2, {9});
  p.a->LinkOut(p.a_wire);
  p.Run(220);
  TEST_ASSERT_EQUAL_UINT32(1, p.values.size());
  TEST_ASSERT_EQUAL_UINT64(2, std::get<1>(p.values.front()));
  TEST_ASSERT_EQUAL_UINT32(1, p.done.size());
}

void LimitsPreserveExistingValueAndReleaseCompletionStorage() {
  Pair p{{500ms, 2, 4, 5}};
  p.a_wire.Writable(false);
  p.Send(1, 1, {1, 2, 3, 4});
  p.Send(2, 1, {2});
  TEST_ASSERT_TRUE(p.tx.Write(2, 2, {1, 2}) == Result::kNoCapacity);
  TEST_ASSERT_TRUE(p.tx.Write(1, 2, {1, 2, 3, 4, 5}) == Result::kTooLarge);
  TEST_ASSERT_TRUE(p.tx.Write(3, 1, {}) == Result::kNoCapacity);
  p.a_wire.Writable(true);
  p.Run(60);
  TEST_ASSERT_EQUAL_UINT32(2, p.done.size());
  p.Send(2, 2, {4, 3, 2, 1});
  p.Run(50);
  TEST_ASSERT_EQUAL_UINT32(3, p.done.size());
}
}  // namespace ae::test_versioned

void setUp() {}
void tearDown() {}
int main() {
  using namespace ae::test_versioned;
  UNITY_BEGIN();
  RUN_TEST(MissingFragmentDoesNotBlockAnotherKey);
  RUN_TEST(LostCompletionAckIsRepeatedWithoutSecondDelivery);
  RUN_TEST(FullReportCoversEightNewAndSixteenPreviousVersions);
  RUN_TEST(NextReportRecoversLostCompletionWithoutDataRetry);
  RUN_TEST(LogicalCompletionSurvivesLossOfAdaptiveFeedback);
  RUN_TEST(LostFinalReportIsReplayedWithoutAnotherDataMessage);
  RUN_TEST(IdleReportReplayRecoversMoreThanOneFullBatch);
  RUN_TEST(TransportLateForLogicalReportDoesNotReleaseReceipt);
  RUN_TEST(ReplacementSuppressesLateFragmentsAndQueuedOldAttempt);
  RUN_TEST(LateOldCompleteAckCannotFinishNewVersion);
  RUN_TEST(HandoffStartsDeadlineAndPriorityDoesNotMoveIt);
  RUN_TEST(ReprioritizationOrdersBothNewDataAndReadyRetries);
  RUN_TEST(OverdueRetryKeepsItsAgeWithinItsPriorityClass);
  RUN_TEST(SixfoldTimeoutStartsAtTransportHandoff);
  RUN_TEST(ConfirmedSinglePartLossRepairsBeforeCompletionTimeout);
  RUN_TEST(OverlappingReportsCountDistinctLaterCompletionsForEarlyRepair);
  RUN_TEST(MissingLogicalReceiptOfDeliveredDataWaitsForCompletionTimeout);
  RUN_TEST(BackpressuredAckPrecedesApplicationAndSupersededCallbacksAreSkipped);
  RUN_TEST(UniqueRttSamplesUseActualAttemptAndSlideAtOneHundred);
  RUN_TEST(test_DelayedVersionAckExtendsAnAlreadyArmedRetry);
  RUN_TEST(test_RepeatedlyMissingVersionAckBacksOff);
  RUN_TEST(RouteSwitchDropsOldRttSamplesAndKeepsPendingDelivery);
  RUN_TEST(DelayedNetworkAckIsTimedAgainstItsOwnAttempt);
  RUN_TEST(BidirectionalTrafficCompletesEachKeyInBothDirections);
  RUN_TEST(CoarseSchedulerAllowsCompletionAckAlongsideAdaptiveFeedback);
  RUN_TEST(ReconnectResumesTheLatestVersion);
  RUN_TEST(LimitsPreserveExistingValueAndReleaseCompletionStorage);
  return UNITY_END();
}
