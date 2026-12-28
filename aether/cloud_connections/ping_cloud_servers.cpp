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

#include "aether/cloud_connections/ping_cloud_servers.h"

#include <cassert>
#include <algorithm>
#include <type_traits>
#include <variant>

#if AE_ENABLE_PING

#  include "aether/channels/channel.h"
#  include "aether/diagnostics/presence_api_trace.h"
#  include "aether/executors/executors.h"

#  include "aether/cloud_connections/cloud_connections_tele.h"

namespace ae {
namespace {
Duration RefreshInterval(RxTimingConf timing, Channel const& channel) {
  auto const endpoint = channel.endpoint();
  if (!endpoint || (endpoint->protocol != Protocol::kTcp &&
                    endpoint->protocol != Protocol::kUdp) ||
      timing.rx_window != timing.interval) {
    return timing.interval;
  }
  // Keep the advertised window and interval intact. Allow the next Ping to
  // reach the relay before its end-exclusive receive window closes.
  return timing.interval - std::min(kLocalPresenceGuard, timing.interval / 10);
}
}  // namespace

PingCloudServers::ServerPing::ServerPing(
    AeContext const& ae_context, ClientConnectivityPolicy& policy,
    CloudServerConnections& cloud_server_connections,
    CloudServerConnection& cloud_sc, std::size_t priority)
    : ae_context_{ae_context},
      policy_{&policy},
      cloud_server_connections_{&cloud_server_connections},
      cloud_sc_{&cloud_sc},
      priority_{priority} {
  assert(priority < policy_->rx_timings().size() &&
         "Server ping priority should be in timings range");

  auto const& timings = policy_->rx_timings()[priority_];
  policy_->BindServerPriority(cloud_sc.server_id(), priority_);
  timing_conf_ = policy_->EnsureServerPresence(cloud_sc.server_id()).desired;

  // if it's to early for next rx wait a bit
  if ((timings.next_rx_point != TimePoint{}) &&
      (Now() < timings.next_rx_point)) {
    AETHER_TELED_DEBUG("Wait a bit for next rx point till {}",
                       timings.next_rx_point);
    start_sub_ = ae_context_.scheduler().DelayedTask([&]() { Start(); },
                                                     timings.next_rx_point);
  } else {
    // acquire suspend for first ping
    ping_blocker_ = policy_->AcquireSuspendBlock();
    start_sub_ = ae_context_.scheduler().Task([&]() { Start(); });
  }
}

PingCloudServers::ServerPing::~ServerPing() { Stop(); }

void PingCloudServers::ServerPing::Stop() {
  PresenceApiTrace("ping_stop", cloud_sc_->server_id(), priority_,
                   cloud_sc_->priority());
  stop_ = true;
  ++ping_epoch_;
  ping_wait_connection_ = nullptr;
  ping_wait_channel_ = nullptr;

  deferred_start_after_ping_ = false;
  waiter_.reset();
  start_sub_.Reset();
  rx_window_sub_.Reset();
  restream_sub_.Reset();
  link_state_sub_.Reset();
  channel_changed_sub_.Reset();
  channel_restart_.Reset();
  ping_deferred_sub_.Reset();
  ping_finish_sub_.Reset();

  ping_blocker_.Reset();
  rx_window_blocker_.Reset();
  restream_blocker_.Reset();
}

template <typename F>
void PingCloudServers::ServerPing::WaitForLink(ClientServerConnection& cc,
                                               F&& f) {
  link_state_sub_ = cc.stream_update_event().Subscribe(
      [this, f_ = std::forward<F>(f)]() noexcept {
        auto* cc = cloud_sc_->client_connection();
        if (cc->stream_info().link_state == LinkState::kLinked) {
          link_state_sub_.Reset();
          std::invoke(f_);
        }
      });
}

auto PingCloudServers::ServerPing::EnsureLinked() {
  return ex::create<ex::set_value_t(), ex::set_error_t(int)>(
      [&](auto& ctx) noexcept {
        auto* cc = cloud_sc_->client_connection();
        if (cc == nullptr) {
          return ex::set_error(std::move(ctx.receiver), 1);
        }
        if (cc->stream_info().link_state == LinkState::kLinked) {
          return ex::set_value(std::move(ctx.receiver));
        }
        WaitForLink(*cc, [&]() noexcept {
          return ex::set_value(std::move(ctx.receiver));
        });
      });
}

auto PingCloudServers::ServerPing::MakePing() {
  return ex::let_value([&]() noexcept {
    return ex::create<ex::set_value_t(),
                      ex::set_error_t(int)>([&](auto& ctx) noexcept {
      // make ping action with timeout based on response statistics
      // and timing properties for current server RxTimings
      // during the ping and rx window setup suspend blocker
      // and save expected next_ping_time_
      auto* cc = cloud_sc_->client_connection();
      assert(cc != nullptr && "Client connection should exists");

      auto c = cc->server_connection().current_channel();
      if (c == nullptr) {
        AETHER_TELED_ERROR("Current channel value invalid");
        return ex::set_error(std::move(ctx.receiver), 2);
      }

      timing_conf_ =
          policy_->EnsureServerPresence(cloud_sc_->server_id()).desired;
      selected_rtt_ =
          c->channel_statistics().response_time_statistics().PercentileValue(
              policy_->EnsureServerPresence(cloud_sc_->server_id())
                  .rtt_reliability_percentile);
      ++ping_epoch_;
      ping_wait_connection_ = cc;
      ping_wait_channel_ = c.get();
      channel_changed_sub_ =
          cc->server_connection().channel_changed_event().Subscribe(
              [this]() { ChannelChanged(); });
      auto timeout = c->ResponseTimeout();
      if (auto endpoint = c->endpoint();
          endpoint && endpoint->protocol == Protocol::kWebSocketSecure) {
        timeout = std::max(timeout, cc->verified_service_ping_timeout_);
      }
      if (auto endpoint = c->endpoint();
          endpoint && endpoint->protocol == Protocol::kUdp) {
        // Even on loopback, the measured RTT can be shorter than a single
        // receive interval. Allow one periodic retry before quarantine.
        auto const interval = std::min(timing_conf_.interval, Duration{2500ms});
        timeout = std::max(timeout, interval * 2);
      }
      ping_.emplace(ae_context_, *cloud_sc_, timing_conf_.interval,
                    timing_conf_.rx_window, timeout);

      ping_blocker_ = policy_->AcquireSuspendBlock();
      ping_->result_event().Subscribe(
          [this](Ping::PingResult const& res) noexcept {
            OnPingResult(res);
            ping_blocker_.Reset();
          });

      // run ping request and open rx window
      auto const current_time = Now();
      PresenceApiTrace("ping_announce", cloud_sc_->server_id(),
                       timing_conf_.interval.count(),
                       timing_conf_.rx_window.count());
      ping_->Start(current_time);
      OpenRxWindow(current_time);
      next_ping_time_ = current_time + RefreshInterval(timing_conf_, *c);
      if (!cloud_sc_->quarantine()) {
        policy_->ReportNextServiceTime(priority_, next_ping_time_);
      }
      AETHER_TELED_DEBUG("Next ping time for priority {} at {} after {}",
                         priority_, next_ping_time_, timing_conf_.interval);

      return ex::set_value(std::move(ctx.receiver));
    });
  });
}

void PingCloudServers::ServerPing::ChannelChanged() {
  // A Ping belongs to the socket it left on. Its old deadline, delayed Ack,
  // or queued restream must never affect the newly selected channel.
  ++ping_epoch_;
  ping_wait_connection_ = nullptr;
  ping_wait_channel_ = nullptr;
  ping_deferred_sub_.Reset();
  ping_finish_sub_.Reset();
  restream_sub_.Reset();
  restream_blocker_.Reset();
  link_state_sub_.Reset();
  start_sub_.Reset();
  channel_restart_ = ae_context_.scheduler().Task([this]() {
    channel_restart_.Reset();
    ping_.reset();
    waiter_.reset();
    deferred_start_after_ping_ = false;
    ping_blocker_.Reset();
    // A soft quarantine is released by a matching Pong on the new channel.
    Start();
  });
  assert(channel_restart_ && "failed to reschedule Ping on the new channel");
}

void PingCloudServers::ServerPing::Start() {
  start_sub_.Reset();
  PresenceApiTrace("ping_start", cloud_sc_->server_id(), stop_,
                   ping_.has_value());
  if (stop_) {
    return;
  }
  if (ping_ && ping_->IsAwaitingLateResponse() && cloud_sc_->quarantine() &&
      cloud_sc_->quarantine_reason() == CloudQuarantineReason::kPingTimeoutWait) {
    // The next probe owns a fresh context. Retire the old listener outside its
    // result callback; a delayed Ack can no longer complete the replacement.
    ping_.reset();
    ping_wait_connection_ = nullptr;
    ping_wait_channel_ = nullptr;
  }
  if (ping_ && (ping_->IsPending() || ping_->IsAwaitingLateResponse())) {
    auto const now = Now();
    if (ping_->IsPending() && now >= next_ping_time_ &&
        timing_conf_.interval > Duration::zero() &&
        PingWaitBindingMatches(ping_epoch_) && IsCurrentRxTarget()) {
      auto channel = ping_wait_connection_->server_connection().current_channel();
      auto endpoint = channel ? channel->endpoint() : std::nullopt;
      // An unanswered UDP probe must not leave a gap in the advertised
      // receive window while the original response deadline is still active.
      if (channel.get() == ping_wait_channel_ && endpoint &&
          endpoint->protocol == Protocol::kUdp && ping_->RetryCloudProbe(now)) {
        OpenRxWindow(now);
        next_ping_time_ = now + RefreshInterval(timing_conf_, *channel);
        policy_->ReportNextServiceTime(priority_, next_ping_time_);
        ScheduleNextPeriodicStart();
        return;
      }
    }
    PresenceApiTrace("ping_defer_start", cloud_sc_->server_id());
    deferred_start_after_ping_ = true;
    return;
  }
  if (!IsCurrentRxTarget()) {
    PresenceApiTrace("ping_stale_target", cloud_sc_->server_id(), priority_,
                     cloud_sc_->priority());
    Stop();
    return;
  }
  waiter_.emplace(
      ae_context_,
      EnsureLinked() |
          ex::let_value(
              [&]() noexcept
                  -> ex::variant_sender<decltype(ex::just()),
                                        decltype(ex::just_stopped())> {
                if (stop_) {
                  return ex::just_stopped();
                }
                if (!IsCurrentRxTarget()) {
                  // Keep the active waiter alive through its completion.
                  stop_ = true;
                  ping_blocker_.Reset();
                  return ex::just_stopped();
                }
                return ex::just();
              }) |
          MakePing() |
          // track Stop command
          ex::let_value(
              [&]() noexcept
                  -> ex::variant_sender<decltype(ex::just()),
                                        decltype(ex::just_stopped())> {
                if (stop_) {
                  return ex::just_stopped();
                }
                return ex::just();
              }),
      [this]<typename R>(std::optional<R>&& res) noexcept {
        if (res && res->IsOk()) {
          start_sub_ = ae_context_.scheduler().DelayedTask(
              [this]() noexcept { Start(); }, next_ping_time_);
        } else if (res && res->IsErr()) {
          AETHER_TELED_ERROR("Ping start error {}", std::move(res)->error());
        } else if (!res) {
          AETHER_TELED_DEBUG("Server ping stopped");
        }
      });
}

bool PingCloudServers::ServerPing::IsCurrentRxTarget() const {
  // Keep probing the existing transport while ordinary request selection
  // fails over. Hard transport quarantine still stops this owner.
  if (cloud_sc_->quarantine() && cloud_sc_->quarantine_reason() ==
                                    CloudQuarantineReason::kPingTimeoutWait) {
    return true;
  }
  auto const priority = cloud_sc_->priority();
  if (priority != priority_ || priority >= policy_->rx_timings().size()) {
    return false;
  }
  bool selected = false;
  cloud_server_connections_->ForServers(
      [this, &selected](CloudServerConnection* cloud_sc) {
        selected = selected || cloud_sc == cloud_sc_;
      },
      policy_->rx_targets());
  return selected;
}

bool PingCloudServers::ServerPing::AwaitingLatePing() const noexcept {
  return ping_.has_value() && ping_->IsAwaitingLateResponse();
}

void PingCloudServers::ServerPing::ScheduleNextPeriodicStart() {
  if (stop_) {
    return;
  }
  start_sub_ = ae_context_.scheduler().DelayedTask(
      [&]() noexcept {
        PresenceApiTrace("ping_timer_fire", cloud_sc_->server_id());
        Start();
      },
      next_ping_time_);
  PresenceApiTrace("ping_next_alloc", cloud_sc_->server_id(),
                   static_cast<bool>(start_sub_),
                   ae_context_.scheduler().overflow_counter());
  PresenceApiTrace("ping_next_owner", cloud_sc_->server_id(),
                   reinterpret_cast<std::uintptr_t>(&start_sub_));
  PresenceApiTrace("ping_next_due", cloud_sc_->server_id(),
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       next_ping_time_.time_since_epoch())
                       .count(),
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       Now().time_since_epoch())
                       .count());
}

