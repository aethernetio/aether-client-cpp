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
      last_ack_progress_at_{now},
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
  if (!config_.control_latency) {
    RecordTrendEvidence(sent_at.value_or(completed_at), delivered_on_time,
                        payload_bytes, 0);
  }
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
  if (!config_.control_latency) {
    RecordTrendEvidence(sent_at, false, 0, 1);
  }
  metrics_.pending_ack_gaps = ack_gap_origins_.size();
}

void RateController::ResolveAckGap(TimePoint sent_at) {
  auto const gap = ack_gap_origins_.find(sent_at);
  assert(gap != ack_gap_origins_.end());
  if (gap != ack_gap_origins_.end()) {
    ack_gap_origins_.erase(gap);
    if (!config_.control_latency) {
      RecordTrendEvidence(sent_at, false, 0, -1);
    }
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
  if (!config_.control_latency) {
    loss_trend_.current = {};
    loss_trend_.checked_goodput = false;
  }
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

void RateController::FeedbackReceived(TimePoint now, Duration rtt,
                                      std::uint64_t largest_received) {
  if (!valid_ || now < last_feedback_at_) {
    return;
  }
  latest_time_ = std::max(latest_time_, now);
  last_feedback_at_ = now;
  if (largest_received > largest_received_) {
    largest_received_ = largest_received;
    last_ack_progress_at_ = now;
  }
  if (!config_.control_latency && rtt != Duration::zero()) {
    auto& trend = loss_trend_;
    trend.rtts[trend.rtt_next] = rtt;
    trend.rtt_next = (trend.rtt_next + 1) % trend.rtts.size();
    trend.rtt_count = std::min(trend.rtt_count + 1, trend.rtts.size());
  }
  if (rtt != Duration::zero()) {
    metrics_.rtt = rtt;
    auto const previous = std::uint64_t{smoothed_feedback_rtt_.count()};
    auto const sample = std::uint64_t{rtt.count()};
    auto const deviation = std::max(previous, sample) - std::min(previous, sample);
    feedback_rtt_variation_ = Duration{previous == 0 ? sample / 2 :
        (3ULL * feedback_rtt_variation_.count() + deviation) / 4};
    smoothed_feedback_rtt_ = previous == 0 ? rtt : Duration{static_cast<Duration::rep>(
        (7 * previous + rtt.count()) / 8)};
  }
  metrics_.feedback_stale = false;
  stale_reduced_ = false;
  feedback_timeout_pending_ = false;
  RefreshConstraints(last_queue_age_);
}

void RateController::AcknowledgeSentAt(TimePoint sent_at) {
  if (sent_at > latest_acknowledged_send_) {
    latest_acknowledged_send_ = sent_at;
    last_ack_progress_at_ = std::max({last_ack_progress_at_, latest_time_, sent_at});
  }
}

bool RateController::AckProgressStalled(
    TimePoint now, std::optional<TimePoint> newest_in_flight) const {
  if (!newest_in_flight || !feedback_expected_since_) {
    return false;
  }
  auto const base = std::max(config_.feedback_timeout, config_.control_latency
      ? std::min(config_.loss_window, Duration{1s}) : Duration{1s});
  auto const estimate = smoothed_feedback_rtt_.count() + 4ULL * feedback_rtt_variation_.count();
  auto const wait = std::max({std::uint64_t{base.count()}, std::uint64_t{metrics_.rtt.count()},
                              static_cast<std::uint64_t>(estimate)});
  auto const timeout = Duration{std::min<std::uint64_t>(wait, Duration::max().count())};
  auto const epoch = std::max(*feedback_expected_since_, last_rate_change_at_);
  // Require continued transmission in this rate epoch and no recent forward
  // progress observed locally. A slow but advancing ACK train is healthy.
  return rate_controller_internal::Elapsed(*newest_in_flight, epoch, timeout) &&
         rate_controller_internal::Elapsed(now, last_ack_progress_at_, timeout);
}

void RateController::Update(TimePoint now, Duration local_queue_age,
                            bool lower_blocked, bool sender_active,
                            std::optional<TimePoint> newest_in_flight,
                            bool has_demand) {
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
  auto const no_progress = sender_active && AckProgressStalled(now, newest_in_flight);
  if (!config_.control_latency) {
    UpdateLossTrend(now, lower_blocked, sender_active, no_progress, has_demand);
    return;
  }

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

  if (no_progress && metrics_.rate > config_.min_rate_bytes_per_second) {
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
      metrics_.rate = std::max(config_.min_rate_bytes_per_second,
                               std::min(metrics_.rate, drain_rate));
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
                               ? 10 * std::max<std::uint32_t>(1, loss_limit / 50)
                               : std::max<std::uint32_t>(1, loss_limit / 5);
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
    auto const clean_step = std::clamp<std::uint32_t>(loss_limit * 5, 50, 2500);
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
      TryLossProbe(now, std::min<std::uint32_t>(clean_step, 500));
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
  if (++healthy_intervals_ >= 2) {
    healthy_intervals_ = 0;
    if (metrics_.rate < config_.max_rate_bytes_per_second) {
      IncreaseRate();
      RateChanged(now);
    }
  }
}

void RateController::ResetPath(TimePoint now) {
  loss_trend_ = {};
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
  largest_received_ = 0;
  last_ack_progress_at_ = now;
  feedback_rtt_variation_ = Duration::zero();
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

void RateController::RecordTrendEvidence(TimePoint sent_at, bool delivered,
                                         std::size_t payload_bytes, int gap_change) {
  if (sent_at < path_started_at_) {
    return;
  }
  auto const second = std::chrono::floor<std::chrono::seconds>(sent_at)
                          .time_since_epoch().count();
  auto const latest_second = std::chrono::floor<std::chrono::seconds>(latest_time_)
                                 .time_since_epoch().count();
  // A late outcome stays observable, but must never evict a live trend bucket.
  if (latest_second - second >= static_cast<std::int64_t>(kTrendHistorySeconds)) {
    return;
  }
  auto const index = static_cast<std::uint64_t>(second) % kTrendHistorySeconds;
  auto update = [&](TrendHistory& bins) {
    auto& bin = bins[index];
    if (bin.second != second) {
      if (gap_change < 0) {
        return;
      }
      bin = TrendBin{second};
    }
    if (gap_change > 0) {
      ++bin.gaps;
    } else if (gap_change < 0) {
      if (bin.gaps != 0) {
        --bin.gaps;
      }
    } else {
      ++bin.packets;
      bin.lost += !delivered;
      if (delivered) {
        bin.delivered_bytes = rate_controller_internal::SaturatingAdd(
            bin.delivered_bytes, payload_bytes);
      }
    }
  };
  update(loss_trend_.history);
  // Update() changes the rate before the pacer issues sends with this timestamp.
  if (sent_at >= last_rate_change_at_) {
    update(loss_trend_.current);
  }
}

void RateController::ChangeTrendRate(TimePoint now, int basis_points) {
  auto const rate = metrics_.rate;
  auto const gain = static_cast<std::uint64_t>(basis_points < 0 ? -basis_points : basis_points);
  auto const step = std::max<std::uint64_t>(
      1, rate / 10000 * gain + rate % 10000 * gain / 10000);
  metrics_.rate = basis_points < 0
      ? std::max(config_.min_rate_bytes_per_second, rate > step ? rate - step : 0)
      : std::min(config_.max_rate_bytes_per_second,
                 rate_controller_internal::SaturatingAdd(rate, step));
  if (metrics_.rate != rate) {
    if (basis_points < 0) {
      last_decrease_at_ = now;
      loss_trend_.confirming_reduction = true;
    }
    RateChanged(now);
  }
}

void RateController::UpdateLossTrend(TimePoint now, bool lower_blocked,
                                     bool sender_active,
                                     bool no_progress, bool has_demand) {
  if (metrics_.feedback_stale || feedback_timeout_pending_ || no_progress) {
    if ((feedback_timeout_pending_ || no_progress) &&
        (!last_decrease_at_ || rate_controller_internal::Elapsed(now, *last_decrease_at_, 3s))) {
      loss_trend_.startup = false;
      ChangeTrendRate(now, -400);
      stale_reduced_ = true;
      feedback_timeout_pending_ = false;
      metrics_.ack_progress_backoffs += no_progress;
    }
    return;
  }
  auto const guard_us = std::clamp<std::uint64_t>(2ULL * metrics_.rtt.count(), 50000, 1000000);
  auto const end = std::chrono::floor<std::chrono::seconds>(now - std::chrono::microseconds{guard_us})
                       .time_since_epoch().count() - 1;
  auto& trend = loss_trend_;
  if (!sender_active || (trend.assessed_second && end <= *trend.assessed_second)) {
    return;
  }
  trend.assessed_second = end;
  auto bin_at = [](TrendHistory const& bins, std::int64_t second) -> TrendBin const* {
    auto const& bin = bins[static_cast<std::uint64_t>(second) % kTrendHistorySeconds];
    return bin.second == second ? &bin : nullptr;
  };
  auto const* latest = bin_at(trend.current, end);
  if (!latest || latest->packets + latest->gaps == 0) {
    metrics_.waiting_for_loss_sample = true;
    return;
  }
  auto const limit = config_.LossLimitBasisPoints() / 10000.0;
  std::size_t count = 0, lost = 0, bins = 0, high = 0;
  std::uint64_t delivered_bytes = 0;
  double weighted_age = 0, sampled_seconds = 0;
  auto const epoch_second = std::chrono::floor<std::chrono::seconds>(last_rate_change_at_);
  auto const first_bucket_fraction = 1 -
      std::chrono::duration<double>(last_rate_change_at_ - epoch_second).count();
  for (int age = 0; age < 4; ++age) {
    auto const* bin = bin_at(trend.current, end - age);
    if (!bin || bin->packets + bin->gaps == 0) {
      continue;
    }
    auto const sent = bin->packets + bin->gaps;
    auto const missing = bin->lost + bin->gaps;
    count += sent;
    lost += missing;
    ++bins;
    high += missing * 10000ULL > config_.LossLimitBasisPoints() *
                                static_cast<std::uint64_t>(sent);
    delivered_bytes = rate_controller_internal::SaturatingAdd(delivered_bytes, bin->delivered_bytes);
    weighted_age += double(age) * double(sent);
    sampled_seconds += bin->second == epoch_second.time_since_epoch().count()
        ? first_bucket_fraction : 1.0;
  }
  metrics_.current_rate_samples = count;
  metrics_.waiting_for_loss_sample = count < config_.min_samples;
  if (metrics_.waiting_for_loss_sample) {
    // At the minimum rate a short window may never fill. A clean, covered
    // cohort can support a bounded recovery step without claiming confidence.
    if (lost == 0 && has_demand && !lower_blocked && !metrics_.feedback_incomplete) {
      ChangeTrendRate(now, 200);
    }
    return;
  }
  auto const latest_count = latest->packets + latest->gaps;
  auto const latest_lost = latest->lost + latest->gaps;
  auto const latest_loss = double(latest_lost) / double(latest_count);
  auto const loss = double(lost) / double(count);
  auto const slope = count == latest_count ? 0 :
      (latest_loss - double(lost - latest_lost) / double(count - latest_count)) *
      double(count - latest_count) / weighted_age;
  auto const flow = double(delivered_bytes) / sampled_seconds;
  if (latest_loss > limit) {
    trend.startup = false;
    if (high >= 2 && loss > limit) {
      auto const scale = std::max(limit, 0.001);
      auto const slope_factor = 1 + std::clamp(slope / scale, -0.25, 0.50);
      auto cut = std::clamp((0.012 + 0.015 * (loss - limit) / scale) * slope_factor,
                            0.005, 0.045);
      // Provisional ACK gaps can clear after reordering. A larger step needs
      // sustained *final* losses in two previous send cohorts, as well as
      // excessive loss at the current rate. Include unresolved gaps in the
      // denominator only: they cannot qualify a cohort for this cut.
      auto severe_loss = std::min(latest_loss, loss);
      for (int age = 1; age <= 2; ++age) {
        auto const* bin = bin_at(trend.history, end - age);
        if (!bin || bin->packets < config_.min_samples) {
          severe_loss = 0;
          break;
        }
        severe_loss = std::min(severe_loss, double(bin->lost) /
                                                double(bin->packets + bin->gaps));
      }
      if (severe_loss > limit + std::max(0.15, limit * 0.5)) {
        // At steady delivery capacity, the fractional adjustment towards
        // the loss budget is (loss-limit)/(1-limit). Move partway there.
        auto const adjustment = 0.5 * (severe_loss - limit) / (1.0 - limit);
        cut = std::max(cut, std::min(0.15, adjustment));
      }
      if (latest->gaps) {
        ++metrics_.ack_gap_backoffs;
      }
      trend.previous_rate = metrics_.rate;
      trend.previous_loss = loss;
      trend.previous_flow = flow;
      ChangeTrendRate(now, -static_cast<int>(cut * 10000));
    }
    return;
  }

  if (trend.rtt_count) {
    auto rtts = trend.rtts;
    auto mid = rtts.begin() + static_cast<std::ptrdiff_t>(trend.rtt_count / 2);
    std::nth_element(rtts.begin(), mid,
                     rtts.begin() + static_cast<std::ptrdiff_t>(trend.rtt_count));
    auto const median = *mid;
    auto const reference = trend.reference_rtt.count();
    auto const elevated = std::uint64_t{median.count()} > reference + std::max<std::uint64_t>(30000, reference);
    auto const rising = std::uint64_t{median.count()} >
        std::uint64_t{trend.last_rtt.count()} + std::max<std::uint64_t>(12000, reference / 3);
    trend.elevated_intervals = elevated ? trend.elevated_intervals + 1 : 0;
    trend.last_rtt = median;
    if (reference && elevated && (rising || trend.elevated_intervals >= 2)) {
      if (trend.elevated_intervals >= 4 && bins >= 3 && loss <= limit * 0.75) {
        trend.reference_rtt = median;
        trend.elevated_intervals = 0;
      }
      return;
    }
    if (!reference || !elevated) {
      trend.reference_rtt = reference ? Duration{static_cast<Duration::rep>(
          (3ULL * reference + median.count()) / 4)} : median;
    }
  }
  auto const loss_at_edge = loss > 0 && (loss >= limit * 0.90 || (slope > 0 && latest_loss >= limit * 0.75));
  if (loss_at_edge) {
    trend.startup = false;
  }
  if (!has_demand || lower_blocked || metrics_.feedback_incomplete || loss_at_edge ||
      (bins < 2 && (trend.confirming_reduction || (loss > 0 && loss >= limit * 0.50)))) {
    return;
  }
  std::size_t total = 0, total_lost = 0;
  for (int age = 0; age < 30; ++age) {
    if (auto const* bin = bin_at(trend.history, end - age)) {
      total += bin->packets + bin->gaps;
      total_lost += bin->lost + bin->gaps;
    }
  }
  auto const recovering = total && double(total_lost) / double(total) > limit;
  if (recovering && (bins < 3 || loss > limit * 0.25 || slope > 0)) {
    return;
  }
  if (trend.goodput_hold_until && now < *trend.goodput_hold_until) {
    return;
  }
  auto const grew = metrics_.rate > trend.previous_rate && trend.previous_flow > 0;
  if (!trend.checked_goodput && bins >= 2 && grew && flow < trend.previous_flow * 1.005) {
    trend.checked_goodput = true;
    trend.goodput_hold_until = now + 6s;
    trend.startup = false;
    return;
  }
  auto const loss_gain = grew ? std::max(0.0, loss - trend.previous_loss) : 0.0;
  auto const headroom = limit > 0 ? std::clamp(1 - loss / (0.90 * limit), 0.0, 1.0) : 1.0;
  auto const rise_factor = limit > 0 ? std::clamp(1 - 2 * loss_gain / limit, 0.2, 1.0) : 1.0;
  auto const speedup = trend.startup && loss <= limit * 0.25 && !recovering && slope <= 0
      ? 850 * rise_factor : recovering ? 50 : 40 + 160 * headroom * rise_factor;
  trend.previous_rate = metrics_.rate;
  trend.previous_flow = flow;
  trend.previous_loss = loss;
  trend.confirming_reduction = false;
  ChangeTrendRate(now, static_cast<int>(speedup));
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
