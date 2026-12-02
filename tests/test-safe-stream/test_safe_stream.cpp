/*
 * Copyright 2024 Aethernet Inc.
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
#include <utility>

#include "aether/ae_context.h"
#include "aether/api_protocol/details/packet_reader.h"

#include "aether/safe_stream/safe_stream.h"

#include "tests/test-safe-stream/stream-test-ctx.h"
#include "tests/test-stream/mock_read_stream.h"
#include "tests/test-stream/mock_write_stream.h"
#include "tests/test-stream/to_data_buffer.h"

namespace ae::test_safe_stream {
constexpr auto config = SafeStreamConfig{
    .window_size = 1024,
    .max_packet_size = 200,
    .max_repeat_count = 3,
    .wait_ack_timeout = std::chrono::milliseconds{50},
    .send_ack_timeout = std::chrono::milliseconds{0},
    .send_repeat_timeout = std::chrono::milliseconds{10},
    .buffer_capacity = 3 * 1024,
};

constexpr char _100_bytes_data[] =
    "The quick brown fox jumps over the lazy dog. Pack my box with five dozen "
    "liquor jugs. How vexing...";

constexpr char _200_bytes_data[] =
    "This is a precisely two hundred byte long string created for testing "
    "purposes. It contains random words and phrases to fill up space. The goal "
    "is to reach exactly two hundred bytes without using lore";

void test_SafeStreamWriteFewData() {
  auto epoch = TimePoint::clock::now();

  TestContext ctx;

  auto received_packet = DataBuffer{};

  auto read_stream = MockReadStream{ctx};
  auto write_stream = MockWriteStream{ctx, std::size_t{120}};

  auto safe_stream = SafeStream{ctx, config};
  MultiSubscription subscriptions;

  Tie(read_stream, safe_stream, write_stream);

  subscriptions += write_stream.on_write_event().Subscribe(
      [&](DataBuffer& data) { write_stream.WriteOut(data); });

  subscriptions += read_stream.out_data_event().Subscribe([&](auto data) {
    received_packet.insert(std::end(received_packet), std::begin(data),
                           std::end(data));
  });

  safe_stream.Write(ToDataBuffer(_100_bytes_data));

  for (auto i = 0; (i < 10) && received_packet.empty(); ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{1});
  }

  TEST_ASSERT_EQUAL(sizeof(_100_bytes_data), received_packet.size());

  received_packet.clear();

  safe_stream.Write(ToDataBuffer(_200_bytes_data));

  for (auto i = 0;
       (i < 10) && (received_packet.size() < sizeof(_200_bytes_data)); ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{1});
  }
  TEST_ASSERT_EQUAL(sizeof(_200_bytes_data), received_packet.size());
}

void test_SafeStreamPacketLoss() {
  auto epoch = TimePoint::clock::now();

  TestContext ctx;

  auto received_packet = DataBuffer{};
  auto send_packet_dropped = false;

  auto read_stream = MockReadStream{ctx};
  auto write_stream = MockWriteStream{ctx, std::size_t{120}};

  auto safe_stream = SafeStream{ctx, config};
  MultiSubscription subscriptions;
  Tie(read_stream, safe_stream, write_stream);

  // loop data to itself
  subscriptions +=
      write_stream.on_write_event().Subscribe([&](DataBuffer& data) {
        if (!send_packet_dropped) {
          // The first write starts the session. Drop it before any ACK exists.
          send_packet_dropped = true;
          return;
        }
        write_stream.WriteOut(data);
      });

  subscriptions += read_stream.out_data_event().Subscribe([&](auto data) {
    received_packet.insert(std::end(received_packet), std::begin(data),
                           std::end(data));
  });

  safe_stream.Write(ToDataBuffer(_100_bytes_data));

  for (auto i = 0; (i < 10) && received_packet.empty(); ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{10});
  }

  TEST_ASSERT_TRUE(send_packet_dropped);
  TEST_ASSERT_EQUAL(sizeof(_100_bytes_data), received_packet.size());

  received_packet.clear();

  safe_stream.Write(ToDataBuffer(_200_bytes_data));

  for (auto i = 0;
       (i < 10) && (received_packet.size() < sizeof(_200_bytes_data)); ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{10});
  }
  TEST_ASSERT_EQUAL(sizeof(_200_bytes_data), received_packet.size());
}

void test_SafeStreamStopBeforeTransmission() {
  TestContext ctx;
  auto write_stream = MockWriteStream{ctx, std::size_t{120}};
  auto safe_stream = SafeStream{ctx, config};
  bool stopped = false;
  bool transmitted = false;

  safe_stream.LinkOut(write_stream);
  Subscription write_subscription = write_stream.on_write_event().Subscribe(
      [&](auto const&) { transmitted = true; });

  auto& action = safe_stream.Write(ToDataBuffer(_100_bytes_data));
  Subscription status_subscription = action.status_event().Subscribe(
      [&](auto status) { stopped = status == WriteAction::Status::kStop; });
  action.Stop();

  ctx.Update(Now());

  TEST_ASSERT_TRUE(stopped);
  TEST_ASSERT_FALSE(transmitted);
}

void test_SafeStreamWaitsForCarrierBackpressure() {
  TestContext ctx;
  MockWriteStream carrier{ctx, 120};
  carrier.SetWritable(false);
  SafeStream safe{ctx, config};
  safe.LinkOut(carrier);
  unsigned writes{};
  Subscription sent =
      carrier.on_write_event().Subscribe([&](auto const&) { ++writes; });
  safe.Write(ToDataBuffer(_100_bytes_data));
  auto epoch = Now();
  for (unsigned i = 0; i < 10; ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{1});
  }
  TEST_ASSERT_EQUAL_UINT(0, writes);
  carrier.SetWritable(true);
  for (unsigned i = 0; i < 10 && writes == 0; ++i) {
    ctx.Update(epoch += std::chrono::milliseconds{1});
  }
  TEST_ASSERT_TRUE(writes > 0);
}

void test_SafeStreamLargeChunksFitCarrierBeforeFirstAck() {
  constexpr std::size_t kCarrierBudget = 3741;
  TestContext ctx;
  MockWriteStream carrier{ctx, kCarrierBudget};
  auto large_config = config;
  large_config.window_size = 24 * 1024;
  large_config.max_packet_size = 20 * 1024;
  large_config.buffer_capacity = 64 * 1024;
  SafeStream safe{ctx, large_config};
  safe.LinkOut(carrier);

  unsigned writes{};
  std::size_t largest{};
  Subscription sent = carrier.on_write_event().Subscribe(
      [&](auto const& packet) {
        ++writes;
        largest = std::max(largest, packet.size());
      });
  // Hold back all ACKs so both the offset and the payload length use
  // their extended wire encodings in the fourth chunk.
  safe.Write(DataBuffer(large_config.max_packet_size, 42));
  auto epoch = Now();
  for (unsigned i = 0; i < 20 && writes < 4; ++i) {
    ctx.Update(epoch += 1ms);
  }
  TEST_ASSERT_GREATER_OR_EQUAL_UINT(4, writes);
  TEST_ASSERT_LESS_OR_EQUAL_UINT(kCarrierBudget, largest);
}

void test_AdaptiveSafeStreamRestoresWriteCreditAfterSingleByteAck() {
  TestContext ctx;
  MockWriteStream carrier{ctx, 120};
  auto config = SafeStreamConfig::ForAdaptiveTransport(200ms, 2000000, 128);
  TEST_ASSERT_EQUAL_UINT(800000, config.window_size);
  config.max_pending_writes = 1;
  SafeStream safe{ctx, config};
  safe.LinkOut(carrier);
  Subscription echo = carrier.on_write_event().Subscribe(
      [&](DataBuffer& data) { carrier.WriteOut(data); });
  DataBuffer received;
  Subscription data = safe.out_data_event().Subscribe(
      [&](DataBuffer const& bytes) { received = bytes; });
  TEST_ASSERT_TRUE(safe.stream_info().is_writable);
  bool acknowledged{};
  auto& action = safe.Write({37});
  Subscription status = action.status_event().Subscribe([&](auto result) {
    acknowledged = result == WriteAction::Status::kSuccess;
  });
  TEST_ASSERT_FALSE(safe.stream_info().is_writable);
  auto time = Now();
  for (unsigned i = 0; i != 32 && !acknowledged; ++i) {
    ctx.Update(time += 1ms);
  }
  TEST_ASSERT_TRUE(acknowledged);
  TEST_ASSERT_TRUE(safe.stream_info().is_writable);
  TEST_ASSERT_EQUAL_UINT(1, received.size());
  TEST_ASSERT_EQUAL_UINT(37, received.front());
}

}  // namespace ae::test_safe_stream

int test_safe_stream() {
  UNITY_BEGIN();
  RUN_TEST(ae::test_safe_stream::test_SafeStreamWriteFewData);
  RUN_TEST(ae::test_safe_stream::test_SafeStreamPacketLoss);
  RUN_TEST(ae::test_safe_stream::test_SafeStreamStopBeforeTransmission);
  RUN_TEST(ae::test_safe_stream::test_SafeStreamWaitsForCarrierBackpressure);
  RUN_TEST(ae::test_safe_stream::test_SafeStreamLargeChunksFitCarrierBeforeFirstAck);
  RUN_TEST(ae::test_safe_stream::
               test_AdaptiveSafeStreamRestoresWriteCreditAfterSingleByteAck);
  return UNITY_END();
}
