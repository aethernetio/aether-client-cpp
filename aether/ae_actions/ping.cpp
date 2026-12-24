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

#include "aether/ae_actions/ping.h"
#if AE_ENABLE_PING

#  include <atomic>
#  include <cassert>
#  include <cstdint>
#  include <limits>
#  include <utility>

#  include "aether/cloud_connections/cloud_server_connection.h"
#  include "aether/server_connections/client_server_connection.h"
#  include "aether/work_cloud_api/work_server_api/authorized_api.h"
#  include "aether/write_action/write_action.h"

#  include "aether/ae_actions/ae_actions_tele.h"
#  include "aether/diagnostics/ping_fault.h"
#  include "aether/diagnostics/presence_api_trace.h"

namespace ae {
namespace {
std::uint64_t NextPingContextId() {
  static std::atomic<std::uint64_t> next{1};
  auto id = next.load(std::memory_order_relaxed);
  while (!next.compare_exchange_weak(id, id == PackedSize::kUpper ? 1 : id + 1,
                                     std::memory_order_relaxed)) {
  }
  return id;
}

constexpr int kPingPromiseEvictedError{-1};

constexpr int PromiseErrorCodeToPingErrorCode(
    std::uint32_t error_code) noexcept {
  if (error_code == std::numeric_limits<std::uint32_t>::max()) {
    return kPingPromiseEvictedError;
  }
  if (error_code <=
      static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    return static_cast<int>(error_code);
  }
  return kPingPromiseEvictedError;
}

static_assert(PromiseErrorCodeToPingErrorCode(
                  std::numeric_limits<std::uint32_t>::max()) ==
              kPingPromiseEvictedError);
static_assert(PromiseErrorCodeToPingErrorCode(0) == 0);
static_assert(PromiseErrorCodeToPingErrorCode(static_cast<std::uint32_t>(
                  std::numeric_limits<int>::max())) ==
              std::numeric_limits<int>::max());
static_assert(PromiseErrorCodeToPingErrorCode(
                  static_cast<std::uint32_t>(std::numeric_limits<int>::max()) +
                  1U) == kPingPromiseEvictedError);

}  // namespace

Ping::Ping(AeContext const& ae_context,
           CloudServerConnection& cloud_server_connection,
           Duration next_ping_hint, Duration rx_window, Duration timeout)
    : ae_context_{ae_context},
      cloud_server_connection_{&cloud_server_connection},
      next_ping_hint_{next_ping_hint},
      rx_window_{rx_window},
      timeout_{timeout},
      server_id_{cloud_server_connection_->server_id()},
      context_id_{NextPingContextId()},
      result_event_{ae_context_} {
  AETHER_TELE_DEBUG(
      kPing,
      "Ping action created to server id: {}, interval: {:%S}s, rx_window: "
      "{:%S}s, timeout: {:%S}s",
      server_id_, next_ping_hint_, rx_window_, timeout_);
}

Ping::ResultEvent const& Ping::result_event() const { return result_event_; }

Ping::Ping(AeContext const& context, AckEvent const& acknowledgements,
           Sender sender, Duration interval, Duration window, Duration timeout,
           bool ack_on_scheduler)
    : ae_context_{context},
      cloud_server_connection_{nullptr},
      acknowledgements_{&acknowledgements},
      sender_{std::move(sender)},
      ack_on_scheduler_{ack_on_scheduler},
      next_ping_hint_{interval},
      rx_window_{window},
      timeout_{timeout},
      server_id_{},
      context_id_{NextPingContextId()},
      result_event_{context} {}

Ping::~Ping() { ResetRequestSubscriptions(); }

void Ping::Start(TimePoint current_time) {
  if (cloud_server_connection_ == nullptr) {
    assert(state_ == RequestState::kCreated && "Ping starts once");
    if (state_ != RequestState::kCreated) {
      return;
    }
    ArmResponse(*acknowledgements_, current_time);
    if (!sender_(context_id_, next_ping_hint_, rx_window_) &&
        state_ == RequestState::kPending) {
      write_fail_dispatch_sub_ = ae_context_.scheduler().Task(
          [this] { EmitWriteFailureFromWriteCallback(); });
    }
    return;
  }
  auto* cc = cloud_server_connection_->client_connection();
  assert(cc != nullptr && "Ping::Start requires a client connection");
  assert(cc->stream_info().link_state == LinkState::kLinked &&
         "Ping::Start requires linked connection");
  assert(state_ == RequestState::kCreated &&
         "Ping::Start must be called only once");
  if (state_ != RequestState::kCreated) {
    return;
  }
  ArmResponse(cc->client_safe_api().ping_ack_context_event(), current_time);
  SendCloudProbe(*cc);
}

bool Ping::RetryCloudProbe(TimePoint current_time) {
  if (!cloud_server_connection_ || !IsPending() ||
      current_time >= request_deadline_ || ack_dispatch_sub_) {
    return false;
  }
  auto* cc = cloud_server_connection_->client_connection();
  if (!cc || !cc->stream_info().is_writable) {
    return false;
  }
  // A late response to the old request cannot certify the new receive window.
  write_sub_.Reset();
  write_fail_dispatch_sub_.Reset();
  context_id_ = NextPingContextId();
  request_start_ = current_time;
  SendCloudProbe(*cc);
  return true;
}

void Ping::SendCloudProbe(ClientServerConnection& connection) {
  if (BenchDropPing(false)) {
    return;
  }
  PresenceApiTrace("ping_context_send", server_id_, context_id_);

  auto& write_action =
      connection.AuthorizedApiCall([this](ApiContext<AuthorizedApi>& auth_api) {
        auto next_ping_hint_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                next_ping_hint_)
                .count());
        auto rx_window_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(rx_window_)
                .count());