bool PingCloudServers::ServerPing::PingWaitBindingMatches(
    std::uint32_t epoch) const {
  if (stop_ || epoch != ping_epoch_) {
    return false;
  }
  auto* cc = cloud_sc_->client_connection();
  return cc != nullptr && cc == ping_wait_connection_;
}

void PingCloudServers::ServerPing::HandlePingTimeoutOnScheduler(
    std::uint32_t epoch) {
  if (!PingWaitBindingMatches(epoch) || cloud_sc_ == nullptr ||
      cloud_server_connections_ == nullptr) {
    return;
  }
  if (cloud_server_connections_->QuarantineForPingTimeout(*cloud_sc_)) {
    cloud_server_connections_->ScheduleReconcileServers();
  }
  if (cloud_sc_->quarantine() && cloud_sc_->quarantine_reason() ==
                                    CloudQuarantineReason::kPingTimeoutWait) {
    auto const retry_delay = std::clamp(
        timing_conf_.interval,
        std::chrono::duration_cast<Duration>(std::chrono::milliseconds{50}),
        std::chrono::duration_cast<Duration>(std::chrono::seconds{1}));
    PresenceApiTrace("ping_probe_due", cloud_sc_->server_id(),
                     ping_->context_id(), retry_delay.count());
    next_probe_time_ = std::max(Now(), next_probe_time_) + retry_delay;
    start_sub_ = ae_context_.scheduler().DelayedTask([this]() { Start(); },
                                                    next_probe_time_);
  }
}

