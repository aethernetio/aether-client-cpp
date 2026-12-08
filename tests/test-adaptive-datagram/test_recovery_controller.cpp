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

#include <cstddef>
#include <cstdint>

#include "aether/adaptive_datagram/adaptive_datagram_config.h"
#include "aether/adaptive_datagram/rate_controller.h"
#include "aether/clock.h"

namespace ae::test_recovery_controller {
using adaptive_datagram::Config;
using adaptive_datagram::RateController;

TimePoint At(std::uint32_t milliseconds) {
  return TimePoint{} + std::chrono::milliseconds{milliseconds};
}

void LossCohort(RateController& controller, std::uint32_t completed_ms,
                std::uint32_t sent_ms, std::size_t count = 20) {
  for (std::size_t i = 0; i < count; ++i) {
    controller.RecordOutcome(At(completed_ms), 800, false, Duration{20ms},
                             At(sent_ms));
  }
  controller.FeedbackReceived(At(completed_ms), Duration{40ms});
  controller.Update(At(completed_ms), Duration::zero());
}

void test_DelayedLossCohortCannotPunishTheNewRate() {
  Config config;
  RateController controller{config, At(0)};
  LossCohort(controller, 100, 50);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  // These results arrive later, but the packets were already in flight before
  // the rate changed. Retain their loss in W without treating the old batch as
  // evidence that the reduced rate is still too high.
  LossCohort(controller, 200, 60);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
  TEST_ASSERT_TRUE(controller.metrics().window_samples == 40);
  TEST_ASSERT_TRUE(controller.metrics().total_lost_packets == 40);
  TEST_ASSERT_EQUAL_UINT32(1000, controller.metrics().window_loss_per_mille);
  TEST_ASSERT_TRUE(controller.metrics().constraints_unmet);

  // One new failure does not qualify as an assessment of the reduced rate.
  LossCohort(controller, 300, 220, 1);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
  TEST_ASSERT_TRUE(controller.metrics().window_samples == 41);
  TEST_ASSERT_TRUE(controller.metrics().waiting_for_loss_sample);

  LossCohort(controller, 1100, 1050);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40960);
}

void test_RepeatedOldLatencyDoesNotReapplyBackoff() {
  Config config;
  RateController controller{config, At(0)};
  controller.FeedbackReceived(At(100), Duration{40ms});
  controller.ObserveLatency(Duration{150ms}, At(50));
  controller.Update(At(100), Duration::zero());
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  controller.FeedbackReceived(At(200), Duration{40ms});
  controller.ObserveLatency(Duration{150ms}, At(60));
  controller.Update(At(200), Duration::zero());
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  controller.FeedbackReceived(At(300), Duration{40ms});
  controller.ObserveLatency(Duration{150ms}, At(220));
  controller.Update(At(300), Duration::zero());
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40960);
}

void test_LossWindowStillUsesCompletionTimeAfterEpochFiltering() {
  Config config;
  config.loss_window = Duration{300ms};
  RateController controller{config, At(0)};
  LossCohort(controller, 100, 50);
  LossCohort(controller, 350, 60);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
  TEST_ASSERT_TRUE(controller.metrics().window_samples == 40);

  controller.FeedbackReceived(At(400), Duration{40ms});
  controller.Update(At(400), Duration::zero());
  TEST_ASSERT_TRUE(controller.metrics().window_samples == 20);
  TEST_ASSERT_EQUAL_UINT32(1000, controller.metrics().window_loss_per_mille);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  controller.FeedbackReceived(At(650), Duration{40ms});
  controller.Update(At(650), Duration::zero());
  TEST_ASSERT_TRUE(controller.metrics().window_samples == 0);
  TEST_ASSERT_FALSE(controller.metrics().window_valid);
  TEST_ASSERT_FALSE(controller.metrics().constraints_unmet);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
}

void test_FreshEpochBackoffsRespectConfiguredRateFloor() {
  Config config;
  config.loss_window = 200ms;
  config.min_rate_bytes_per_second = 40000;
  config.max_rate_bytes_per_second = 64000;
  RateController controller{config, At(0)};
  LossCohort(controller, 100, 50);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
  LossCohort(controller, 300, 250);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40960);
  LossCohort(controller, 500, 450);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40000);
  LossCohort(controller, 700, 650);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40000);
  TEST_ASSERT_TRUE(controller.metrics().constraints_unmet);
}

