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

#ifndef AETHER_ADAPTIVE_DATAGRAM_RATE_CONTROLLER_H_
#define AETHER_ADAPTIVE_DATAGRAM_RATE_CONTROLLER_H_

#include "aether/config.h"

#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include <array>
#  include <cstddef>
#  include <cstdint>
#  include <deque>
#  include <optional>
#  include <set>

#  include "aether/adaptive_datagram/adaptive_datagram_config.h"
#  include "aether/clock.h"

namespace ae::adaptive_datagram {

struct RateControllerMetrics {
  // Samples belong to the completed-at interval (now - W, now]. An empty or
  // undersampled window is unknown; its displayed zero is not a loss guarantee.
  std::uint32_t window_loss_per_mille{0};
  std::size_t window_samples{0};
  std::uint64_t window_delivered_bytes{0};
  bool window_valid{false};
  Duration window_max_latency{0};
  Duration latest_latency{0};
  Duration smoothed_latency{0};
  Duration base_latency{0};
  std::uint64_t delivery_rate{0};
  std::uint64_t delivered_bytes{0};
  std::uint64_t total_outcomes{0};
  std::uint64_t total_lost_packets{0};
  std::size_t pending_ack_gaps{0};
  std::uint64_t ack_gap_backoffs{0};
  std::uint64_t ack_progress_backoffs{0};
  std::uint64_t unconfirmed_backoffs{0};
  std::size_t current_rate_samples{0};
  bool waiting_for_loss_sample{false};
  Duration rtt{0};
  std::uint64_t rate{0};
  bool constraints_unmet{false};
  bool feedback_stale{false};
  // Some original datagrams in W have no confirmed end-to-end outcome. This is
  // uncertainty, not measured network loss, and cannot authorize rate probing.
  bool feedback_incomplete{false};
  // At least one sample still in W was evicted due to the memory bound. The
  // retained fraction is diagnostic only and cannot authorize a rate increase.
  bool history_limited{false};
  // Snapshots at the last control interval. The percentile becomes available
  // after min_samples distinct timing echoes in the last max(loss_window, 3s),
  // capped at max_history_packets samples.
  std::optional<Duration> percentile_latency{};
  std::size_t percentile_latency_samples{};
  Duration effective_loss_window{};
};

// A clock-injected runtime controller: no Now(), sleeping, sockets, or
// scheduler. A valid Config is a constructor precondition. Invalid
// configuration asserts in Debug and leaves the rate at zero in release builds.
class RateController {
 public:
  RateController(Config const& config, TimePoint now);

  // Only a final end-to-end outcome of an actually transmitted datagram may
  // call this method. Local expiry, cancellation, or a failed socket write is
  // not network loss. A successful local write or relay ACK is not delivery.
  // A deadline loss is final even if its datagram subsequently arrives.
  // latency measures the path after wire submission, excluding the local
  // application's admission/pacing queue; report that queue separately.
  // Supplying the original sent_at prevents delayed evidence from backing off
  // a rate already corrected since that packet was sent. Older callers that
  // omit it treat completion time as the evidence origin.
  void RecordOutcome(TimePoint completed_at, std::size_t payload_bytes,
                     bool delivered_on_time, Duration latency,
                     std::optional<TimePoint> sent_at = std::nullopt);
  void RecordUnconfirmed(TimePoint completed_at,
                         std::optional<TimePoint> sent_at = std::nullopt);
  // Count each unresolved receive gap once, independently of final outcomes.
  void RecordAckGap(TimePoint sent_at);
  void ResolveAckGap(TimePoint sent_at);
  // Live end-to-end delay feedback protects the path before an outcome matures.
  // Call only with a clock-corrected, trustworthy one-way latency sample.
  // The caller must deduplicate repeated reports of the same sample.
  // When admission and wire submission differ, supply the measured delay
  // from admission separately. Path delay metrics always exclude that queue.
  void ObserveLatency(Duration latency,
                      std::optional<TimePoint> sent_at = std::nullopt,
                      std::optional<Duration> admission_latency = std::nullopt);
  // A zero RTT means this receipt page carries no new timing sample.
  // largest_received is the peer's high-water mark on the current path.
  void FeedbackReceived(TimePoint now, Duration rtt,
                        std::uint64_t largest_received = 0);
  void AcknowledgeSentAt(TimePoint sent_at);
  // Unique acknowledged wire bytes divided by a measurement interval. This
  // is a lower bound on capacity when the source is application limited.
  void ObserveDeliveryRate(TimePoint now, std::uint64_t bytes_per_second,
                           bool backlogged_interval = true);
  // A busy application queue is demand, not evidence of network congestion.
  // Set lower_blocked only for an actual stalled lower-transport write. Local
  // queue age by itself neither lowers the wire rate nor prohibits probing.
  // A sender is active while there is queued data or outstanding feedback.
  void Update(TimePoint now, Duration local_queue_age,
              bool lower_blocked = false, bool sender_active = true,
              std::optional<TimePoint> newest_in_flight = std::nullopt,
              bool has_demand = true);
  void ResetPath(TimePoint now);

