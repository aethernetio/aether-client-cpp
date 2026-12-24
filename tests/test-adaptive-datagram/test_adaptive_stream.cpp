/*
 * Copyright 2026 Aethernet Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <unity.h>

#include <algorithm>
#include <memory>
#include "aether/transport/system_sockets/udp/udp_send_experiment.h"
#include <cstdint>
#include <vector>

#include "aether/adaptive_datagram/adaptive_datagram_protocol.h"
#include "aether/adaptive_datagram/adaptive_datagram_stream.h"
#include "aether/adaptive_datagram/receipt_page.h"
#include "aether/client_messages/p2p_adaptive_datagram_stream.h"
#include "aether/transport/emulated/emulated_datagram_socket.h"
#include "aether/transport/system_sockets/udp/udp.h"
#include "tests/test-safe-stream/stream-test-ctx.h"

namespace ae::test_adaptive_stream {
using Config = adaptive_datagram::Config;
using Transport = UdpTransport<EmulatedDatagramSocket, 16>;

// These fixtures share an exact simulated clock and count individual wire
// packets. Tests of clock discovery below give each peer its own clock.
Config KnownClock(Config config) {
  config.auto_clock_sync = false;
  return config;
}

struct Pair {
  explicit Pair(Config config = {})
      : network{12345},
        first_udp{context, AddressPort{}, EmulatedDatagramSocket{network, 0}},
        second_udp{context, AddressPort{}, EmulatedDatagramSocket{network, 1}},
        first{context, KnownClock(config), [this] { return network.now(); }},
        second{context, KnownClock(PeerConfig(config)),
               [this] { return network.now(); }} {
    first.LinkOut(first_udp);
    second.LinkOut(second_udp);
    subscriptions += second.out_data_event().Subscribe(
        [this](auto const& data) { received.push_back(data); });
  }
  static Config PeerConfig(Config config) {
    config.session_id += 1;
    config.peer_clock_offset_us = -config.peer_clock_offset_us;
    return config;
  }
  void Step() {
    network.AdvanceTo(network.now() + 1ms);
    for (int i = 0; i < 4; ++i) {
      context.Update(network.now());
    }
  }
  void Run(unsigned milliseconds, bool feed = false, unsigned every_ms = 10) {
    for (unsigned i = 0; i < milliseconds; ++i) {
      if (feed && i % every_ms == 0) {
        first.Write(DataBuffer(800, static_cast<std::uint8_t>(i)));
      }
      Step();
    }
  }
  TestContext context;
  EmulatedDatagramNetwork network;
  Transport first_udp;
  Transport second_udp;
  AdaptiveDatagramStream first;
  AdaptiveDatagramStream second;
  MultiSubscription subscriptions;
  std::vector<DataBuffer> received;
};

void test_ProductionUdpTransportWithEmulatedSocketDeliversAndAcknowledges() {
  Pair pair;
  int status = -1;
  auto& write = pair.first.Write(DataBuffer{1, 2, 3, 4});
  Subscription subscription = write.status_event().Subscribe(
      [&](auto s) { status = static_cast<int>(s); });
  pair.Run(700);
  TEST_ASSERT_EQUAL(0, status);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_EQUAL(4, pair.received.front().size());
  TEST_ASSERT_EQUAL(1, pair.first.statistics().delivered);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
  TEST_ASSERT_TRUE(pair.first.statistics().feedback_sent == 0);
  TEST_ASSERT_TRUE(pair.second.statistics().feedback_sent > 1);
}

void test_PacingKeepsItsRateWithMillisecondSchedulerUpdates() {
  Config config;
  config.initial_rate_bytes_per_second = 2'400'000;
  config.max_rate_bytes_per_second = config.initial_rate_bytes_per_second;
  Pair pair{config};
  EmulatedDatagramProfile link;
  link.bytes_per_second = 10'000'000;
  pair.network.SetProfile(0, link);

  for (unsigned ms = 0; ms < 1000; ++ms) {
    for (unsigned i = 0; i < 4; ++i) {
      if (pair.first.stream_info().is_writable) {
        pair.first.Write(DataBuffer(800, 7));
      }
    }
    pair.Step();
  }

  TEST_ASSERT_GREATER_THAN(2200, pair.received.size());
  TEST_ASSERT_LESS_THAN(3000, pair.received.size());
}

void test_LocalSuccessDoesNotHideNetworkLoss() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.loss_per_mille = 1000;
  pair.network.SetProfile(0, profile);
  int local_successes = 0;
  MultiSubscription subscriptions;
  for (int i = 0; i < 8; ++i) {
    auto& write = pair.first.Write(DataBuffer(100, 7));
    subscriptions += write.status_event().Subscribe([&](auto s) {
      if (s == WriteAction::Status::kSuccess) {
        ++local_successes;
      }
    });
  }
  pair.Run(800);
  TEST_ASSERT_TRUE(pair.received.empty());
  TEST_ASSERT_EQUAL(8, local_successes);
  TEST_ASSERT_EQUAL(8, pair.first.statistics().unconfirmed);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
  TEST_ASSERT_TRUE(pair.first.metrics().feedback_stale);
  TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() < 64000);
}

void test_IdleStreamStartsAndResumesAtItsPreviousRate() {
  Pair pair;
  auto const rate = pair.first.rate_bytes_per_second();
  // The scheduler may sleep between linking the path and the first write.
  pair.network.AdvanceTo(pair.network.now() + 2s);
  pair.first.Write(DataBuffer{1});
  pair.Step();
  TEST_ASSERT_FALSE(pair.first.metrics().feedback_stale);
  TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() == rate);
  pair.Run(200);
  TEST_ASSERT_EQUAL(1, pair.first.statistics().delivered);

  for (unsigned i = 0; i < 3; ++i) {
    pair.Run(2000);
    TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() == rate);
    pair.first.Write(DataBuffer{2});
    pair.Run(200);
    TEST_ASSERT_EQUAL(i + 2, pair.first.statistics().delivered);
    TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() == rate);
  }
}

void test_ReceiveGapReducesRateBeforeDatagramDeadline() {
  for (bool enabled : {false, true}) {
    Config config;
    config.latency_target = 1s;
    config.min_samples = 1;
    config.react_to_ack_gaps = enabled;
    Pair pair{config};
    EmulatedDatagramProfile profile;
    profile.loss_per_mille = 1000;
    pair.network.SetProfile(0, profile);
    pair.first.Write(DataBuffer{1});
    pair.Run(10);
    profile.loss_per_mille = 0;
    pair.network.SetProfile(0, profile);
    pair.first.Write(DataBuffer{2});
    pair.Run(190);

    TEST_ASSERT_EQUAL(1, pair.received.size());
    TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
    TEST_ASSERT_EQUAL(enabled, pair.first.metrics().pending_ack_gaps);
    TEST_ASSERT_EQUAL_UINT64(enabled, pair.first.metrics().ack_gap_backoffs);
    TEST_ASSERT_EQUAL(enabled, pair.first.rate_bytes_per_second() <
                                   config.initial_rate_bytes_per_second);
    pair.Run(1600);
    TEST_ASSERT_EQUAL(0, pair.first.metrics().pending_ack_gaps);
  }
}

void test_DuplicatesAndReorderingDoNotDuplicateMessages() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.duplicate_per_mille = 1000;
  profile.reorder_per_mille = 500;
  profile.jitter = 8ms;
  profile.reorder_delay = 25ms;
  pair.network.SetProfile(0, profile);
  for (int i = 0; i < 30; ++i) {
    pair.first.Write(DataBuffer{static_cast<std::uint8_t>(i)});
    pair.Run(3);
  }
  pair.Run(800);
  TEST_ASSERT_EQUAL(30, pair.received.size());
  std::vector<int> counts(30);
  for (auto const& data : pair.received) {
    ++counts[data.front()];
  }
  TEST_ASSERT_TRUE(
      std::all_of(counts.begin(), counts.end(), [](auto n) { return n == 1; }));
  TEST_ASSERT_TRUE(pair.second.statistics().duplicates > 0);
  TEST_ASSERT_EQUAL(30, pair.first.statistics().delivered);
  TEST_ASSERT_TRUE(pair.network.stats(0).reordered > 0);
}

void test_LateDataIsNotDeliveredToApplication() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.delay = 150ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer(100, 9));
  pair.Run(800);
  TEST_ASSERT_TRUE(pair.received.empty());
  TEST_ASSERT_EQUAL(1, pair.first.statistics().late);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().delivered);
  // Repeated receipts of this one old packet are not new congestion samples.
  TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() == 51200);
  TEST_ASSERT_TRUE(pair.first.metrics().rtt >= 150ms);
  TEST_ASSERT_TRUE(pair.first.metrics().rtt < 200ms);
}

struct IndependentClockPair {
  explicit IndependentClockPair(bool block_reverse = false) {
    forward.delay = 8ms;
    reverse.delay = 32ms;
    reverse.blackhole = block_reverse;
    network.SetProfile(0, forward);
    network.SetProfile(1, reverse);
    first.LinkOut(first_udp);
    second.LinkOut(second_udp);
    received_subscription = second.out_data_event().Subscribe(
        [this](auto const& data) { received.push_back(data); });
  }

  TimePoint FirstNow() const { return network.now() + 30s; }
  TimePoint SecondNow() const { return network.now() + second_clock_epoch; }

  void Run(unsigned milliseconds) {
    for (unsigned i = 0; i < milliseconds; ++i) {
      network.AdvanceTo(network.now() + 1ms);
      for (unsigned pass = 0; pass < 4; ++pass) {
        first_context.Update(FirstNow());
        second_context.Update(SecondNow());
      }
    }
  }

  TestContext first_context;
  TestContext second_context;
  EmulatedDatagramNetwork network{12345};
  std::chrono::seconds second_clock_epoch{37s};
  EmulatedDatagramProfile forward;
  EmulatedDatagramProfile reverse;
  Transport first_udp{first_context, AddressPort{},
                      EmulatedDatagramSocket{network, 0}};
  Transport second_udp{second_context, AddressPort{},
                       EmulatedDatagramSocket{network, 1}};
  AdaptiveDatagramStream first{first_context, Config{},
                               [this] { return FirstNow(); }};
  AdaptiveDatagramStream second{second_context, Pair::PeerConfig(Config{}),
                                [this] { return SecondNow(); }};
  std::vector<DataBuffer> received;
  Subscription received_subscription;
};

void AssertClockCovers(AdaptiveDatagramStream const& stream,
                       std::int64_t true_offset_us) {
  auto const estimate = stream.peer_clock_estimate();
  TEST_ASSERT_TRUE(estimate.has_value());
  auto const bound = estimate->uncertainty.count();
  TEST_ASSERT_TRUE(estimate->offset_us - bound <= true_offset_us);
  TEST_ASSERT_TRUE(true_offset_us <= estimate->offset_us + bound);
  // A 40 ms asymmetric round trip bounds the error by approximately half
  // the round trip. The lower bound rules out a spurious exact estimate.
  TEST_ASSERT_TRUE(estimate->uncertainty >= 10ms);
  TEST_ASSERT_TRUE(estimate->uncertainty <= 25ms);
}

void test_AutoClockDeliversDuringBootstrapAndTracksBothEndsOnOneWayTraffic() {
  IndependentClockPair pair{true};
  pair.first.Write(DataBuffer{1});
  pair.Run(25);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_FALSE(pair.first.peer_clock_estimate().has_value());
  TEST_ASSERT_FALSE(pair.second.peer_clock_estimate().has_value());

  pair.reverse.blackhole = false;
  pair.network.SetProfile(1, pair.reverse);
  pair.Run(1500);
  AssertClockCovers(pair.first, -7'000'000);
  AssertClockCovers(pair.second, 7'000'000);
  pair.first.Write(DataBuffer{2});
  pair.Run(200);
  TEST_ASSERT_EQUAL(2, pair.received.size());
  TEST_ASSERT_TRUE(pair.first.statistics().delivered >= 1);

  // With a measured clock, a definitely expired packet must still be dropped.
  pair.forward.delay = 180ms;
  pair.network.SetProfile(0, pair.forward);
  pair.first.Write(DataBuffer{3});
  pair.Run(300);
  TEST_ASSERT_EQUAL(2, pair.received.size());
}

void test_AutoClockRejectsPriorRouteResponseAndRecalibrates() {
  IndependentClockPair pair;
  pair.first.Write(DataBuffer{1});
  pair.Run(1500);
  AssertClockCovers(pair.first, -7'000'000);

  // Keep the response to the first route change in flight while changing
  // the route again. No response to a new probe can arrive during blackout.
  pair.reverse.delay = 140ms;
  pair.network.SetProfile(1, pair.reverse);
  pair.first.OnPathChanged();
  TEST_ASSERT_FALSE(pair.first.peer_clock_estimate().has_value());
  pair.Run(35);
  pair.reverse.blackhole = true;
  pair.network.SetProfile(1, pair.reverse);
  pair.first.OnPathChanged();
  pair.Run(250);
  TEST_ASSERT_FALSE(pair.first.peer_clock_estimate().has_value());

  pair.reverse.delay = 32ms;
  pair.reverse.blackhole = false;
  pair.network.SetProfile(1, pair.reverse);
  pair.Run(1500);
  AssertClockCovers(pair.first, -7'000'000);
}

void test_AutoClockExpiresWithoutFreshResponseAndRecovers() {
  IndependentClockPair pair;
  pair.Run(1500);
  auto const initial = pair.first.peer_clock_estimate();
  TEST_ASSERT_TRUE(initial.has_value());
  pair.reverse.blackhole = true;
  pair.network.SetProfile(1, pair.reverse);
  pair.Run(3000);
  auto const aging = pair.first.peer_clock_estimate();
  TEST_ASSERT_TRUE(aging.has_value());
  TEST_ASSERT_TRUE(aging->measured_at == initial->measured_at);
  TEST_ASSERT_TRUE(aging->uncertainty > initial->uncertainty);
  pair.Run(17500);
  TEST_ASSERT_FALSE(pair.first.peer_clock_estimate().has_value());

  pair.reverse.blackhole = false;
  pair.network.SetProfile(1, pair.reverse);
  for (unsigned i = 0; i < 5500 && !pair.first.peer_clock_estimate(); ++i) {
    pair.Run(1);
  }
  AssertClockCovers(pair.first, -7'000'000);
  TEST_ASSERT_TRUE(pair.first.peer_clock_estimate()->measured_at > initial->measured_at);
}

void test_AutoClockPreservesTightBoundAcrossQueueingAndRelearnsAfterClockStep() {
  IndependentClockPair pair;
  pair.forward.delay = pair.reverse.delay = 4ms;
  pair.network.SetProfile(0, pair.forward);
  pair.network.SetProfile(1, pair.reverse);
  pair.Run(1500);
  auto const initial = pair.first.peer_clock_estimate();
  TEST_ASSERT_TRUE(initial.has_value());
  TEST_ASSERT_TRUE(initial->uncertainty < 8ms);

  pair.reverse.blackhole = true;
  pair.network.SetProfile(1, pair.reverse);
  pair.Run(7500);
  pair.reverse.blackhole = false;
  pair.forward.delay = 150ms;
  pair.reverse.delay = 1500ms;
  pair.network.SetProfile(0, pair.forward);
  pair.network.SetProfile(1, pair.reverse);
  unsigned replies{};
  constexpr std::uint8_t kClockReplyMethod = 7;
  Subscription observe = pair.first_udp.out_data_event().Subscribe(
      [&](auto const& wire) {
        if (!wire.empty() && wire.front() == kClockReplyMethod) ++replies;
      });
  pair.Run(5000);
  TEST_ASSERT_TRUE(replies > 0);
  auto const age = pair.FirstNow() - initial->measured_at;
  TEST_ASSERT_TRUE(age > 10s && age < 20s);
  auto const queued = pair.first.peer_clock_estimate();
  TEST_ASSERT_TRUE(queued.has_value());
  // The new interval spans the entire previous one. Even allowing drift,
  // a 0.8 s half-RTT should not replace the existing millisecond bound.
  TEST_ASSERT_TRUE(queued->uncertainty < 30ms);
  TEST_ASSERT_INT64_WITHIN(2'000, initial->offset_us, queued->offset_us);
  TEST_ASSERT_INT64_WITHIN(queued->uncertainty.count(), -7'000'000,
                           queued->offset_us);

  pair.second_clock_epoch += 2s;
  pair.forward.delay = pair.reverse.delay = 4ms;
  pair.network.SetProfile(0, pair.forward);
  pair.network.SetProfile(1, pair.reverse);
  auto const step_us = std::chrono::duration_cast<std::chrono::microseconds>(
      pair.FirstNow().time_since_epoch()).count();
  std::uint64_t post_step_token{};
  bool matched_reply{};
  Subscription probes = pair.second_udp.out_data_event().Subscribe(
      [&](DataBuffer wire) {
          auto ar = seri::BinaryArchive<MessageBuffer>{MessageBuffer{wire}, wire.size()};
          MessageId method{};
          adaptive_datagram::ClockProbe probe;
          if (!post_step_token && !ar.Load(method).IsErr() && method == 6 &&
              !ar.Load(probe).IsErr() && probe.sent_at_us > static_cast<std::uint64_t>(step_us)) {
            post_step_token = probe.token;
          }
        });
  Subscription responses = pair.first_udp.out_data_event().Subscribe(
      [&](DataBuffer wire) {
          auto ar = seri::BinaryArchive<MessageBuffer>{MessageBuffer{wire}, wire.size()};
          MessageId method{};
          adaptive_datagram::ClockReply reply;
          if (post_step_token && !ar.Load(method).IsErr() && method == kClockReplyMethod &&
              !ar.Load(reply).IsErr() && reply.probe.token == post_step_token) {
            matched_reply = true;
          }
        });
  for (unsigned i = 0; i < 5500 && !matched_reply; ++i) {
    pair.Run(1);
  }
  TEST_ASSERT_TRUE(post_step_token != 0 && matched_reply);
  auto const corrected = pair.first.peer_clock_estimate();
  TEST_ASSERT_TRUE(corrected.has_value());
  TEST_ASSERT_TRUE(corrected->measured_at > initial->measured_at);
  TEST_ASSERT_TRUE(corrected->uncertainty < 8ms);
  TEST_ASSERT_INT64_WITHIN(corrected->uncertainty.count(), -9'000'000,
                           corrected->offset_us);
}

void test_ClockBoundAllowsOnlyPlausibleNegativeAges() {
  for (auto bound : {Duration{0ms}, Duration{10ms}}) {
    Config config;
    // The clocks are actually equal. Our estimated sender-to-receiver
    // conversion is +15ms, making a 10ms transit appear about 5ms negative.
    config.peer_clock_offset_us = -15000;
    config.peer_clock_uncertainty = bound;
    config.latency_target_percentile = 95;
    Pair pair{config};
    pair.first.Write(DataBuffer{1});
    pair.Run(200);
    bool const plausible = bound != Duration{};
    TEST_ASSERT_EQUAL_UINT32(plausible, pair.received.size());
    TEST_ASSERT_EQUAL_UINT32(!plausible, pair.first.statistics().late);
    TEST_ASSERT_EQUAL_UINT32(plausible, pair.first.metrics().percentile_latency_samples);
  }
}

void test_ClockBoundAllowsBorderlineAgeButNotDefiniteExpiry() {
  Config config;
  config.peer_clock_uncertainty = 10ms;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.delay = 104ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer{1});
  pair.Run(200);
  TEST_ASSERT_EQUAL_UINT32(1, pair.received.size());
  profile.delay = 120ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer{2});
  pair.Run(200);
  TEST_ASSERT_EQUAL_UINT32(1, pair.received.size());
  TEST_ASSERT_EQUAL_UINT32(1, pair.first.statistics().late);
}

void test_ClockBoundRequiresDefiniteReportCoverageAfterDeadline() {
  for (auto bound : {Duration{0ms}, Duration{40ms}}) {
    Config config;
    config.peer_clock_uncertainty = bound;
    Pair pair{config};
    EmulatedDatagramProfile link;
    link.blackhole = true;
    pair.network.SetProfile(0, link);
    pair.first.Write(DataBuffer{1});
    pair.Run(5);
    link.blackhole = false;
    pair.network.SetProfile(0, link);
    pair.first.Write(DataBuffer{2});
    pair.Run(115);
    // Every remaining gap report is lost. The last received report was
    // just past the first packet's nominal 100ms deadline, within 40ms.
    link.blackhole = true;
    pair.network.SetProfile(1, link);
    pair.Run(650);
    TEST_ASSERT_EQUAL_UINT32(1, pair.received.size());
    TEST_ASSERT_EQUAL_UINT32(bound == Duration{}, pair.first.statistics().lost);
    TEST_ASSERT_EQUAL_UINT32(bound != Duration{}, pair.first.statistics().unconfirmed);
  }
}

void test_PercentileAllowsLateTailUpToTheAdvertisedLifetime() {
  Config config;
  config.latency_target_percentile = 95;
  config.min_samples = 1;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.delay = 150ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer{9});
  pair.Run(250);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_EQUAL(1, pair.first.statistics().delivered);
  TEST_ASSERT_TRUE(pair.first.metrics().percentile_latency >= 150ms);
  TEST_ASSERT_TRUE(pair.first.metrics().total_lost_packets == 0);
  profile.delay = config.DatagramLifetime() + 30ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer{10});
  pair.Run(1000);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_EQUAL(1, pair.first.statistics().late);
}

void test_LostFeedbackIsRepeatedWithoutDuplicatingPayload() {
  Config config;
  config.compact_feedback = true;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.blackhole = true;
  pair.network.SetProfile(1, profile);
  pair.first.Write(DataBuffer(100, 10));
  pair.Run(150);
  profile.blackhole = false;
  pair.network.SetProfile(1, profile);
  pair.Run(650);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_EQUAL(1, pair.first.statistics().delivered);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
}

void test_SelectiveAckReturnsCreditWhileTheFirstPacketIsMissing() {
  Config config;
  config.max_in_flight_packets = 2;
  config.compact_feedback = true;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.blackhole = true;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer{0});
  pair.Run(5);
  TEST_ASSERT_EQUAL(1, pair.first.statistics().in_flight);

  profile.blackhole = false;
  pair.network.SetProfile(0, profile);
  for (std::uint8_t value = 1; value <= 4; ++value) {
    pair.first.Write(DataBuffer{value});
    pair.Run(40);
  }
  auto stats = pair.first.statistics();
  TEST_ASSERT_EQUAL(4, pair.received.size());
  TEST_ASSERT_EQUAL(4, stats.delivered);
  TEST_ASSERT_EQUAL(1, stats.in_flight);
  pair.Run(600);
  stats = pair.first.statistics();
  TEST_ASSERT_EQUAL(0, stats.in_flight);
  TEST_ASSERT_EQUAL(1, stats.lost + stats.unconfirmed);
  TEST_ASSERT_EQUAL(4, stats.delivered);
}

void test_ReportedHolesDoNotExhaustSendCreditForTheWholeDeadline() {
  Config config;
  config.latency_target = 10s;
  config.max_in_flight_packets = 32;
  config.initial_rate_bytes_per_second = 900000;
  // Keep pressure on the credit window despite intentional burst loss.
  config.min_rate_bytes_per_second = config.initial_rate_bytes_per_second;
  Pair pair{config};
  EmulatedDatagramProfile link;
  link.delay = 4ms;
  link.burst_every = 5;
  link.burst_length = 2;
  pair.network.SetProfile(0, link);

  pair.Run(600, true, 1);

  TEST_ASSERT_GREATER_THAN(250, pair.received.size());
  TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().unconfirmed);
  TEST_ASSERT_GREATER_THAN(config.max_in_flight_packets,
                           pair.first.statistics().in_flight);
}

void test_WideWindowReturnsEveryCreditAfterLostReports() {
  Config config;
  config.max_in_flight_packets = 8192;
  config.compact_feedback = true;
  config.feedback_timeout = 2s;
  config.initial_rate_bytes_per_second = 2000000;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.blackhole = true;
  pair.network.SetProfile(1, profile);
  for (unsigned i = 0; i < 700; ++i) {
    pair.first.Write(DataBuffer{static_cast<std::uint8_t>(i)});
    pair.Step();
  }
  pair.Run(30);
  TEST_ASSERT_EQUAL(700, pair.first.statistics().in_flight);
  TEST_ASSERT_EQUAL(700, pair.received.size());
  profile.blackhole = false;
  pair.network.SetProfile(1, profile);
  pair.Run(100);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().in_flight);
  TEST_ASSERT_EQUAL(700, pair.first.statistics().delivered);
}

void test_CompactFeedbackPreservesReceiptsAndReducesReverseBytes() {
  Config config;
  config.initial_rate_bytes_per_second = 2000000;
  config.compact_feedback = false;
  Pair dense{config};
  config.compact_feedback = true;
  Pair compact{config};

  for (auto* pair : {&dense, &compact}) {
    pair->Run(2000, true, 2);
    pair->Run(800);
    TEST_ASSERT_EQUAL(1000, pair->received.size());
    TEST_ASSERT_EQUAL(1000, pair->first.statistics().delivered);
    TEST_ASSERT_EQUAL(0, pair->first.statistics().unconfirmed);
    TEST_ASSERT_EQUAL(0, pair->first.statistics().malformed);
  }
  TEST_ASSERT_EQUAL(dense.second.statistics().feedback_sent,
                    compact.second.statistics().feedback_sent);
  TEST_ASSERT_TRUE(compact.network.stats(1).bytes_sent <
                   dense.network.stats(1).bytes_sent);
}

void test_ReceiptPagePackedAndDenseBoundaries() {
  namespace page = adaptive_datagram::receipt_page_internal;
  for (unsigned count : {54U, 55U, 2590U, 2591U, 65535U}) {
    adaptive_datagram::Feedback report;
    report.largest_sequence = count + 17;
    report.range_offset = 0;
    page::Encode(report, DataBuffer(count, 2), count, 16, true);
    TEST_ASSERT_EQUAL(1, report.encoding);
    TEST_ASSERT_EQUAL(count, report.count);
    TEST_ASSERT_EQUAL(count <= 54 ? 1 : (count <= 2590 ? 2 : 4),
                      report.statuses.size());
    DataBuffer decoded;
    TEST_ASSERT_TRUE(page::Decode(report, count, decoded));
    TEST_ASSERT_TRUE(decoded == DataBuffer(count, 2));
  }
  DataBuffer mixed(511);
  for (std::size_t i = 0; i < mixed.size(); ++i) {
    mixed[i] = static_cast<std::uint8_t>(i % 3);
  }
  adaptive_datagram::Feedback report;
  report.largest_sequence = 1200;
  report.range_offset = 16;
  page::Encode(report, mixed, 495, 20, true);
  TEST_ASSERT_EQUAL(0, report.encoding);
  TEST_ASSERT_EQUAL(80, report.count);
  DataBuffer decoded;
  TEST_ASSERT_TRUE(page::Decode(report, mixed.size(), decoded));
  for (std::size_t i = 0; i < decoded.size(); ++i) {
    TEST_ASSERT_EQUAL(mixed[(1184 - i) % mixed.size()], decoded[i]);
  }
}

void test_InvalidReceiptPageIsRejected() {
  namespace page = adaptive_datagram::receipt_page_internal;
  adaptive_datagram::Feedback report;
  report.largest_sequence = 80;
  report.count = 4;
  auto invalid = [&] {
    DataBuffer decoded;
    return !page::Decode(report, 64, decoded);
  };
  report.statuses = {3};
  TEST_ASSERT_TRUE(invalid());  // Reserved dense status.
  report.encoding = 1;
  report.statuses = {255};
  TEST_ASSERT_TRUE(invalid());  // Truncated extension.
  report.statuses = {2};
  TEST_ASSERT_TRUE(invalid());  // Only one of four statuses.
  report.statuses = {18};
  TEST_ASSERT_TRUE(invalid());  // Run extends past the end of the page.
  report.statuses = {14};
  report.range_offset = 61;
  TEST_ASSERT_TRUE(invalid());  // Page begins outside the advertised window.
}

void test_BoundedQueueExpiresBlockedWrites() {
  Config config;
  config.max_queue_packets = 4;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.blocked = true;
  pair.network.SetProfile(0, profile);
  for (int i = 0; i < 10; ++i) {
    pair.first.Write(DataBuffer(100, 11));
  }
  TEST_ASSERT_EQUAL(4, pair.first.statistics().queued);
  TEST_ASSERT_EQUAL(6, pair.first.statistics().rejected);
  pair.Run(800);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().queued);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().in_flight);
  TEST_ASSERT_TRUE(pair.received.empty());
  TEST_ASSERT_EQUAL(4, pair.first.statistics().expired);
  profile.blocked = false;
  pair.network.SetProfile(0, profile);
  pair.Run(20);
  pair.first.Write(DataBuffer(100, 12));
  pair.Run(800);
  TEST_ASSERT_EQUAL(1, pair.received.size());
}

void test_CancelAndUnlinkStopPendingWrites() {
  Pair pair;
  int status = -1;
  auto& write = pair.first.Write(DataBuffer(100, 13));
  Subscription subscription = write.status_event().Subscribe(
      [&](auto s) { status = static_cast<int>(s); });
  write.Stop();
  pair.Run(20);
  TEST_ASSERT_EQUAL(static_cast<int>(WriteAction::Status::kStop), status);
  TEST_ASSERT_TRUE(pair.received.empty());
  auto& next = pair.first.Write(DataBuffer(100, 14));
  int stopped = 0;
  Subscription other = next.status_event().Subscribe([&](auto s) {
    if (s == WriteAction::Status::kStop) {
      ++stopped;
    }
  });
  pair.first.Unlink();
  TEST_ASSERT_EQUAL(1, stopped);
  pair.Run(20);
  TEST_ASSERT_TRUE(pair.received.empty());
}

void test_RateRespondsToCapacityDropAndRecovery() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.bytes_per_second = 120000;
  profile.queue_bytes = 4000;
  pair.network.SetProfile(0, profile);
  pair.Run(5000, true, 8);
  auto const before = pair.first.rate_bytes_per_second();
  profile.bytes_per_second = 18000;
  pair.network.SetProfile(0, profile);
  pair.Run(5000, true, 8);
  auto const constrained = pair.first.rate_bytes_per_second();
  TEST_ASSERT_TRUE(constrained < before);
  TEST_ASSERT_TRUE(pair.first.statistics().lost + pair.first.statistics().late >
                   0);
  TEST_ASSERT_TRUE(pair.network.stats(0).dropped_queue > 0);
  profile.bytes_per_second = 120000;
  pair.network.SetProfile(0, profile);
  pair.Run(5000, true, 8);
  auto const recovery_start = pair.received.size();
  pair.Run(3000, true, 8);
  TEST_ASSERT_TRUE(pair.first.rate_bytes_per_second() > constrained);
  // A recovered 120kB/s path must regain useful capacity, not merely add a few
  // percent to the collapsed allowance. Producer demand is 100kB/s here.
  TEST_ASSERT_TRUE((pair.received.size() - recovery_start) * 800 / 3 >= 70000);
  TEST_ASSERT_TRUE(pair.first.statistics().queued <= 128);
  TEST_ASSERT_TRUE(pair.first.statistics().in_flight <= 512);
  TEST_ASSERT_EQUAL(0, pair.context.sched.overflow_counter());
}

void test_SustainedOverloadConvergesToTheLossTarget() {
  Config config;
  config.control_latency = false;
  config.latency_target = 2s;
  config.initial_rate_bytes_per_second = 300000;
  config.max_queue_packets = 16;
  Pair pair{config};
  EmulatedDatagramProfile link;
  link.bytes_per_second = 100000;
  link.queue_bytes = 4800;
  pair.network.SetProfile(0, link);

  auto run = [&](unsigned duration_ms, std::uint8_t marker) {
    std::size_t admitted = 0;
    for (unsigned ms = 0; ms < duration_ms; ++ms) {
      if (pair.first.stream_info().is_writable) {
        pair.first.Write(DataBuffer(800, marker));
        ++admitted;
      }
      pair.Step();
    }
    return admitted;
  };
  run(110000, 1);
  auto const measured = run(8000, 2);
  pair.Run(3000);
  auto const delivered = static_cast<std::size_t>(std::count_if(
      pair.received.begin(), pair.received.end(), [](auto const& payload) {
        return payload.front() == 2;
      }));

  TEST_ASSERT_TRUE(pair.network.stats(0).dropped_queue > 0);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT64(65000, delivered * 800 / 8);
  TEST_ASSERT_TRUE(delivered <= measured);
  TEST_ASSERT_LESS_OR_EQUAL_UINT64(measured * config.max_loss_per_mille,
                                   (measured - delivered) * 1000);
}

void test_RejectsOversizeAndMalformedWireData() {
  Pair pair;
  pair.first.Write(DataBuffer(2000, 1));
  TEST_ASSERT_EQUAL(1, pair.first.statistics().rejected);
  pair.first_udp.Write(DataBuffer{255});
  pair.Run(40);
  TEST_ASSERT_EQUAL(1, pair.second.statistics().malformed);
  TEST_ASSERT_TRUE(pair.received.empty());
}

void test_SeededRandomLossAndJitterHaveExactOutcomeAccounting() {
  Config config;
  // Retain enough rate to transmit the entire fixed workload before expiry.
  config.min_rate_bytes_per_second = config.initial_rate_bytes_per_second;
  Pair pair{config};
  EmulatedDatagramProfile profile;
  profile.loss_per_mille = 150;
  profile.jitter = 8ms;
  profile.reorder_per_mille = 100;
  profile.reorder_delay = 20ms;
  pair.network.SetProfile(0, profile);
  profile.loss_per_mille = 300;
  pair.network.SetProfile(1, profile);
  for (int i = 0; i < 100; ++i) {
    pair.first.Write(DataBuffer(100, static_cast<std::uint8_t>(i)));
    pair.Run(8);
  }
  pair.Run(900);
  auto const stats = pair.first.statistics();
  TEST_ASSERT_TRUE(pair.network.stats(0).dropped_random > 0);
  TEST_ASSERT_TRUE(pair.network.stats(1).dropped_random > 0);
  TEST_ASSERT_EQUAL(100, stats.sent);
  TEST_ASSERT_EQUAL(stats.sent, stats.delivered + stats.lost + stats.late +
                                    stats.unconfirmed);
  TEST_ASSERT_EQUAL(pair.received.size(), stats.delivered);
  TEST_ASSERT_EQUAL(0, stats.in_flight);
}

void test_DeliveryCallbackCanUnlink() {
  Pair pair;
  int outcomes = 0;
  Subscription subscription =
      pair.first.delivery_event().Subscribe([&](auto const&) {
        ++outcomes;
        pair.first.Unlink();
      });
  pair.first.Write(DataBuffer(100, 20));
  pair.Run(800);
  TEST_ASSERT_EQUAL(1, outcomes);
  TEST_ASSERT_FALSE(pair.first.stream_info().is_writable);
}

void test_BidirectionalLowRateDoesNotStarvePayload() {
  Config config;
  config.initial_rate_bytes_per_second = 3000;
  Pair pair{config};
  int reverse_received = 0;
  Subscription subscription = pair.first.out_data_event().Subscribe(
      [&](auto const&) { ++reverse_received; });
  for (int i = 0; i < 12; ++i) {
    pair.first.Write(DataBuffer(50, 21));
    pair.second.Write(DataBuffer(50, 22));
    pair.Run(100);
  }
  pair.Run(800);
  TEST_ASSERT_TRUE(pair.received.size() >= 8);
  TEST_ASSERT_TRUE(reverse_received >= 8);
}

void test_RejectedActionCanBeDestroyedBeforeSchedulerRuns() {
  TestContext context;
  {
    Config config;
    config.max_loss_per_mille = 1001;
    AdaptiveDatagramStream stream{context, config};
    TEST_ASSERT_FALSE(stream.valid());
    stream.Write(DataBuffer(1, 23));
  }
  context.Update();
  TEST_ASSERT_EQUAL(0, context.sched.overflow_counter());
}

void test_RejectedCallbackMayDestroyItsStream() {
  TestContext context;
  auto stream = std::make_unique<AdaptiveDatagramStream>(context, Config{});
  auto& rejected = stream->Write(DataBuffer(1, 24));
  Subscription subscription =
      rejected.status_event().Subscribe([&](auto) { stream.reset(); });
  context.Update();
  TEST_ASSERT_TRUE(stream == nullptr);
  context.Update();
}

void test_DelaySpikeDoesNotPreventRecoveryProbes() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.delay = 150ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer(100, 25));
  pair.Run(250);
  TEST_ASSERT_TRUE(pair.first.metrics().latest_latency > 100ms);
  profile.delay = 10ms;
  pair.network.SetProfile(0, profile);
  pair.first.Write(DataBuffer(100, 26));
  pair.Run(800);
  TEST_ASSERT_EQUAL(1, pair.received.size());
  TEST_ASSERT_EQUAL(26, pair.received.front().front());
}

void test_CancelledMessageIdsDoNotEvictWireReceipts() {
  Pair pair;
  EmulatedDatagramProfile profile;
  profile.blackhole = true;
  pair.network.SetProfile(1, profile);
  pair.first.Write(DataBuffer(100, 27));
  pair.Run(40);
  for (int batch = 0; batch < 10; ++batch) {
    for (int i = 0; i < 100; ++i) {
      pair.first.Write(DataBuffer(1, 0)).Stop();
    }
    pair.Run(2);
  }
  pair.first.Write(DataBuffer(100, 28));
  pair.Run(40);
  profile.blackhole = false;
  pair.network.SetProfile(1, profile);
  pair.Run(800);
  TEST_ASSERT_EQUAL(2, pair.received.size());
  TEST_ASSERT_EQUAL(2, pair.first.statistics().delivered);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().lost);
  TEST_ASSERT_EQUAL(0, pair.first.statistics().unconfirmed);
}

void test_DefaultClockUsesSchedulerEpoch() {
  TestContext context;
  EmulatedDatagramNetwork network;
  Transport udp{context, AddressPort{}, EmulatedDatagramSocket{network, 0}};
  AdaptiveDatagramStream stream{context, Config{}};
  stream.LinkOut(udp);
  auto const before = Now();
  auto const next = context.Update(before);
  TEST_ASSERT_TRUE(next > before);
}

void test_DeliveryCallbackMayDestroyItsStream() {
  Pair pair;
  Config config;
  config.session_id = 7;
  auto stream = std::make_unique<AdaptiveDatagramStream>(
      pair.context, config, [&] { return pair.network.now(); });
  stream->LinkOut(pair.first_udp);
  int outcomes = 0;
  Subscription subscription =
      stream->delivery_event().Subscribe([&](auto const&) {
        ++outcomes;
        stream.reset();
      });
  stream->Write(DataBuffer(100, 29));
  pair.Run(800);
  TEST_ASSERT_EQUAL(1, outcomes);
  TEST_ASSERT_TRUE(stream == nullptr);
}
void test_P2pAdaptiveRequiresAnActualLinkedUdpEndpoint() {
  P2pStream::SendPathTransportView path;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.aggregated.link_state = LinkState::kLinked;
  path.aggregated.is_reliable = false;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.linked_udp_endpoint = true;
  TEST_ASSERT_TRUE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.aggregated.link_state = LinkState::kUnlinked;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.aggregated.link_state = LinkState::kLinkError;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
}

void test_P2pAdaptiveRejectsTcpAndMixedRouteFailover() {
  P2pStream::SendPathTransportView path;
  path.aggregated.link_state = LinkState::kLinked;
  path.aggregated.is_reliable = true;
  path.linked_tcp_endpoint = true;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  // Mixed paths report is_reliable=false, so that flag alone is insufficient.
  path.aggregated.is_reliable = false;
  path.linked_udp_endpoint = true;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.linked_tcp_endpoint = false;
  TEST_ASSERT_TRUE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
  path.aggregated.is_reliable = true;
  TEST_ASSERT_FALSE(P2pAdaptiveDatagramStream::IsSupportedSendPath(path));
}
struct HeldDatagramStream final : ByteIStream {
  struct HeldWrite final : WriteAction {
    explicit HeldWrite(AeContext const& context) : WriteAction{context} {}
    void Complete(Status status) {
      if (!is_finished()) {
        SetStatus(status);
      }
    }
    void Stop() noexcept override {
      ++stop_count;
      Complete(Status::kStop);
    }
    unsigned stop_count{};
  };

  HeldDatagramStream(TestContext& context, TimePoint& now)
      : context{&context}, now{&now}, updated{context}, output{context} {}
  WriteAction& Write(DataBuffer&& data) override {
    submissions.push_back(*now);
    wire_sizes.push_back(data.size());
    writes.push_back(std::make_unique<HeldWrite>(*context));
    return *writes.back();
  }
  StreamInfo stream_info() const override {
    return StreamInfo{1200, 1200, false, link_state, writable};
  }
  StreamUpdateEvent const& stream_update_event() override { return updated; }
  OutDataEvent const& out_data_event() override { return output; }
  void Restream() override {}

  TestContext* context;
  TimePoint* now;
  StreamUpdateEvent updated;
  OutDataEvent output;
  std::vector<std::unique_ptr<HeldWrite>> writes;
  std::vector<TimePoint> submissions;
  std::vector<std::size_t> wire_sizes;
  LinkState link_state{LinkState::kLinked};
  bool writable{true};
};

struct HeldWriteFixture {
  explicit HeldWriteFixture(Config config)
      : lower{context, now},
        stream{context, KnownClock(config), [this] { return now; }} {
    stream.LinkOut(lower);
  }
  void Advance(Duration duration = 1ms) {
    now += duration;
    for (int i = 0; i < 4; ++i) {
      context.Update(now);
    }
  }
  static Config ConfigFor() {
    Config config;
    config.latency_target = 1s;
    config.initial_rate_bytes_per_second = 1000000;
    config.min_rate_bytes_per_second = 1000000;
    config.max_rate_bytes_per_second = 1000000;
    return config;
  }
  TestContext context;
  TimePoint now{TimePoint{} + 1s};
  HeldDatagramStream lower;
  AdaptiveDatagramStream stream;
};

void test_WritabilityUpdatesPreserveCongestionState() {
  Config config;
  HeldWriteFixture fixture{config};
  fixture.stream.Write(DataBuffer(100, 7));
  fixture.Advance();
  fixture.lower.writes.front()->Complete(WriteAction::Status::kSuccess);
  fixture.Advance(700ms);
  auto const reduced = fixture.stream.rate_bytes_per_second();
  TEST_ASSERT_LESS_THAN(config.initial_rate_bytes_per_second, reduced);

  fixture.lower.writable = false;
  fixture.lower.updated.Emit();
  fixture.lower.writable = true;
  fixture.lower.updated.Emit();
  TEST_ASSERT_EQUAL(reduced, fixture.stream.rate_bytes_per_second());

  fixture.lower.link_state = LinkState::kLinkError;
  fixture.lower.updated.Emit();
  fixture.lower.link_state = LinkState::kLinked;
  fixture.lower.updated.Emit();
  TEST_ASSERT_EQUAL(config.initial_rate_bytes_per_second,
                    fixture.stream.rate_bytes_per_second());
}

void test_BoundedLocalWritesReleaseCreditOnEachTerminal() {
  auto const limit = udp_send_experiment::ActiveLimit();
  HeldWriteFixture fixture{HeldWriteFixture::ConfigFor()};
  std::vector<std::size_t> completed;
  MultiSubscription subs;
  for (std::size_t i = 0; i < limit + 2; ++i) {
    auto& app_write =
        fixture.stream.Write(DataBuffer(100, static_cast<std::uint8_t>(i)));
    subs += app_write.status_event().Subscribe([&, i](WriteAction::Status s) {
      if (s == WriteAction::Status::kSuccess) completed.push_back(i);
    });
    fixture.Advance();
  }
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == limit);
  TEST_ASSERT_TRUE(fixture.stream.statistics().queued == 2);
  TEST_ASSERT_TRUE(completed.empty());
  fixture.lower.writes.back()->Complete(WriteAction::Status::kSuccess);
  fixture.Advance();
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == limit + 1);
  TEST_ASSERT_TRUE(completed.size() == 1 && completed.front() == limit - 1);
  // No end-to-end feedback has been sent; local credit and ACK credit differ.
  TEST_ASSERT_TRUE(fixture.stream.statistics().in_flight == limit + 1);
  auto const next = limit == 1 ? 1 : 0;
  fixture.lower.writes[next]->Complete(WriteAction::Status::kSuccess);
  fixture.Advance();
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == limit + 2);
  for (auto& write : fixture.lower.writes)
    write->Complete(WriteAction::Status::kSuccess);
  TEST_ASSERT_TRUE(completed.size() == limit + 2);
  TEST_ASSERT_TRUE(fixture.stream.statistics().sent == limit + 2);
}

void test_SlotWindowPreservesPacingAndUnlink() {
  auto config = HeldWriteFixture::ConfigFor();
  config.min_rate_bytes_per_second = config.initial_rate_bytes_per_second =
      config.max_rate_bytes_per_second = 10000;
  HeldWriteFixture fixture{config};
  auto const limit = udp_send_experiment::ActiveLimit();
  for (std::size_t i = 0; i < limit + 1; ++i)
    fixture.stream.Write(DataBuffer(100, 1));
  fixture.Advance(Duration{0});
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == 1);
  auto const gap = std::chrono::microseconds{
      static_cast<std::int64_t>(fixture.lower.wire_sizes[0] * 100)};
  fixture.Advance(Duration{gap} - Duration{1});
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == 1);
  fixture.Advance(Duration{1});
  TEST_ASSERT_TRUE(fixture.lower.writes.size() == (limit == 1 ? 1u : 2u));
  fixture.stream.Unlink();
  for (auto const& write : fixture.lower.writes)
    TEST_ASSERT_TRUE(write->stop_count == 1);
}

}  // namespace ae::test_adaptive_stream

int test_adaptive_stream() {
  using namespace ae::test_adaptive_stream;  // NOLINT: Unity suite entry.
  UNITY_BEGIN();
  RUN_TEST(test_BoundedLocalWritesReleaseCreditOnEachTerminal);
  RUN_TEST(test_WritabilityUpdatesPreserveCongestionState);
  RUN_TEST(test_SlotWindowPreservesPacingAndUnlink);
  RUN_TEST(
      test_ProductionUdpTransportWithEmulatedSocketDeliversAndAcknowledges);
  RUN_TEST(test_PacingKeepsItsRateWithMillisecondSchedulerUpdates);
  RUN_TEST(test_P2pAdaptiveRequiresAnActualLinkedUdpEndpoint);
  RUN_TEST(test_P2pAdaptiveRejectsTcpAndMixedRouteFailover);
  RUN_TEST(test_LocalSuccessDoesNotHideNetworkLoss);
  RUN_TEST(test_ReceiveGapReducesRateBeforeDatagramDeadline);
  RUN_TEST(test_IdleStreamStartsAndResumesAtItsPreviousRate);
  RUN_TEST(test_DuplicatesAndReorderingDoNotDuplicateMessages);
  RUN_TEST(test_LateDataIsNotDeliveredToApplication);
  RUN_TEST(test_AutoClockDeliversDuringBootstrapAndTracksBothEndsOnOneWayTraffic);
  RUN_TEST(test_AutoClockRejectsPriorRouteResponseAndRecalibrates);
  RUN_TEST(test_AutoClockExpiresWithoutFreshResponseAndRecovers);
  RUN_TEST(test_AutoClockPreservesTightBoundAcrossQueueingAndRelearnsAfterClockStep);
  RUN_TEST(test_ClockBoundAllowsOnlyPlausibleNegativeAges);
  RUN_TEST(test_ClockBoundAllowsBorderlineAgeButNotDefiniteExpiry);
  RUN_TEST(test_ClockBoundRequiresDefiniteReportCoverageAfterDeadline);
  RUN_TEST(test_PercentileAllowsLateTailUpToTheAdvertisedLifetime);
  RUN_TEST(test_LostFeedbackIsRepeatedWithoutDuplicatingPayload);
  RUN_TEST(test_SelectiveAckReturnsCreditWhileTheFirstPacketIsMissing);
  RUN_TEST(test_ReportedHolesDoNotExhaustSendCreditForTheWholeDeadline);
  RUN_TEST(test_WideWindowReturnsEveryCreditAfterLostReports);
  RUN_TEST(test_CompactFeedbackPreservesReceiptsAndReducesReverseBytes);
  RUN_TEST(test_ReceiptPagePackedAndDenseBoundaries);
  RUN_TEST(test_InvalidReceiptPageIsRejected);
  RUN_TEST(test_BoundedQueueExpiresBlockedWrites);
  RUN_TEST(test_CancelAndUnlinkStopPendingWrites);
  RUN_TEST(test_RateRespondsToCapacityDropAndRecovery);
  RUN_TEST(test_SustainedOverloadConvergesToTheLossTarget);
  RUN_TEST(test_RejectsOversizeAndMalformedWireData);
  RUN_TEST(test_SeededRandomLossAndJitterHaveExactOutcomeAccounting);
  RUN_TEST(test_DeliveryCallbackCanUnlink);
  RUN_TEST(test_BidirectionalLowRateDoesNotStarvePayload);
  RUN_TEST(test_RejectedActionCanBeDestroyedBeforeSchedulerRuns);
  RUN_TEST(test_RejectedCallbackMayDestroyItsStream);
  RUN_TEST(test_DelaySpikeDoesNotPreventRecoveryProbes);
  RUN_TEST(test_CancelledMessageIdsDoNotEvictWireReceipts);
  RUN_TEST(test_DefaultClockUsesSchedulerEpoch);
  RUN_TEST(test_DeliveryCallbackMayDestroyItsStream);
  return UNITY_END();
}