void PingCloudServers::ServerPing::HandleLatePingOnScheduler(
    Ping::LateDuration const& late, std::uint32_t epoch) {
  if (!PingWaitBindingMatches(epoch) || cloud_sc_ == nullptr ||
      cloud_server_connections_ == nullptr) {
    return;
  }
  if (cloud_sc_->quarantine() && cloud_sc_->quarantine_reason() !=
                                     CloudQuarantineReason::kPingTimeoutWait) {
    return;
  }
  auto* cc = cloud_sc_->client_connection();
  auto c = cc->server_connection().current_channel();
  if (!c || c.get() != ping_wait_channel_) {
    return;
  }
  c->channel_statistics().AddResponseTime(late.duration);
  // Another owner may already have released the soft quarantine. The Ping
  // nevertheless finished and must retire before periodic starts can resume.
  SchedulePingFinish(epoch, [this]() {
    // Recovery queues connection reconciliation. Keep it inside this callback
    // so re-selection cannot replace the bound connection before Ping cleanup.
    if (cloud_sc_->quarantine() &&
        !cloud_server_connections_->RecoverFromPingTimeout(*cloud_sc_)) {
      return;
    }
    ping_.reset();
    ping_wait_connection_ = nullptr;
    ping_wait_channel_ = nullptr;
    ScheduleNextPeriodicStart();
  });
}

