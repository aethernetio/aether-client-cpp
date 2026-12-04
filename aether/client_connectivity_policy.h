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

#ifndef AETHER_CLIENT_CONNECTIVITY_POLICY_H_
#define AETHER_CLIENT_CONNECTIVITY_POLICY_H_

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>

#include "aether-objects/obj/obj.h"

#include "aether/clock.h"
#include "aether/cloud_connections/cloud_request_execution_policy.h"
#include "aether/cloud_connections/local_presence_schedule.h"
#include "aether/cloud_connections/request_policy.h"
#include "aether/common.h"
#include "aether/config.h"
#include "aether/events/events.h"
#include "aether/receive_presence.h"
#include "aether/types/server_id.h"
#include "aether/types/uid.h"

#include <chrono>

namespace ae {

inline constexpr std::size_t kMaxRxServerPriorities{
    AE_CLOUD_MAX_SERVER_CONNECTIONS};
static_assert(kMaxRxServerPriorities > 0);

struct RxTiming {
  AE_REFLECT_MEMBERS(conf, next_rx_point, recordet_at)

  RxTimingConf conf;
  TimePoint next_rx_point;
  TimePoint recordet_at;
};

struct ConnectivityStatus {
  bool can_suspend{true};
  std::uint8_t suspend_block_count{};
  TimePoint next_service_time;
};

struct ServerPresenceState : ReceivePresenceState {
  bool selected_for_aggregate{true};
  bool has_user_rx_timing{false};
  bool quarantined{false};
  std::size_t bound_priority{static_cast<std::size_t>(-1)};
};

class ClientConnectivityPolicy : public Obj {
  AE_OBJECT(ClientConnectivityPolicy, Obj, 1)

 public:
  class RxTimingConfig {
   public:
    RxTimingConfig(ClientConnectivityPolicy& policy,
                   RequestPolicy::Variant targets);

    RxTimingConfig& ForAllPriorities(RxTimingConf conf);
    template <std::size_t Priority>
    RxTimingConfig& ForPriority(RxTimingConf conf) {
      static_assert(Priority < kMaxRxServerPriorities);
      policy_->ApplyDesiredForPriority(Priority, conf);
      return *this;
    }

   private:
    ClientConnectivityPolicy* policy_;
  };

  class SuspendBlocker {
   public:
    SuspendBlocker() = default;
    explicit SuspendBlocker(ClientConnectivityPolicy& policy);
    ~SuspendBlocker();

    SuspendBlocker(SuspendBlocker&& other) noexcept;
    SuspendBlocker& operator=(SuspendBlocker&& other) noexcept;
    SuspendBlocker(SuspendBlocker const&) = delete;
    SuspendBlocker& operator=(SuspendBlocker const&) = delete;

    void Reset();

   private:
    ClientConnectivityPolicy* policy_{};
  };

  ClientConnectivityPolicy();
  explicit ClientConnectivityPolicy(ObjProp prop);
  ~ClientConnectivityPolicy() override;

  AE_CLASS_NO_COPY_MOVE(ClientConnectivityPolicy);

  AE_OBJECT_REFLECT(AE_MMBRS(rx_targets_, rx_timings_, peer_rx_timings_))
  template <typename Dnv>
  void Save(Version<0>, Dnv& dnv) const {
    dnv(base_);
    dnv(rx_targets_, rx_timings_);
  }
  template <typename Dnv>
  void Load(Version<0>, Dnv& dnv) {
    dnv(base_);
    dnv(rx_targets_, rx_timings_);
  }
  template <typename Dnv>
  void Save(CurrentVersion, Dnv& dnv) const {
    dnv(peer_rx_timings_);
  }
  template <typename Dnv>
  void Load(CurrentVersion, Dnv& dnv) {
    dnv(peer_rx_timings_);
  }

  RxTimingConfig ConfigureRxTimings(
      RequestPolicy::Variant targets = RequestPolicy::All{});

  // Peer channels inherit priority zero unless this UID has an explicit timing.
  void ConfigurePeerRxTiming(Uid peer, RxTimingConf conf);
  void ResetPeerRxTiming(Uid peer);
  RxTimingConf PeerRxTiming(Uid peer) const;
  void ReportPeerServiceTime(Uid session, TimePoint next);
  void RemovePeerServiceTime(Uid session);
  void OpenPeerRxWindow(Uid path, TimePoint closes);
  void RemovePeerRxWindow(Uid path);

  // Per-server runtime config. Does not invent ONLINE until a confirming Pong.
  void ConfigureServerRxTiming(
      ServerId server_id, RxTimingConf conf,
      Percentile rtt_reliability_percentile = kDefaultRttReliabilityPercentile);