  // window_* and history_limited are snapshots refreshed by Update(). Lifetime
  // counters, feedback state, and latest latency update with their
  // observations.
  [[nodiscard]] RateControllerMetrics const& metrics() const {
    return metrics_;
  }
  [[nodiscard]] std::uint64_t rate_bytes_per_second() const {
    return metrics_.rate;
  }

 private:
  struct Outcome {
    TimePoint completed_at;
    TimePoint sent_at;
    std::size_t payload_bytes;
    bool delivered_on_time;
    Duration latency;
  };
  struct LossSamples {
    std::size_t count{};
    std::size_t lost{};
    [[nodiscard]] bool Exceeds(std::uint32_t basis_points) const {
      return lost * 10000ULL > basis_points * static_cast<std::uint64_t>(count);
    }
  };
  struct RateLossSamples {
    LossSamples confirmed;
    LossSamples with_ack_gaps;
    bool has_ack_gaps{};
    std::size_t unconfirmed{};
  };

  void RefreshWindow(TimePoint now);
  void TrimHistory(TimePoint now);
  void TrimDelaySamples(TimePoint now);
  void RefreshPercentile(TimePoint now);
  void RefreshConstraints(Duration local_queue_age);
  [[nodiscard]] bool AtCurrentRate(TimePoint sent_at) const;
  [[nodiscard]] RateLossSamples LossAtCurrentRate(TimePoint now) const;
  bool TryLossProbe(TimePoint now, std::uint32_t step_basis_points);
  void RateChanged(TimePoint now);
  void DecreaseRate(std::uint64_t divisor);
  void IncreaseRate(std::uint64_t divisor = 20);
  void RecordTrendEvidence(TimePoint sent_at, bool delivered,
                           std::size_t payload_bytes, int gap_change);
  bool AckProgressStalled(TimePoint now, std::optional<TimePoint> newest_in_flight) const;
  void UpdateLossTrend(TimePoint now, bool lower_blocked, bool sender_active,
                       bool no_progress, bool has_demand);
  void ChangeTrendRate(TimePoint now, int basis_points);

  struct TrendBin {
    std::int64_t second{};
    std::size_t packets{}, lost{}, gaps{};
    std::uint64_t delivered_bytes{};
  };
  static constexpr std::size_t kTrendHistorySeconds = 32;
  using TrendHistory = std::array<TrendBin, kTrendHistorySeconds>;
  struct LossTrend {
    TrendHistory history{};
    TrendHistory current{};
    std::array<Duration, 16> rtts{};
    std::size_t rtt_count{}, rtt_next{};
    std::optional<std::int64_t> assessed_second;
    std::optional<TimePoint> goodput_hold_until;
    Duration reference_rtt{}, last_rtt{};
    unsigned elevated_intervals{};
    std::uint64_t previous_rate{};
    double previous_flow{}, previous_loss{};
    bool startup = true, confirming_reduction = false, checked_goodput = false;
  };

  Config config_;
  bool valid_{false};
  RateControllerMetrics metrics_;
  bool delivery_rate_from_backlog_{};
  std::deque<Outcome> outcomes_;
  bool history_changed_{false};
  std::optional<TimePoint> truncated_through_;
  std::optional<TimePoint> latest_uncertain_at_;
  std::optional<TimePoint> last_decrease_at_;
  std::multiset<TimePoint> ack_gap_origins_;
  std::deque<TimePoint> current_rate_unconfirmed_;
  TimePoint latest_time_;
  TimePoint path_started_at_;
  TimePoint last_control_at_;
  TimePoint last_feedback_at_;
  TimePoint latest_acknowledged_send_;
  TimePoint last_ack_progress_at_;
  std::uint64_t largest_received_{0};
  std::optional<TimePoint> feedback_expected_since_;
  TimePoint last_rate_change_at_;
  std::optional<Duration> loss_validation_window_;
  std::optional<TimePoint> loss_headroom_since_;
  std::optional<std::uint64_t> rate_before_loss_probe_;
  struct FailedLossRate {
    std::uint64_t rate;
    TimePoint observed_at;
  };
  std::optional<FailedLossRate> failed_loss_rate_;
  // Slow senders may need more than one time window for a usable sample.
  std::deque<bool> recent_rate_outcomes_;
  std::uint64_t outcome_generation_{0};
  std::uint64_t evaluated_generation_{0};
  bool stale_reduced_{false};
  bool feedback_timeout_pending_{false};
  std::uint32_t healthy_intervals_{0};
  Duration latest_latency_{0};
  Duration smoothed_feedback_rtt_{0};
  Duration feedback_rtt_variation_{0};
  bool pending_latency_violation_{false};
  Duration last_queue_age_{0};
  Duration last_reduced_queue_age_{0};
  std::size_t window_lost_packets_{0};
  struct DelaySample {
    TimePoint observed_at;
    Duration path_latency;
    Duration admission_latency;
  };
  std::deque<DelaySample> delay_samples_;
  bool percentile_path_has_headroom_{false};
  std::optional<TimePoint> delivery_rate_at_;
  LossTrend loss_trend_{};
};

}  // namespace ae::adaptive_datagram

#endif  // AE_SUPPORT_ADAPTIVE_DATAGRAM

#endif  // AETHER_ADAPTIVE_DATAGRAM_RATE_CONTROLLER_H_