void PingCloudServers::ServerPing::OnPingResult(Ping::PingResult const& res) {
  if (channel_restart_) {
    return;
  }
  std::uint32_t const epoch = ping_epoch_;
  PresenceApiTrace("ping_result", cloud_sc_->server_id(), res.index());

  if (auto const* err = std::get_if<Error<int>>(&res)) {
    if (err->error == 2) {
      deferred_start_after_ping_ = false;
      SchedulePingDeferred(
          epoch, [this, epoch]() { HandlePingTimeoutOnScheduler(epoch); });
      return;
    }
    AETHER_TELED_ERROR("Ping error!");
    deferred_start_after_ping_ = false;
    SchedulePingFinish(epoch, [this]() {
      ping_.reset();
      ping_wait_connection_ = nullptr;
      ping_wait_channel_ = nullptr;
      ScheduleRestream();
    });
    return;
  }

  auto* const cc = cloud_sc_->client_connection();
  if (ping_ && PingWaitBindingMatches(epoch) && cc != nullptr &&
      cc->server_connection().current_channel().get() == ping_wait_channel_ &&
      (std::holds_alternative<Ok<Duration>>(res) ||
       std::holds_alternative<Ping::LateDuration>(res))) {
    policy_->ConfirmServerPong(cloud_sc_->server_id(), ping_->send_time(),
                               ping_->pong_time(), ping_->interval(),
                               ping_->rx_window(), selected_rtt_);
  }

  if (auto const* ok = std::get_if<Ok<Duration>>(&res)) {
    Duration const duration = ok->value;
    SchedulePingFinish(epoch, [this, duration]() {
      PresenceApiTrace("ping_finish_ok", cloud_sc_->server_id(),
                       deferred_start_after_ping_,
                       static_cast<bool>(start_sub_));
      auto* cc = cloud_sc_->client_connection();
      if (cc != nullptr) {
        auto c = cc->server_connection().current_channel();
        if (c && c.get() == ping_wait_channel_) {
          c->channel_statistics().AddResponseTime(duration);
        }
      }
      ping_.reset();
      ping_wait_connection_ = nullptr;
      ping_wait_channel_ = nullptr;
      // Keep the periodic cadence; restore its task if it was consumed while
      // awaiting the Ack or if no scheduled start remains after retirement.
      if (cloud_sc_->quarantine() && cloud_sc_->quarantine_reason() ==
                                        CloudQuarantineReason::kPingTimeoutWait) {
        cloud_server_connections_->RecoverFromPingTimeout(*cloud_sc_);
        start_sub_.Reset();
      }
      if (std::exchange(deferred_start_after_ping_, false) || !start_sub_) {
        ScheduleNextPeriodicStart();
      }
    });
    return;
  }

  if (auto const* late = std::get_if<Ping::LateDuration>(&res)) {
    AETHER_TELED_DEBUG("Got late ping duration");
    Ping::LateDuration const late_copy = *late;
    SchedulePingDeferred(epoch, [this, late_copy, epoch]() {
      HandleLatePingOnScheduler(late_copy, epoch);
    });
  }
}

