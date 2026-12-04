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

#include "aether/adaptive_datagram/rate_controller.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <vector>

namespace ae::adaptive_datagram {
namespace rate_controller_internal {

std::uint64_t SaturatingAdd(std::uint64_t first, std::uint64_t second) {
  return first > std::numeric_limits<std::uint64_t>::max() - second
             ? std::numeric_limits<std::uint64_t>::max()
             : first + second;
}

bool Elapsed(TimePoint now, TimePoint then, Duration interval) {
  // Convert the counts separately: signed now - then could overflow for the
  // full TimePoint range. Unsigned subtraction is exact for ordered timestamps.
  if (now < then) {
    return false;
  }
  auto const ticks =
      static_cast<std::uint64_t>(now.time_since_epoch().count()) -
      static_cast<std::uint64_t>(then.time_since_epoch().count());
  auto const interval_ticks =
      std::chrono::duration_cast<TimePoint::duration>(interval).count();
  return ticks >= static_cast<std::uint64_t>(interval_ticks);
}

}  // namespace rate_controller_internal

RateController::RateController(Config const& config, TimePoint now)
    : config_{config},
      valid_{config.Validate()},
      latest_time_{now},
      path_started_at_{now},
      last_control_at_{now},
      last_feedback_at_{now},
      latest_acknowledged_send_{now},
      feedback_expected_since_{now},
      last_rate_change_at_{now} {
  assert(valid_ && "Adaptive datagram configuration must be valid");
  metrics_.rate = valid_ ? config_.initial_rate_bytes_per_second : 0;
  metrics_.effective_loss_window = config_.loss_window;
}

void RateController::RecordOutcome(TimePoint completed_at,
                                   std::size_t payload_bytes,
                                   bool delivered_on_time, Duration latency,
                                   std::optional<TimePoint> sent_at) {
  if (!valid_) {
    return;
  }
  latest_time_ = std::max(latest_time_, completed_at);
  metrics_.total_outcomes =
      rate_controller_internal::SaturatingAdd(metrics_.total_outcomes, 1);
  if (delivered_on_time) {
    metrics_.delivered_bytes = rate_controller_internal::SaturatingAdd(
        metrics_.delivered_bytes, payload_bytes);
  } else {
    metrics_.total_lost_packets =
        rate_controller_internal::SaturatingAdd(metrics_.total_lost_packets, 1);
  }

  TrimHistory(latest_time_);
  if (rate_controller_internal::Elapsed(latest_time_, completed_at,
                                        config_.loss_window)) {
    return;
  }
  // Completion normally arrives in chronological order. Inserting by time also
  // makes delayed reports deterministic without corrupting the sliding window.
  auto const origin = sent_at.value_or(completed_at);
  Outcome outcome{completed_at, origin, payload_bytes, delivered_on_time, latency};
  history_changed_ = true;
  if (outcomes_.empty() || outcomes_.back().completed_at <= completed_at) {
    outcomes_.push_back(outcome);
  } else {
    auto const position =
        std::upper_bound(outcomes_.begin(), outcomes_.end(), completed_at,
                         [](TimePoint time, Outcome const& item) {
                           return time < item.completed_at;
                         });
    outcomes_.insert(position, outcome);
  }
  if (outcomes_.size() > config_.max_history_packets) {
    auto const evicted_at = outcomes_.front().completed_at;
    if (!truncated_through_ || evicted_at > *truncated_through_) {
      truncated_through_ = evicted_at;
    }
    outcomes_.pop_front();
  }
  if (!AtCurrentRate(origin)) {
    return;
  }
  if (loss_validation_window_) {
    recent_rate_outcomes_.push_back(delivered_on_time);
    if (recent_rate_outcomes_.size() > config_.min_samples) {
      recent_rate_outcomes_.pop_front();
    }
  }
  if (outcome_generation_ == std::numeric_limits<std::uint64_t>::max()) {
    // Preserve the new-sample distinction after counter saturation.
    outcome_generation_ = 1;
    evaluated_generation_ = 0;
  } else {
    ++outcome_generation_;
  }
  // Final outcomes mature after a feedback grace period. Their historical
  // latency belongs in the window but must not overwrite current path delay or
  // trigger a second fast reduction after the path has already recovered.
}

void RateController::RecordUnconfirmed(TimePoint completed_at,
                                       std::optional<TimePoint> sent_at) {
  if (!valid_) {
    return;
  }
  latest_time_ = std::max(latest_time_, completed_at);
  TrimHistory(latest_time_);
  if (rate_controller_internal::Elapsed(latest_time_, completed_at,
                                        config_.loss_window)) {
    return;
  }
  if (!latest_uncertain_at_ || completed_at > *latest_uncertain_at_) {
    latest_uncertain_at_ = completed_at;
  }
  if (sent_at && AtCurrentRate(*sent_at)) {
    current_rate_unconfirmed_.push_back(latest_time_);
    if (current_rate_unconfirmed_.size() > config_.max_history_packets) {
      current_rate_unconfirmed_.pop_front();
    }
  }
  metrics_.feedback_incomplete = true;
  metrics_.window_valid = false;
  healthy_intervals_ = 0;
  RefreshConstraints(last_queue_age_);
}

void RateController::RecordAckGap(TimePoint sent_at) {
  assert(valid_ && sent_at >= path_started_at_);
  ack_gap_origins_.insert(sent_at);
  metrics_.pending_ack_gaps = ack_gap_origins_.size();
}

void RateController::ResolveAckGap(TimePoint sent_at) {
  auto const gap = ack_gap_origins_.find(sent_at);
  assert(gap != ack_gap_origins_.end());
  if (gap != ack_gap_origins_.end()) {
    ack_gap_origins_.erase(gap);
  }
  metrics_.pending_ack_gaps = ack_gap_origins_.size();
}

bool RateController::AtCurrentRate(TimePoint sent_at) const {
  return sent_at >= path_started_at_ &&
         (last_rate_change_at_ == path_started_at_ || sent_at > last_rate_change_at_);
}

RateController::RateLossSamples RateController::LossAtCurrentRate(TimePoint now) const {
  auto const window = metrics_.effective_loss_window;
  RateLossSamples result;
  for (auto it = outcomes_.rbegin(); it != outcomes_.rend(); ++it) {
    if (rate_controller_internal::Elapsed(now, it->completed_at, window)) {
      break;
    }
    if (!AtCurrentRate(it->sent_at)) {
      continue;
    }
    ++result.confirmed.count;
    result.confirmed.lost += !it->delivered_on_time;
    if (!rate_controller_internal::Elapsed(now, it->sent_at, window)) {
      ++result.with_ack_gaps.count;
      result.with_ack_gaps.lost += !it->delivered_on_time;
    }
  }
  // The tentative numerator and denominator represent the same send-time
  // window. A hole retained until its deadline must not outweigh recent ACKs.
  for (auto it = ack_gap_origins_.rbegin(); it != ack_gap_origins_.rend(); ++it) {
    if (!AtCurrentRate(*it) || rate_controller_internal::Elapsed(now, *it, window)) {
      break;
    }
    ++result.with_ack_gaps.count;
    ++result.with_ack_gaps.lost;
    result.has_ack_gaps = true;
  }
  if (result.confirmed.count < config_.min_samples &&
      recent_rate_outcomes_.size() == config_.min_samples) {
    result.confirmed = {recent_rate_outcomes_.size(), static_cast<std::size_t>(
        std::count(recent_rate_outcomes_.begin(), recent_rate_outcomes_.end(), false))};
  }
  for (auto it = current_rate_unconfirmed_.rbegin(); it != current_rate_unconfirmed_.rend(); ++it) {
    if (rate_controller_internal::Elapsed(now, *it, window)) {
      break;
    }
    ++result.unconfirmed;
  }
  return result;
}

void RateController::RateChanged(TimePoint now) {
  last_rate_change_at_ = now;
  recent_rate_outcomes_.clear();
  current_rate_unconfirmed_.clear();
  metrics_.current_rate_samples = 0;
  metrics_.waiting_for_loss_sample = loss_validation_window_.has_value();
  loss_headroom_since_.reset();
  healthy_intervals_ = 0;
}

bool RateController::TryLossProbe(TimePoint now, std::uint32_t step_basis_points) {
  auto const step = std::max<std::uint64_t>(1, metrics_.rate * step_basis_points / 10000U);
  auto next = std::min(config_.max_rate_bytes_per_second, metrics_.rate + step);
  if (failed_loss_rate_ && rate_controller_internal::Elapsed(
                               now, failed_loss_rate_->observed_at,
                               std::max(*loss_validation_window_, Duration{3s}))) {
    failed_loss_rate_.reset();
  }
  if (failed_loss_rate_) {
    // Search between the current rate and the recently rejected one. Keep
    // testing for recovery once the old congestion evidence has aged out.
    if (failed_loss_rate_->rate <= metrics_.rate) {
      return false;
    }
    next = std::min(next, metrics_.rate + (failed_loss_rate_->rate - metrics_.rate) / 2);
  }
  if (next == metrics_.rate) {
    return false;
  }
  rate_before_loss_probe_ = metrics_.rate;
  metrics_.rate = next;
  loss_validation_window_ = metrics_.effective_loss_window;
  RateChanged(now);
  return true;
}

void RateController::ObserveLatency(Duration latency,
                                    std::optional<TimePoint> sent_at,
                                    std::optional<Duration> admission_latency) {
  if (!valid_) {
    return;
  }
  latest_latency_ = latency;
  metrics_.latest_latency = latency;
  auto const previous = metrics_.smoothed_latency;
  metrics_.smoothed_latency =
      delay_samples_.empty()
          ? latency
          : Duration{static_cast<Duration::rep>(
                (std::uint64_t{previous.count()} * 7 + latency.count()) / 8)};
  TrimDelaySamples(latest_time_);
  auto const end_to_end = admission_latency.value_or(latency);
  delay_samples_.push_back({latest_time_, latency, end_to_end});
  if (delay_samples_.size() > config_.max_history_packets) {
    delay_samples_.pop_front();
  }
  // A median baseline rejects both low jitter outliers and short queue spikes.
  // Comparing an average to the absolute minimum mistakes ordinary jitter for
  // a permanently growing queue.
  std::vector<Duration> delays;
  delays.reserve(delay_samples_.size());
  for (auto const& sample : delay_samples_) {
    delays.push_back(sample.path_latency);
  }
  auto middle = delays.begin() + static_cast<std::ptrdiff_t>(delays.size() / 2);
  std::nth_element(delays.begin(), middle, delays.end());
  metrics_.base_latency = *middle;
  if (!config_.control_latency) {
    return;
  }
  auto const fresh_origin =
      !sent_at || (*sent_at >= path_started_at_ &&
                   (!last_decrease_at_ || *sent_at > *last_decrease_at_));
  if (config_.latency_target_percentile) {
    // Check the whole cohort at the next control tick. A timely new sample
    // must not cause another reduction for a previously slow cohort.
    if (fresh_origin && end_to_end > config_.latency_target &&
        latency.count() >
            std::uint64_t{config_.latency_target.count()} * 4 / 5) {
      pending_latency_violation_ = true;
    }
    return;
  }
  // Small bursts well inside the latency budget should not cause repeated
  // multiplicative backoffs. Keep proactive queue control near the target.
  auto const near_target = metrics_.smoothed_latency.count() >=
                           std::uint64_t{config_.latency_target.count()} * 4 / 5;
  auto const growing_queue = near_target && metrics_.smoothed_latency.count() >
                                 std::uint64_t{metrics_.base_latency.count()} +
                                     config_.latency_target.count() / 10 &&
                             metrics_.smoothed_latency > previous;
  auto const over_target = latency > config_.latency_target &&
                           delay_samples_.size() < config_.min_samples;
  auto const excess_delay = latency > config_.latency_target &&
                            latency > metrics_.base_latency +
                                          config_.latency_target / 10;
  pending_latency_violation_ =
      pending_latency_violation_ ||
      ((over_target || excess_delay || growing_queue) && fresh_origin);
  RefreshConstraints(last_queue_age_);
}

void RateController::ObserveDeliveryRate(TimePoint now,
                                         std::uint64_t bytes_per_second,
                                         bool backlogged_interval) {
  if (!valid_ || bytes_per_second == 0 ||
      (delivery_rate_at_ && now <= *delivery_rate_at_)) {
    return;
  }
  metrics_.delivery_rate =
      std::min(bytes_per_second, config_.max_rate_bytes_per_second);
  delivery_rate_at_ = now;
  delivery_rate_from_backlog_ = backlogged_interval;
}

void RateController::FeedbackReceived(TimePoint now, Duration rtt) {
  if (!valid_ || now < last_feedback_at_) {
    return;
  }
  latest_time_ = std::max(latest_time_, now);
  last_feedback_at_ = now;
  metrics_.rtt = rtt;
  if (config_.auto_loss_window && rtt != Duration::zero()) {
    auto const previous = std::uint64_t{smoothed_feedback_rtt_.count()};
    smoothed_feedback_rtt_ = previous == 0 ? rtt : Duration{static_cast<Duration::rep>(
        (7 * previous + rtt.count()) / 8)};
  }
  metrics_.feedback_stale = false;
  stale_reduced_ = false;
  feedback_timeout_pending_ = false;
  RefreshConstraints(last_queue_age_);
}

void RateController::AcknowledgeSentAt(TimePoint sent_at) {
  latest_acknowledged_send_ = std::max(latest_acknowledged_send_, sent_at);
}

void RateController::Update(TimePoint now, Duration local_queue_age,
                            bool lower_blocked, bool sender_active,
                            std::optional<TimePoint> newest_in_flight) {
  if (!valid_) {
    return;
  }
  // Supplied clock regressions cannot prematurely expire the window or allow
  // additional control steps. The stream must establish a new clock epoch by
  // ResetPath if its clock changes discontinuously.
  latest_time_ = std::max(latest_time_, now);
  now = latest_time_;
  last_queue_age_ = local_queue_age;
  RefreshWindow(now);
  if (!sender_active) {
    feedback_expected_since_.reset();
  } else if (!feedback_expected_since_) {
    // A new burst gets a full feedback timeout, even after a long pause.
    feedback_expected_since_ = now;
    stale_reduced_ = false;
  }
  auto const feedback_reference = std::max(
      last_feedback_at_, feedback_expected_since_.value_or(last_feedback_at_));
  metrics_.feedback_stale = rate_controller_internal::Elapsed(
      now, feedback_reference, config_.feedback_timeout);
  RefreshConstraints(local_queue_age);
  // The last flight can expire between control steps. Keep its missing ACK
  // as evidence until the next step or a fresh feedback report.
  if (sender_active && metrics_.feedback_stale && !stale_reduced_) {
    feedback_timeout_pending_ = true;
  }
  if (!rate_controller_internal::Elapsed(now, last_control_at_,
                                         config_.control_interval)) {
    return;
  }
  last_control_at_ = now;
  if (config_.latency_target_percentile) {
    RefreshPercentile(now);
    RefreshConstraints(local_queue_age);
  }
  auto const new_outcomes = outcome_generation_ != evaluated_generation_;
  evaluated_generation_ = outcome_generation_;

  auto const queue_overdue = config_.control_latency && lower_blocked &&
                             local_queue_age > config_.DatagramLifetime();
  auto const queue_grew =
      queue_overdue && local_queue_age > last_reduced_queue_age_;
  if (!queue_overdue) {
    last_reduced_queue_age_ = Duration::zero();
  }
  auto const new_latency_violation =
      pending_latency_violation_ &&
      (!config_.latency_target_percentile ||
       (metrics_.percentile_latency > config_.latency_target &&
        !percentile_path_has_headroom_));
  pending_latency_violation_ = false;
  if (metrics_.feedback_stale || feedback_timeout_pending_) {
    healthy_intervals_ = 0;
    loss_headroom_since_.reset();
    if (feedback_timeout_pending_) {
      auto const previous_rate = metrics_.rate;
      DecreaseRate(2);
      rate_before_loss_probe_.reset();
      if (metrics_.rate < previous_rate) {
        last_decrease_at_ = now;
        RateChanged(now);
      }
      stale_reduced_ = true;
      feedback_timeout_pending_ = false;
    }
    return;
  }

  // Repeated receipt pages can keep feedback alive while acknowledging only
  // old packets. Bound the age of outstanding traffic sent under the current
  // allowance, without penalizing a paused or application-limited sender.
  auto const progress_origin = std::max({latest_acknowledged_send_, last_rate_change_at_,
                                         feedback_expected_since_.value_or(now)});
  auto const progress_timeout = std::max(config_.feedback_timeout,
                                        std::min(config_.loss_window, Duration{1s}));
  if (sender_active && newest_in_flight && metrics_.rate > config_.min_rate_bytes_per_second &&
      rate_controller_internal::Elapsed(*newest_in_flight, progress_origin, progress_timeout)) {
    if (rate_before_loss_probe_) {
      metrics_.rate = *rate_before_loss_probe_;
      rate_before_loss_probe_.reset();
    } else {
      DecreaseRate(2);
    }
    ++metrics_.ack_progress_backoffs;
    loss_validation_window_ = metrics_.effective_loss_window;
    last_decrease_at_ = now;
    RateChanged(now);
    return;
  }
  auto const samples = LossAtCurrentRate(now);
  auto const loss_limit = config_.LossLimitBasisPoints();
  auto validation_period = loss_validation_window_.value_or(Duration::zero());
  if (rate_before_loss_probe_) {
    // A probe can finish earlier than a backoff period if several feedback
    // rounds have elapsed at the higher rate and enough samples are in hand.
    auto const feedback_round = std::max(config_.control_interval, metrics_.rtt);
    if (feedback_round < validation_period / 3) {
      validation_period = feedback_round * 3;
    }
  }
  auto const assessment_due = !loss_validation_window_ ||
      rate_controller_internal::Elapsed(now, last_rate_change_at_, validation_period);
  auto const confirmed_enough = samples.confirmed.count >= config_.min_samples;
  metrics_.current_rate_samples = samples.confirmed.count;
  metrics_.waiting_for_loss_sample = loss_validation_window_ &&
                                     (!assessment_due || !confirmed_enough);
  auto const can_reduce = assessment_due && metrics_.rate > config_.min_rate_bytes_per_second;
  auto const loss_backoff = can_reduce && confirmed_enough && samples.confirmed.Exceeds(loss_limit);
  auto const early_backoff = can_reduce && samples.has_ack_gaps &&
      samples.with_ack_gaps.count >= config_.min_samples && samples.with_ack_gaps.Exceeds(loss_limit);
  auto const with_unconfirmed = LossSamples{samples.confirmed.count + samples.unconfirmed,
                                            samples.confirmed.lost + samples.unconfirmed};
  auto const unconfirmed_backoff = can_reduce && samples.unconfirmed != 0 &&
      with_unconfirmed.count >= config_.min_samples && with_unconfirmed.Exceeds(loss_limit);
  if (queue_grew || new_latency_violation || loss_backoff || early_backoff || unconfirmed_backoff) {
    auto const previous_rate = metrics_.rate;
    if (rate_before_loss_probe_ && !queue_grew && !new_latency_violation) {
      metrics_.rate = *rate_before_loss_probe_;
    } else {
      DecreaseRate(5);
    }
    rate_before_loss_probe_.reset();
    // A low instantaneous ACK rate during a burst is not a capacity estimate.
    // Keep tentative loss responses bounded to one rate step.
    if ((queue_grew || (loss_backoff && !loss_validation_window_)) &&
        delivery_rate_from_backlog_ && delivery_rate_at_ &&
        !rate_controller_internal::Elapsed(now, *delivery_rate_at_,
                                           config_.feedback_timeout)) {
      auto const drain_rate =
          metrics_.delivery_rate - metrics_.delivery_rate / 20;
      // ACK batching can make one short estimate arbitrarily low. Consecutive
      // congested intervals can still reduce a truly narrow path rapidly.
      metrics_.rate = std::max({config_.min_rate_bytes_per_second, previous_rate / 2,
                                std::min(metrics_.rate, drain_rate)});
    }
    if (metrics_.rate < previous_rate) {
      if (early_backoff) {
        ++metrics_.ack_gap_backoffs;
      }
      if (unconfirmed_backoff && !loss_backoff && !early_backoff) {
        ++metrics_.unconfirmed_backoffs;
      }
      if (loss_backoff || early_backoff || unconfirmed_backoff) {
        loss_validation_window_ = metrics_.effective_loss_window;
        failed_loss_rate_ = FailedLossRate{previous_rate, now};
      }
      last_decrease_at_ = now;
      last_reduced_queue_age_ = local_queue_age;
      RateChanged(now);
    }
    return;
  }

  // Keep the existing probe margin for thresholds divisible by one per mille.
  auto const loss_margin = loss_limit % 10 == 0
                               ? 10 * std::max(1U, loss_limit / 50)
                               : std::max(1U, loss_limit / 5);
  auto const safe_loss_limit = loss_limit > loss_margin ? loss_limit - loss_margin : 0;
  auto const healthy_loss = !samples.confirmed.Exceeds(safe_loss_limit) &&
                            !samples.with_ack_gaps.Exceeds(safe_loss_limit);
  auto const stable_above_target =
      delay_samples_.size() >= config_.min_samples &&
      metrics_.base_latency > config_.latency_target &&
      metrics_.smoothed_latency <=
          metrics_.base_latency + config_.latency_target / 10 &&
      latest_latency_ <= metrics_.base_latency + config_.latency_target / 10;
  auto const headroom_limit =
      std::uint64_t{config_.latency_target.count()} * 4 / 5;
  auto const healthy_delay =
      config_.latency_target_percentile
          ? percentile_path_has_headroom_ ||
                (metrics_.percentile_latency &&
                 *metrics_.percentile_latency <= config_.latency_target)
          : stable_above_target ||
                (metrics_.window_max_latency.count() <= headroom_limit &&
                 latest_latency_.count() <= headroom_limit);

  if (!healthy_loss || (config_.control_latency && !healthy_delay) ||
      lower_blocked || metrics_.history_limited ||
      metrics_.feedback_incomplete) {
    healthy_intervals_ = 0;
    loss_headroom_since_.reset();
    return;
  }
  if (loss_validation_window_) {
    // A lower rate can be healthy while delayed results from the overload
    // still arrive. They cannot trigger a second cut, but do preclude a probe
    // until the configured recent history is back within the budget.
    auto const recent_losses = std::count_if(outcomes_.begin(), outcomes_.end(),
        [](Outcome const& outcome) { return !outcome.delivered_on_time; });
    if (LossSamples{outcomes_.size(), static_cast<std::size_t>(recent_losses)}.Exceeds(safe_loss_limit)) {
      loss_headroom_since_.reset();
      return;
    }
    if (metrics_.waiting_for_loss_sample || !new_outcomes) {
      if (outcomes_.empty() || rate_controller_internal::Elapsed(
                                   now, outcomes_.back().completed_at, *loss_validation_window_)) {
        loss_headroom_since_.reset();
      }
      return;
    }
    // Limit the size of clean probes for tighter loss budgets. Even a fully
    // utilized path might drop a fraction of the traffic added by a probe.
    auto const clean_step = std::clamp(loss_limit * 5U, 50U, 2500U);
    if (rate_before_loss_probe_ && samples.confirmed.lost == 0 &&
        !samples.has_ack_gaps && TryLossProbe(now, clean_step)) {
      // Clean, validated probes can recover an improved path quickly. Any
      // unsuccessful probe rolls back this step without another large cut.
      return;
    }
    if (!loss_headroom_since_) {
      loss_headroom_since_ = now;
      rate_before_loss_probe_.reset();
    }
    // Leave time for a complete validation window at the accepted rate before
    // making another small probe. A failed probe restores the accepted rate.
    if (rate_controller_internal::Elapsed(now, *loss_headroom_since_,
                                          std::max(*loss_validation_window_, Duration{1s}))) {
      TryLossProbe(now, std::min(clean_step, 500U));
    }
    return;
  }
  if (!sender_active || !new_outcomes) {
    healthy_intervals_ = 0;
    return;
  }
  if (!metrics_.window_valid) {
    healthy_intervals_ = 0;
    // A low-rate path may never collect min_samples in W. Requiring confidence
    // before every increase would deadlock recovery at the minimum rate. Make
    // a bounded exploratory increase only after fresh, loss-free end-to-end
    // evidence, and no more often than once per control interval. The window
    // remains explicitly low-confidence; empty windows and ACK-only traffic
    // cannot grow.
    auto const probe_interval = config_.control_interval;
    if (metrics_.window_samples != 0 && window_lost_packets_ == 0 &&
        metrics_.rate < config_.max_rate_bytes_per_second &&
        rate_controller_internal::Elapsed(now, last_rate_change_at_,
                                          probe_interval)) {
      IncreaseRate(5);
      RateChanged(now);
    }
    return;
  }
  // Recover the starting probe after a transient stall while the application
  // is backlogged. Probe once per RTT, only with a valid loss-free window.
  // Above the startup rate the normal additive probing cadence resumes.
  if (metrics_.rate < config_.initial_rate_bytes_per_second &&
      window_lost_packets_ == 0 &&
      rate_controller_internal::Elapsed(now, last_rate_change_at_,
                                        std::max(config_.control_interval, metrics_.rtt))) {
    IncreaseRate(2);
    metrics_.rate = std::min(metrics_.rate, config_.initial_rate_bytes_per_second);
    last_rate_change_at_ = now;
    healthy_intervals_ = 0;
    return;
  }
  if (++healthy_intervals_ >= 2) {
    healthy_intervals_ = 0;
    if (metrics_.rate < config_.max_rate_bytes_per_second) {
      IncreaseRate();
      RateChanged(now);
    }
  }
}

void RateController::ResetPath(TimePoint now) {
  outcomes_.clear();
  history_changed_ = false;
  truncated_through_.reset();
  latest_uncertain_at_.reset();
  last_decrease_at_.reset();
  ack_gap_origins_.clear();
  current_rate_unconfirmed_.clear();
  loss_validation_window_.reset();
  loss_headroom_since_.reset();
  rate_before_loss_probe_.reset();
  failed_loss_rate_.reset();
  recent_rate_outcomes_.clear();
  metrics_ = RateControllerMetrics{};
  metrics_.rate = valid_ ? config_.initial_rate_bytes_per_second : 0;
  metrics_.effective_loss_window = config_.loss_window;
  smoothed_feedback_rtt_ = Duration::zero();
  latest_time_ = now;
  path_started_at_ = now;
  last_control_at_ = now;
  last_feedback_at_ = now;
  latest_acknowledged_send_ = now;
  last_rate_change_at_ = now;
  feedback_expected_since_ = now;
  outcome_generation_ = 0;
  evaluated_generation_ = 0;
  stale_reduced_ = false;
  feedback_timeout_pending_ = false;
  healthy_intervals_ = 0;
  latest_latency_ = Duration::zero();
  pending_latency_violation_ = false;
  last_queue_age_ = Duration::zero();
  last_reduced_queue_age_ = Duration::zero();
  window_lost_packets_ = 0;
  delay_samples_.clear();
  percentile_path_has_headroom_ = false;
  delivery_rate_at_.reset();
  delivery_rate_from_backlog_ = false;
}

void RateController::TrimDelaySamples(TimePoint now) {
  auto const window = std::max(config_.loss_window, Duration{3s});
  while (!delay_samples_.empty() &&
         rate_controller_internal::Elapsed(
             now, delay_samples_.front().observed_at, window)) {
    delay_samples_.pop_front();
  }
}

void RateController::RefreshPercentile(TimePoint now) {
  TrimDelaySamples(now);
  auto const count = delay_samples_.size();
  metrics_.percentile_latency_samples = count;
  metrics_.percentile_latency.reset();
  percentile_path_has_headroom_ = false;
  if (count == 0) {
    return;
  }

  auto const rank = (count * *config_.latency_target_percentile + 99) / 100;
  auto const headroom_limit =
      std::uint64_t{config_.latency_target.count()} * 4 / 5;
  auto const baseline_limit = std::uint64_t{metrics_.base_latency.count()} +
                              config_.latency_target.count() / 10;
  std::vector<Duration> delays;
  delays.reserve(count);
  std::size_t within_headroom = 0;
  std::size_t near_baseline = 0;
  for (auto const& sample : delay_samples_) {
    delays.push_back(sample.admission_latency);
    if (sample.path_latency.count() <= headroom_limit) {
      ++within_headroom;
    }
    if (sample.path_latency.count() <= baseline_limit) {
      ++near_baseline;
    }
  }
  // A backlogged local producer can make end-to-end delay exceed its goal
  // on an otherwise healthy path. Cutting the wire rate would grow its queue.
  percentile_path_has_headroom_ = within_headroom >= rank;
  if (count >= config_.min_samples) {
    // A stable propagation floor close to the target can support more wire
    // throughput. If it already exceeds the target, allow one correction
    // before probing again. The observed constraint remains visible.
    if (near_baseline >= rank &&
        (metrics_.base_latency <= config_.latency_target ||
         last_decrease_at_)) {
      percentile_path_has_headroom_ = true;
    }
    auto pos = delays.begin() + static_cast<std::ptrdiff_t>(rank - 1);
    std::nth_element(delays.begin(), pos, delays.end());
    metrics_.percentile_latency = *pos;
  }
}

void RateController::TrimHistory(TimePoint now) {
  while (!outcomes_.empty() &&
         rate_controller_internal::Elapsed(now, outcomes_.front().completed_at,
                                           config_.loss_window)) {
    outcomes_.pop_front();
    history_changed_ = true;
  }
  if (truncated_through_ &&
      rate_controller_internal::Elapsed(now, *truncated_through_,
                                        config_.loss_window)) {
    truncated_through_.reset();
  }
  if (latest_uncertain_at_ &&
      rate_controller_internal::Elapsed(now, *latest_uncertain_at_,
                                        config_.loss_window)) {
    latest_uncertain_at_.reset();
  }
}

void RateController::RefreshWindow(TimePoint now) {
  TrimHistory(now);
  auto window = config_.loss_window;
  auto begin = outcomes_.begin();
  if (config_.auto_loss_window && smoothed_feedback_rtt_ != Duration::zero()) {
    auto const desired = std::max<std::uint64_t>(
        config_.feedback_timeout.count(), 8ULL * smoothed_feedback_rtt_.count());
    window = Duration{static_cast<Duration::rep>(
        std::min<std::uint64_t>(window.count(), desired))};
    begin = std::partition_point(begin, outcomes_.end(), [now, window](auto const& outcome) {
      return rate_controller_internal::Elapsed(now, outcome.completed_at, window);
    });
  }
  metrics_.effective_loss_window = window;
  metrics_.history_limited = truncated_through_ &&
      !rate_controller_internal::Elapsed(now, *truncated_through_, window);
  metrics_.feedback_incomplete = latest_uncertain_at_ &&
      !rate_controller_internal::Elapsed(now, *latest_uncertain_at_, window);
  auto const samples = static_cast<std::size_t>(outcomes_.end() - begin);
  history_changed_ |= metrics_.window_samples != samples;
  metrics_.window_samples = samples;
  metrics_.window_valid = metrics_.window_samples >= config_.min_samples &&
                          !metrics_.history_limited &&
                          !metrics_.feedback_incomplete;
  // One report can confirm thousands of packets at the same instant. Between
  // report batches and expiration, pacing ticks see the same outcome history.
  if (!history_changed_) {
    return;
  }
  history_changed_ = false;
  metrics_.window_delivered_bytes = 0;
  metrics_.window_max_latency = Duration::zero();
  window_lost_packets_ = 0;
  for (auto it = begin; it != outcomes_.end(); ++it) {
    auto const& outcome = *it;
    if (outcome.delivered_on_time) {
      metrics_.window_delivered_bytes = rate_controller_internal::SaturatingAdd(
          metrics_.window_delivered_bytes, outcome.payload_bytes);
    } else {
      ++window_lost_packets_;
    }
    metrics_.window_max_latency =
        std::max(metrics_.window_max_latency, outcome.latency);
  }
  // Report a conservative rounded-up diagnostic, but compare exact fractions
  // when making a rate decision or setting constraints_unmet.
  metrics_.window_loss_per_mille =
      metrics_.window_samples == 0
          ? 0
          : static_cast<std::uint32_t>(
                (window_lost_packets_ * 1000ULL + metrics_.window_samples - 1) /
                metrics_.window_samples);
}

void RateController::RefreshConstraints(Duration local_queue_age) {
  auto const observed_loss_over_target =
      metrics_.window_samples != 0 &&
      window_lost_packets_ * 10000ULL >
          config_.LossLimitBasisPoints() *
              static_cast<std::uint64_t>(metrics_.window_samples);
  auto const delay_over_target =
      config_.latency_target_percentile
          ? metrics_.percentile_latency > config_.latency_target
          : latest_latency_ > config_.latency_target ||
                metrics_.window_max_latency > config_.latency_target ||
                local_queue_age > config_.latency_target;
  metrics_.constraints_unmet = metrics_.feedback_stale ||
                               metrics_.feedback_incomplete ||
                               observed_loss_over_target ||
                               (config_.control_latency && delay_over_target);
}

void RateController::DecreaseRate(std::uint64_t divisor) {
  auto const step = std::max<std::uint64_t>(1, metrics_.rate / divisor);
  metrics_.rate = std::max(config_.min_rate_bytes_per_second,
                           metrics_.rate > step ? metrics_.rate - step : 0);
}

void RateController::IncreaseRate(std::uint64_t divisor) {
  auto const step = std::max<std::uint64_t>(1, metrics_.rate / divisor);
  metrics_.rate =
      std::min(config_.max_rate_bytes_per_second,
               rate_controller_internal::SaturatingAdd(metrics_.rate, step));
}

}  // namespace ae::adaptive_datagram
