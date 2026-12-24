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

#ifndef AETHER_AE_ACTIONS_PING_H_
#define AETHER_AE_ACTIONS_PING_H_

#include "aether/config.h"

#if AE_ENABLE_PING

#  include <cstdint>
#  include <functional>
#  include <variant>

#  include "aether-miscpp/types/result.h"

#  include "aether/ae_context.h"
#  include "aether/api_protocol/api_protocol.h"
#  include "aether/clock.h"
#  include "aether/common.h"
#  include "aether/events/events.h"
#  include "aether/tasks/details/task_subsctiption.h"
#  include "aether/types/server_id.h"

namespace ae {
class Channel;
class CloudServerConnection;
class ClientApiSafe;
class ClientServerConnection;

class Ping {
 public:
  struct LateDuration {
    Duration duration;
  };
  using PingResult = std::variant<Ok<Duration>, LateDuration, Error<int>>;
  using ResultEvent = Event<void(PingResult const&)>;
  using AckEvent = Event<void(std::uint64_t)>;
  using Sender = std::function<bool(std::uint64_t, Duration, Duration)>;

  Ping(AeContext const& ae_context,
       CloudServerConnection& cloud_server_connection, Duration next_ping_hint,
       Duration rx_window, Duration timeout);

  // Same request lifecycle for a transport supplying authenticated Ping/Ack.
  // ack_on_scheduler requires Ack emission on this context's scheduler.
  Ping(AeContext const&, AckEvent const&, Sender, Duration interval,
       Duration rx_window, Duration timeout, bool ack_on_scheduler = false);

  ~Ping();

  AE_CLASS_NO_COPY_MOVE(Ping);

  ResultEvent const& result_event() const;

  void Start(TimePoint current_time);
  // Renew an unanswered cloud probe without extending its original deadline.
  bool RetryCloudProbe(TimePoint current_time);

  bool IsPending() const noexcept { return state_ == RequestState::kPending; }

  bool IsAwaitingLateResponse() const noexcept {
    return state_ == RequestState::kTimedOut;
  }

  TimePoint send_time() const noexcept { return request_start_; }
  TimePoint pong_time() const noexcept { return pong_receive_time_; }
  Duration interval() const noexcept { return next_ping_hint_; }
  Duration rx_window() const noexcept { return rx_window_; }
  std::uint64_t context_id() const noexcept { return context_id_; }

 private:
  friend struct PingTestAccess;
  void ArmResponse(AckEvent const&, TimePoint current_time);
  void SendCloudProbe(ClientServerConnection& connection);
  void PingResponse(std::uint64_t request_id);
  void PingResponseImpl(std::uint64_t request_id);
  void PingResponseError(std::uint64_t request_id, std::int32_t error_code);
  void PingResponseTimeout(std::uint64_t request_id);
  void ResetRequestSubscriptions();
  void EmitWriteFailureFromWriteCallback();

  enum class RequestState : char {
    kCreated,
    kPending,
    kTimedOut,
    kFinished,
  };

  AeContext ae_context_;
  CloudServerConnection* cloud_server_connection_;
  AckEvent const* acknowledgements_{};
  Sender sender_;
  bool ack_on_scheduler_{};
  Duration next_ping_hint_;
  Duration rx_window_;
  Duration timeout_;
  ServerId server_id_;
  std::uint64_t context_id_;

  TimePoint request_start_;
  TimePoint request_deadline_;
  TimePoint pong_receive_time_;
  Subscription wait_result_sub_;
  TaskSubscription timeout_sub_;
  Subscription write_sub_;
  TaskSubscription ack_dispatch_sub_;
  TaskSubscription write_fail_dispatch_sub_;

  ResultEvent result_event_;
  RequestState state_{RequestState::kCreated};
};
}  // namespace ae
#endif  // AE_ENABLE_PING
#endif  // AETHER_AE_ACTIONS_PING_H_