void PingCloudServers::ServerPing::OpenRxWindow(TimePoint sent_time) {
  // keep rx window suspend block for timing_.rx_window time
  rx_window_blocker_ = policy_->AcquireSuspendBlock();
  rx_window_sub_ = ae_context_.scheduler().DelayedTask(
      [this]() { rx_window_blocker_.Reset(); },
      sent_time + timing_conf_.rx_window);
}

void PingCloudServers::ServerPing::ScheduleRestream() {
  if (stop_) {
    return;
  }

  // TODO: should we block till restream?
  restream_blocker_ = policy_->AcquireSuspendBlock();
  restream_sub_ = ae_context_.scheduler().Task([this]() {
    auto* cc = cloud_sc_->client_connection();
    if (cc != nullptr) {
      cc->Restream();
    }
    restream_blocker_.Reset();
  });
}

PingCloudServers::PingCloudServers(
    AeContext const& ae_context,
    CloudServerConnections& cloud_server_connections,
    ClientConnectivityPolicy& policy)
    : ae_context_{ae_context},
      cloud_server_connections_{&cloud_server_connections},
      policy_{&policy},
      servers_update_{
          cloud_server_connections_->servers_update_event().Subscribe(
              MethodPtr<&PingCloudServers::ServersUpdate>{this})} {
  AETHER_TELED_INFO("PingCloudServers created");
  server_quarantined_sub_ =
      cloud_server_connections_->server_quarantined_event().Subscribe(
          MethodPtr<&PingCloudServers::ServerQuarantined>{this});
  server_quarantine_released_sub_ =
      cloud_server_connections_->server_quarantine_release_event().Subscribe(
          MethodPtr<&PingCloudServers::ServerQuarantineReleased>{this});
  ServersUpdate();
}