void test_DemandLimitedDeliveryEstimateDoesNotCapAHealthyPath() {
  Config config;
  RateController controller{config, At(0)};
  for (std::uint32_t now = 100; now <= 200; now += 100) {
    controller.ObserveDeliveryRate(At(now), 1000);
    for (int i = 0; i < 20; ++i) {
      controller.RecordOutcome(At(now), 800, true, Duration{20ms},
                               At(now - 50));
    }
    controller.FeedbackReceived(At(now), Duration{40ms});
    controller.Update(At(now), Duration::zero());
  }
  TEST_ASSERT_TRUE(controller.metrics().delivery_rate == 1000);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() >
                   config.initial_rate_bytes_per_second);
  TEST_ASSERT_FALSE(controller.metrics().constraints_unmet);
}

void test_ConfirmedCongestionCanUseFreshDeliveryRateToDrain() {
  Config config;
  RateController controller{config, At(0)};
  controller.ObserveDeliveryRate(At(100), 20000);
  LossCohort(controller, 100, 50);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 19000);
  TEST_ASSERT_TRUE(controller.metrics().constraints_unmet);
}

void test_IdleDeliverySampleCannotCapTheResponseToLossOrDelay() {
  Config config;
  RateController controller{config, At(0)};
  controller.ObserveDeliveryRate(At(100), 1000, false);
  LossCohort(controller, 100, 50);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  controller.FeedbackReceived(At(200), Duration{40ms});
  controller.ObserveLatency(Duration{150ms}, At(150));
  controller.Update(At(200), Duration::zero(), false, true);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 40960);
  TEST_ASSERT_TRUE(controller.metrics().delivery_rate == 1000);
}

void test_StablePathAboveDelayTargetCanRecover() {
  Config config;
  RateController controller{config, At(0)};
  controller.FeedbackReceived(At(100), Duration{40ms});
  auto const steady_delay = config.latency_target + Duration{50ms};
  controller.ObserveLatency(steady_delay, At(50));
  controller.Update(At(100), Duration::zero(), false, true);
  auto const reduced = controller.rate_bytes_per_second();
  TEST_ASSERT_TRUE(reduced < config.initial_rate_bytes_per_second);

  auto lowest_rate = reduced;
  for (std::uint32_t now = 200; now <= 900; now += 100) {
    for (std::size_t i = 0; i < config.min_samples; ++i) {
      controller.ObserveLatency(steady_delay, At(now - 20));
      controller.RecordOutcome(At(now), 800, true, steady_delay);
    }
    controller.FeedbackReceived(At(now), Duration{40ms});
    controller.Update(At(now), Duration::zero(), false, true);
    lowest_rate = std::min(lowest_rate, controller.rate_bytes_per_second());
  }
  auto const recovered = controller.rate_bytes_per_second();
  TEST_ASSERT_TRUE(recovered > lowest_rate);
  TEST_ASSERT_TRUE(controller.metrics().constraints_unmet);

  controller.ObserveLatency(steady_delay + config.latency_target, At(950));
  controller.FeedbackReceived(At(1000), Duration{40ms});
  controller.Update(At(1000), Duration::zero(), false, true);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() < recovered);
}

void test_MissingFeedbackAfterIdleUsesTheNewBurstTimeout() {
  Config config;
  RateController controller{config, At(0)};

  for (std::uint32_t now = 100; now <= 200; now += 100) {
    for (std::size_t i = 0; i < config.min_samples; ++i) {
      controller.RecordOutcome(At(now), 800, true, Duration{20ms});
    }
    controller.FeedbackReceived(At(now), Duration{40ms});
    controller.Update(At(now), Duration::zero(), false, true);
  }
  auto const learned = controller.rate_bytes_per_second();
  TEST_ASSERT_TRUE(learned > config.initial_rate_bytes_per_second);
  controller.Update(At(300), Duration::zero(), false, false);
  controller.Update(At(2000), Duration::zero(), false, true);
  TEST_ASSERT_FALSE(controller.metrics().feedback_stale);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == learned);

  // The application queue has drained, but this burst still needs an ACK.
  controller.Update(At(2600), Duration::zero(), false, true);
  TEST_ASSERT_TRUE(controller.metrics().feedback_stale);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == learned / 2);
  controller.Update(At(3200), Duration::zero(), false, true);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == learned / 2);
}

