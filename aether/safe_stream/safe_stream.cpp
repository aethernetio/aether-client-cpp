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

#include "aether/safe_stream/safe_stream.h"
#include "aether/errors.h"

#include <algorithm>
#include <stdexcept>

namespace ae {

SafeStreamConfig SafeStreamConfig::ForAdaptiveTransport(
    Duration latency_target, std::uint64_t max_rate_bytes_per_second,
    std::size_t max_packet_size) {
  return ForP2pTransport(latency_target, max_rate_bytes_per_second,
                         max_packet_size);
}

SafeStreamConfig SafeStreamConfig::ForP2pTransport(
    Duration latency_target, std::uint64_t max_rate_bytes_per_second,
    std::size_t max_packet_size) {
  if (latency_target <= Duration::zero() || max_rate_bytes_per_second == 0 ||
      max_packet_size == 0 || max_packet_size > kSafeStreamMaxWindow) {
    Raise<std::invalid_argument>("Invalid SafeStream transport configuration");
  }
  // The delay target is one way. Allow a round trip of outstanding data and
  // keep the allocation bounded by the protocol's offset window.
  auto const horizon = 2 * std::clamp(latency_target, Duration{25ms},
                                       Duration{2s}).count();
  constexpr auto kBytesPerWindow = std::uint64_t{kSafeStreamMaxWindow};
  constexpr auto kMicrosPerSecond = std::uint64_t{1000000};
  auto const rate = std::min(max_rate_bytes_per_second,
                             kBytesPerWindow * kMicrosPerSecond /
                                 static_cast<std::uint64_t>(horizon));
  auto const calculated = static_cast<std::size_t>(
      rate * static_cast<std::uint64_t>(horizon) / kMicrosPerSecond);
  auto const window = std::max({AE_SAFE_STREAM_CAPACITY / 2 - std::size_t{1},
                                max_packet_size, calculated});
  auto const ack_timeout = std::clamp(latency_target, Duration{50ms},
                                      Duration{1s});
  return SafeStreamConfig{
      .window_size = window,
      .max_packet_size = max_packet_size,
      .max_repeat_count = 30,
      .wait_ack_timeout = ack_timeout,
      .send_ack_timeout =
          std::clamp(latency_target / 16, Duration{1ms}, Duration{5ms}),
      .send_repeat_timeout =
          std::clamp(latency_target / 10, Duration{2ms}, Duration{20ms}),
      .wait_for_writable_transport = true,
      .minimum_ack_timeout = ack_timeout,
      .ack_batch_bytes = 16 * 1024,
      .buffer_capacity = 2 * window + 2,
#if defined(_WIN32)
      .max_pending_writes = std::max<std::size_t>(1, AE_EVENTS_MAX_COUNT / 4),
#else
      .max_pending_writes = std::max<std::size_t>(1, AE_EVENTS_MAX_COUNT / 8),
#endif
      .preserve_on_retry_limit = true,
  };
}

std::size_t SafeStreamConfig::CheckedBufferCapacity() const {
  if (window_size == 0 || window_size >= buffer_capacity / 2) {
    Raise<std::invalid_argument>(
        "SafeStream window must be smaller than half the buffer");
  }
  if (window_size > kSafeStreamMaxWindow) {
    Raise<std::invalid_argument>("SafeStream window exceeds the wire limit");
  }
  if (max_packet_size >= buffer_capacity) {
    Raise<std::invalid_argument>("SafeStream packet must fit in the buffer");
  }
  return buffer_capacity;
}

SafeStream::SafeStream(AeContext const& ae_context, SafeStreamConfig config)
    : ByteStream{ae_context},
      ae_context_{ae_context},
      config_{config},
      protocol_context_(ae_context_),
      api_server_{*this},
      api_client_{},
      sender_{ae_context_, *this, config_},
      receiver_{ae_context_, *this, config_},
      stream_info_{config_.max_packet_size, config_.max_packet_size, false,
                   LinkState::kUnlinked, false} {}

SafeStream::~SafeStream() = default;

}  // namespace ae