        auth_api->SetSessionId(context_id_);
        auth_api->Ping(next_ping_hint_ms, rx_window_ms);

        AETHER_TELE_DEBUG(kPingSend, "Ping server id {}, expected time {}",
                          server_id_, timeout_);
      });

  write_sub_ = write_action.status_event().Subscribe([this](auto status) {
    if (status == WriteAction::Status::kFail) {
      if (state_ != RequestState::kPending) {
        return;
      }
      write_fail_dispatch_sub_ = ae_context_.scheduler().Task([this]() {
        write_fail_dispatch_sub_.Reset();
        EmitWriteFailureFromWriteCallback();
      });
    }
  });
  if (state_ != RequestState::kPending) {
    write_sub_.Reset();
  }

#  if DEBUG
  connection.LoginApiCall(
      [&](ApiContext<LoginApi>& api_call) { api_call->GetMyIp(); });
#  endif
}

void Ping::ArmResponse(AckEvent const& acknowledgements,
                       TimePoint current_time) {
  state_ = RequestState::kPending;
  request_start_ = current_time;
  request_deadline_ = current_time + timeout_;
  // Arm both completion paths before sending, including a synchronous ack.
  wait_result_sub_ =
      acknowledgements.Subscribe([this](std::uint64_t response_id) {
        PresenceApiTrace("ping_context_ack", server_id_, response_id,
                         context_id_);
        if (response_id == context_id_) {
          PingResponse(response_id);
        }
      });
  timeout_sub_ = ae_context_.scheduler().DelayedTask(
      [this]() { PingResponseTimeout(context_id_); }, request_deadline_);
}

void Ping::EmitWriteFailureFromWriteCallback() {
  if (state_ != RequestState::kPending) {
    return;
  }
  AETHER_TELE_ERROR(kPingWriteError, "Ping write error");
  state_ = RequestState::kFinished;
  ResetRequestSubscriptions();
  result_event_.Emit(PingResult{Error{1}});
}

void Ping::PingResponse(std::uint64_t request_id) {
  if (cloud_server_connection_ != nullptr && BenchDropPing(true)) {
    return;
  }
  write_fail_dispatch_sub_.Reset();
  if (ack_on_scheduler_) {
    if (state_ == RequestState::kPending && Now() > request_deadline_) {
      state_ = RequestState::kTimedOut;
      timeout_sub_.Reset();
      write_sub_.Reset();
    }
    PingResponseImpl(request_id);
    return;
  }
  ack_dispatch_sub_ = ae_context_.scheduler().Task(
      [this, request_id]() { PingResponseImpl(request_id); });
}

void Ping::PingResponseImpl(std::uint64_t request_id) {
  pong_receive_time_ = Now();
  auto current_time = Now();
  auto ping_duration =
      std::chrono::duration_cast<Duration>(current_time - request_start_);

  AETHER_TELED_DEBUG("Ping received server id {} request {} duration {}",
                     server_id_, request_id, ping_duration);
  if (state_ == RequestState::kPending) {
    state_ = RequestState::kFinished;
    ResetRequestSubscriptions();
    result_event_.Emit(PingResult{Ok{ping_duration}});
  } else if (state_ == RequestState::kTimedOut) {
    wait_result_sub_.Reset();
    state_ = RequestState::kFinished;
    result_event_.Emit(PingResult{LateDuration{ping_duration}});
  }
}

void Ping::PingResponseError(std::uint64_t request_id,
                             std::int32_t error_code) {
  AETHER_TELE_ERROR(kPingResponseError,
                    "Ping error server id {} request {} code {}", server_id_,
                    request_id, error_code);
  if (state_ == RequestState::kPending) {
    state_ = RequestState::kFinished;
    ResetRequestSubscriptions();
    if (error_code == -1) {
      result_event_.Emit(PingResult{Error{4}});
    } else {
      result_event_.Emit(PingResult{Error{3}});
    }
  } else if (state_ == RequestState::kTimedOut) {
    wait_result_sub_.Reset();
    state_ = RequestState::kFinished;
  }
}

void Ping::PingResponseTimeout(std::uint64_t request_id) {
  if (state_ != RequestState::kPending) {
    return;
  }
  AETHER_TELE_ERROR(kPingTimeoutError, "Ping timeout server id {} request {}",
                    server_id_, request_id);
  state_ = RequestState::kTimedOut;
  // Keep the acknowledgement subscription until late recovery or destruction.
  timeout_sub_.Reset();
  write_sub_.Reset();
  result_event_.Emit(PingResult{Error{2}});
}

void Ping::ResetRequestSubscriptions() {
  wait_result_sub_.Reset();
  timeout_sub_.Reset();
  write_sub_.Reset();
  ack_dispatch_sub_.Reset();
  write_fail_dispatch_sub_.Reset();
}

}  // namespace ae
#endif  // AE_ENABLE_PING