  void SetServerSelectedForAggregate(ServerId server_id, bool selected);
  void BindServerPriority(ServerId server_id, std::size_t priority);
  void SetServerQuarantined(ServerId server_id, bool quarantined);
  void RemoveServerFromCloud(ServerId server_id);

  RequestPolicy::Variant const& rx_targets() const noexcept {
    return rx_targets_;
  }
  std::array<RxTiming, kMaxRxServerPriorities> const& rx_timings()
      const noexcept {
    return rx_timings_;
  }
  Event<void()> const& suspend_allowed_event() noexcept {
    return *suspend_allowed_event_;
  }
  Event<void(ServerId)> const& server_rx_timing_changed_event() noexcept {
    return *server_rx_timing_changed_event_;
  }

  ConnectivityStatus GetStatus() const noexcept;
  void ResetRxTimings();

  SuspendBlocker AcquireSuspendBlock();
  void ReportNextServiceTime(std::size_t priority, TimePoint next_service_time);

  ServerPresenceState& EnsureServerPresence(ServerId server_id);
  ServerPresenceState const* FindServerPresence(
      ServerId server_id) const noexcept;
  ServerPresenceState* FindServerPresence(ServerId server_id) noexcept;

  // Confirm schedule from a successful Pong using selected_rtt projection.
  void ConfirmServerPong(ServerId server_id, TimePoint send_time,
                         TimePoint pong_time, Duration interval,
                         Duration rx_window, Duration selected_rtt);

  void ClearServerPresence(ServerId server_id);

  // Application-level Local/Remote Presence classification timeout.
  // Not part of Ping / rx_window. Applies immediately (no new Ping required).
  void SetOfflineDetectionTimeout(Duration timeout) noexcept;
  Duration offline_detection_timeout() const noexcept {
    return offline_detection_timeout_;
  }

  // Runtime timing-query soft-timeout / retry policy (not wire).
  // Snapshotted by new presence queries; existing streaming requests are
  // unchanged.
  void SetCloudRequestExecutionPolicy(
      CloudRequestExecutionPolicy policy) noexcept;
  CloudRequestExecutionPolicy const& cloud_request_execution_policy()
      const noexcept {
    return cloud_request_execution_policy_;
  }

  // Read-only. No side effects. Aggregate OR: ONLINE iff any selected server
  // has a confirmed interval>0 and its deadline has not expired. The deadline
  // includes the configured timeout plus observed RTT/scheduler uncertainty,
  // with the extra allowance capped at one configured timeout.
  bool IsLocallyOnline() const noexcept;
  bool IsLocallyOnline(TimePoint now) const noexcept;
  bool IsServerLocallyOnline(ServerId server_id, TimePoint now) const noexcept;

  // Read-only diagnostics for live harness (expected_open / deadline / last
  // pong).
  struct LocalPresenceDiag {
    bool any_online{false};
    bool has_schedule{false};
    ServerId server_id{};
    TimePoint expected_open{};
    TimePoint offline_deadline{};
    TimePoint last_pong{};
  };
  LocalPresenceDiag DiagnoseLocalPresence(TimePoint now) const noexcept;

 private:
  void Loaded();
  void ResetRuntimeState();
  void IncrementSuspendBlock();
  void DecrementSuspendBlock();
  void ApplyDesiredForAllPriorities(RxTimingConf conf);
  void ApplyDesiredForPriority(std::size_t priority, RxTimingConf conf);
  void ApplyDesiredIfNoOverride(ServerId server_id, ServerPresenceState& state,
                                RxTimingConf conf);

  RequestPolicy::Variant rx_targets_;
  std::array<RxTiming, kMaxRxServerPriorities> rx_timings_;
  std::map<ServerId, ServerPresenceState> server_presence_;
  std::map<Uid, RxTimingConf> peer_rx_timings_;
  std::map<Uid, TimePoint> peer_service_times_;

  bool can_suspend_{true};
  std::uint8_t suspend_block_count_{};
  Duration offline_detection_timeout_{
      std::chrono::milliseconds{AE_OFFLINE_DETECTION_TIMEOUT_MS}};
  CloudRequestExecutionPolicy cloud_request_execution_policy_{};

  std::optional<Event<void()>> suspend_allowed_event_;
  std::optional<Event<void(ServerId)>> server_rx_timing_changed_event_;
  struct PeerReceiveWindows;
  std::shared_ptr<PeerReceiveWindows> peer_receive_windows_;
};

}  // namespace ae

#endif  // AETHER_CLIENT_CONNECTIVITY_POLICY_H_