PingCloudServers::~PingCloudServers() { task_sub_.Reset(); }

void PingCloudServers::ServersUpdate() {
  AETHER_TELED_DEBUG("Servers update");
  if (!task_sub_) {
    // Cancelled task storage may outlive the policy. Keep its blocker in the
    // owner, then move it onto the stack only while dispatch is executing.
    servers_update_blocker_ = policy_->AcquireSuspendBlock();
    task_sub_ = ae_context_.scheduler().Task([this]() {
      auto blocker = std::move(servers_update_blocker_);
      task_sub_.Reset();
      DispatchToServers();
    });
  }
}

void PingCloudServers::DispatchToServers() {
  for (auto* sc : cloud_server_connections_->servers()) {
    auto const* previous = policy_->FindServerPresence(sc->server_id());
    // Soft Ping quarantine is not evidence that an already confirmed receive
    // promise disappeared. With All targets, keep that promise eligible until
    // its ordinary presence deadline, even if all transports are momentarily
    // excluded from new request selection while waiting for late Acks.
    bool const keep_soft_promise =
        std::holds_alternative<RequestPolicy::All>(policy_->rx_targets()) &&
        previous && previous->selected_for_aggregate &&
        previous->has_confirmed_schedule && sc->quarantine() &&
        sc->quarantine_reason() == CloudQuarantineReason::kPingTimeoutWait;
    if (keep_soft_promise) {
      PresenceApiTrace("presence_soft_selection", sc->server_id(), 1,
                       policy_->IsServerLocallyOnline(sc->server_id(), Now()));
    }
    policy_->SetServerSelectedForAggregate(sc->server_id(), keep_soft_promise);
    policy_->SetServerQuarantined(sc->server_id(), sc->quarantine());
  }
  cloud_server_connections_->ForServers(
      [this](CloudServerConnection* cloud_sc) {
        if (cloud_sc == nullptr) {
          AETHER_TELED_ERROR("Visit empty cloud server connection!");
          return;
        }
        policy_->SetServerSelectedForAggregate(cloud_sc->server_id(), true);
        auto const& server = cloud_sc->server();
        if (server) {
          ReconcileServer(*cloud_sc);
        }
      },
      policy_->rx_targets());
}

void PingCloudServers::ReconcileServer(CloudServerConnection& cloud_sc) {
  auto const server_id = cloud_sc.server_id();
  auto const priority = cloud_sc.priority();

  auto it = server_pings_.find(server_id);
  if ((it == server_pings_.end()) || (it->second->priority() != priority) ||
      it->second->stopped()) {
    if (it != server_pings_.end() && it->second->AwaitingLatePing()) {
      return;
    }
    if (it != server_pings_.end()) {
      it->second.reset();
    }
    server_pings_.insert_or_assign(
        server_id, std::make_unique<ServerPing>(ae_context_, *policy_,
                                                *cloud_server_connections_,
                                                cloud_sc, priority));
    return;
  }
}

void PingCloudServers::ServerQuarantined(CloudServerConnection* cloud_sc) {
  if (cloud_sc == nullptr) {
    return;
  }
  if (cloud_sc->quarantine_reason() ==
      CloudQuarantineReason::kPingTimeoutWait) {
    return;
  }
  auto it = server_pings_.find(cloud_sc->server_id());
  if (it != server_pings_.end()) {
    it->second->Stop();
  }
}

void PingCloudServers::ServerQuarantineReleased(
    CloudServerConnection* cloud_sc) {
  if (cloud_sc == nullptr) {
    return;
  }
  auto it = server_pings_.find(cloud_sc->server_id());
  if (it != server_pings_.end()) {
    server_pings_.erase(it);
  }
}

}  // namespace ae

#endif