void test_LiveFeedbackWithoutNewReceiptsSlowsAnActiveSender() {
  Config config;
  RateController controller{config, At(0)};
  controller.AcknowledgeSentAt(At(20));
  for (std::uint32_t now = 100; now <= 1100; now += 100) {
    controller.FeedbackReceived(At(now), Duration{40ms});
    controller.Update(At(now), Duration::zero(), false, true, At(now - 1));
    TEST_ASSERT_FALSE(controller.metrics().feedback_stale);
    if (now <= 1000) {
      TEST_ASSERT_EQUAL_UINT64(config.initial_rate_bytes_per_second,
                               controller.rate_bytes_per_second());
    }
  }
  TEST_ASSERT_EQUAL_UINT64(1, controller.metrics().ack_progress_backoffs);
  TEST_ASSERT_EQUAL_UINT64(config.initial_rate_bytes_per_second / 2,
                           controller.rate_bytes_per_second());
  controller.FeedbackReceived(At(2500), Duration{40ms});
  controller.Update(At(2500), Duration::zero(), false, true, At(1110));
  TEST_ASSERT_EQUAL_UINT64(1, controller.metrics().ack_progress_backoffs);
  controller.AcknowledgeSentAt(At(2450));
  controller.FeedbackReceived(At(2600), Duration{40ms});
  controller.Update(At(2600), Duration::zero(), false, true, At(2599));
  TEST_ASSERT_EQUAL_UINT64(1, controller.metrics().ack_progress_backoffs);
}

void test_DelayedAdvancingReceiptsDoNotBackOffEitherMode() {
  for (bool control_latency : {true, false}) {
    Config config;
    config.control_latency = control_latency;
    config.latency_target = 3s;
    RateController controller{config, At(0)};
    // Simulate reports from a path with 1.4 s RTT, then an ACK train older
    // than the current RTT sample. Each page advances the receive watermark.
    for (unsigned ms = 100; ms <= 8000; ms += 100) {
      auto const watermark = ms >= 1500 ? (ms - 1400) / 100 : 0U;
      controller.FeedbackReceived(At(ms), ms <= 3000 ? Duration{1400ms} : Duration{40ms},
                                  watermark);
      controller.Update(At(ms), Duration{}, false, true, At(ms - 1));
    }
    TEST_ASSERT_EQUAL_UINT64(0, controller.metrics().ack_progress_backoffs);
    TEST_ASSERT_EQUAL_UINT64(config.initial_rate_bytes_per_second,
                             controller.rate_bytes_per_second());
  }
}

void test_StalledAckGetsAnotherRttAfterRateReduction() {
  Config config;
  RateController controller{config, At(0)};
  unsigned cuts = 0;
  unsigned previous_cut_ms = 2000;
  for (unsigned ms = 100; ms <= 6500; ms += 100) {
    auto const advancing = ms <= 2000;
    controller.FeedbackReceived(At(ms), advancing ? Duration{1400ms} : Duration{},
                                advancing ? ms / 100 : 20U);
    controller.Update(At(ms), Duration{}, false, true, At(ms - 1));
    if (controller.metrics().ack_progress_backoffs > cuts) {
      TEST_ASSERT_TRUE(ms >= previous_cut_ms + 1400);
      previous_cut_ms = ms;
      ++cuts;
    }
  }
  TEST_ASSERT_TRUE(cuts >= 2);
}

void test_StuckWatermarkAndReorderedReportsDoNotRefreshProgress() {
  for (bool control_latency : {true, false}) {
    Config config;
    config.control_latency = control_latency;
    config.latency_target = 3s;
    RateController controller{config, At(0)};
    for (unsigned ms = 100; ms <= 6000; ms += 100) {
      controller.FeedbackReceived(At(ms), Duration{100ms}, ms % 200 == 0 ? 42 : 41);
      controller.Update(At(ms), Duration{}, false, true, At(ms - 1));
    }
    TEST_ASSERT_TRUE(controller.metrics().ack_progress_backoffs > 0);
    TEST_ASSERT_TRUE(controller.rate_bytes_per_second() < config.initial_rate_bytes_per_second);
    // Fresh progress on a new path, including smaller sequence numbers.
    controller.ResetPath(At(6000));
    for (unsigned ms = 6100; ms <= 9000; ms += 100) {
      controller.FeedbackReceived(At(ms), Duration{40ms}, (ms - 6000) / 100);
      controller.Update(At(ms), Duration{}, false, true, At(ms - 1));
    }
    TEST_ASSERT_EQUAL_UINT64(0, controller.metrics().ack_progress_backoffs);
  }
}

void test_UnconfirmedCohortSlowsWithoutClaimingConfirmedLoss() {
  Config config;
  RateController controller{config, At(0)};
  for (std::size_t i = 0; i < 40; ++i) {
    controller.RecordOutcome(At(100), 800, true, Duration{20ms}, At(40));
  }
  controller.FeedbackReceived(At(100), Duration{40ms});
  controller.Update(At(100), Duration::zero());
  for (std::size_t i = 0; i < 10; ++i) {
    controller.RecordUnconfirmed(At(200), At(80));
  }
  controller.FeedbackReceived(At(200), Duration{40ms});
  controller.Update(At(200), Duration::zero());
  TEST_ASSERT_EQUAL_UINT64(1, controller.metrics().unconfirmed_backoffs);
  TEST_ASSERT_EQUAL_UINT64(0, controller.metrics().total_lost_packets);
  TEST_ASSERT_TRUE(controller.metrics().feedback_incomplete);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() <
                   config.initial_rate_bytes_per_second);
}

void test_StaleOrPreviousPathDeliveryEstimateCannotCapNewRate() {
  Config config;
  RateController controller{config, At(0)};
  controller.ObserveDeliveryRate(At(0), 20000);
  // The estimate is older than feedback_timeout, despite a fresh report now.
  LossCohort(controller, 600, 550);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);

  controller.ObserveDeliveryRate(At(700), 1000);
  controller.ResetPath(At(800));
  TEST_ASSERT_TRUE(controller.metrics().delivery_rate == 0);
  LossCohort(controller, 900, 850);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
}

void test_PreviousPathOriginsCannotBackOffTheResetPath() {
  Config config;
  RateController controller{config, At(0)};
  LossCohort(controller, 100, 50);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
  controller.ResetPath(At(500));
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 64000);

  LossCohort(controller, 600, 450);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 64000);
  controller.FeedbackReceived(At(700), Duration{40ms});
  controller.ObserveLatency(Duration{150ms}, At(450));
  controller.Update(At(700), Duration::zero());
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 64000);

  // Real evidence from the current path still has authority after the reset.
  LossCohort(controller, 800, 750);
  TEST_ASSERT_TRUE(controller.rate_bytes_per_second() == 51200);
}
}  // namespace ae::test_recovery_controller

int test_recovery_controller() {
  UNITY_BEGIN();
  RUN_TEST(ae::test_recovery_controller::test_LiveFeedbackWithoutNewReceiptsSlowsAnActiveSender);
  RUN_TEST(ae::test_recovery_controller::test_DelayedAdvancingReceiptsDoNotBackOffEitherMode);
  RUN_TEST(ae::test_recovery_controller::test_StalledAckGetsAnotherRttAfterRateReduction);
  RUN_TEST(ae::test_recovery_controller::test_StuckWatermarkAndReorderedReportsDoNotRefreshProgress);
  RUN_TEST(ae::test_recovery_controller::test_UnconfirmedCohortSlowsWithoutClaimingConfirmedLoss);
  RUN_TEST(ae::test_recovery_controller::
               test_DelayedLossCohortCannotPunishTheNewRate);
  RUN_TEST(ae::test_recovery_controller::
               test_RepeatedOldLatencyDoesNotReapplyBackoff);
  RUN_TEST(ae::test_recovery_controller::
               test_LossWindowStillUsesCompletionTimeAfterEpochFiltering);
  RUN_TEST(ae::test_recovery_controller::
               test_FreshEpochBackoffsRespectConfiguredRateFloor);
  RUN_TEST(ae::test_recovery_controller::
               test_DemandLimitedDeliveryEstimateDoesNotCapAHealthyPath);
  RUN_TEST(ae::test_recovery_controller::
               test_ConfirmedCongestionCanUseFreshDeliveryRateToDrain);
  RUN_TEST(ae::test_recovery_controller::
               test_IdleDeliverySampleCannotCapTheResponseToLossOrDelay);
  RUN_TEST(ae::test_recovery_controller::
               test_StablePathAboveDelayTargetCanRecover);
  RUN_TEST(ae::test_recovery_controller::
               test_MissingFeedbackAfterIdleUsesTheNewBurstTimeout);
  RUN_TEST(ae::test_recovery_controller::
               test_StaleOrPreviousPathDeliveryEstimateCannotCapNewRate);
  RUN_TEST(ae::test_recovery_controller::
               test_PreviousPathOriginsCannotBackOffTheResetPath);
  return UNITY_END();
}
