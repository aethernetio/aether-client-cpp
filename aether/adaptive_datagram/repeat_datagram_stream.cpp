// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/adaptive_datagram/repeat_datagram_stream.h"
#include "aether/errors.h"

#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include <algorithm>
#  include <array>
#  include <bitset>
#  include <limits>
#  include <list>
#  include <stdexcept>
#  include <utility>

#  include "aether/client_messages/p2p_adaptive_datagram_stream.h"
#  include "aether/write_action/failed_write_action.h"

namespace ae {
namespace {
constexpr std::size_t kHeaderSize = 8;
constexpr std::size_t kReceiveWindow = 256;
constexpr auto kMaxAttempts = RepeatDatagramConfig::kMaxAttempts;
constexpr std::size_t kMaxPending = 32;
constexpr auto kMinSpacing = Duration{1ms};
constexpr auto kScheduleMargin = Duration{2ms};

DataBuffer Encode(std::uint64_t number, DataBuffer&& data) {
  std::array<std::uint8_t, kHeaderSize> header{};
  for (auto& byte : header) {
    byte = static_cast<std::uint8_t>(number & 255U);
    number >>= 8;
  }
  data.insert(data.begin(), header.begin(), header.end());
  return std::move(data);
}
}  // namespace

struct RepeatDatagramStream::Impl : std::enable_shared_from_this<Impl> {
  struct Pending {
    DataBuffer packet;
    TimePoint deadline;
    TimePoint due;
    Duration spacing;
    std::array<std::uint64_t, kMaxAttempts> attempts{};
    unsigned submitted{1};
  };

  template <typename Adaptive>
  static std::shared_ptr<Impl> Make(
      AeContext const& context, std::shared_ptr<Adaptive> lower,
      RepeatDatagramConfig config, AdaptiveDatagramStream::Clock clock) {
    if (!lower || config.max_attempts == 0 ||
        config.max_attempts > kMaxAttempts || config.latency_target == Duration{}) {
      Raise<std::invalid_argument>("Invalid RepeatDatagramStream configuration");
    }
    auto self = std::make_shared<Impl>(context, config, std::move(clock));
    self->transport = lower;
    auto* carrier = lower.get();
    self->write = [carrier](DataBuffer&& data, std::uint64_t& number,
                            std::optional<Duration> lifetime) -> WriteAction& {
      return carrier->WriteTracked(std::move(data), number, lifetime);
    };
    self->headroom = [carrier] { return carrier->statistics().queued == 0; };
    self->estimate = [carrier] {
      auto const& metrics = carrier->metrics();
      if (metrics.feedback_stale) { return Duration{}; }
      return std::max(metrics.rtt,
                      metrics.percentile_latency.value_or(metrics.smoothed_latency));
    };
    self->rx = lower->out_data_event().Subscribe(
        [weak = self->weak_from_this()](DataBuffer const& data) {
          if (auto s = weak.lock()) { s->Receive(data); }
        });
    self->outcomes = lower->delivery_event().Subscribe(
        [weak = self->weak_from_this()](auto const& result) {
          if (auto s = weak.lock()) { s->OnOutcome(result); }
        });
    return self;
  }

  Impl(AeContext const& context, RepeatDatagramConfig config,
       AdaptiveDatagramStream::Clock clock)
      : context{context}, config{config},
        clock{clock ? std::move(clock) : AdaptiveDatagramStream::Clock{Now}},
        output{context} {}

  StreamInfo Info() const {
    auto info = transport->stream_info();
    info.max_element_size -= std::min(info.max_element_size, kHeaderSize);
    info.rec_element_size -= std::min(info.rec_element_size, kHeaderSize);
    info.is_writable &= info.max_element_size != 0;
    return info;
  }

  Duration DeliveryEstimate() const {
    auto const measured = estimate();
    // Reserve a quarter of the initial budget until the first timing samples.
    return measured == Duration{} ? config.latency_target / 4 : measured;
  }

  WriteAction& Write(DataBuffer&& data) {
    auto const info = Info();
    if (!info.is_writable || data.empty() || data.size() > info.max_element_size ||
        sequence == std::numeric_limits<std::uint64_t>::max()) {
      if (!failed || failed->is_finished()) { failed.emplace(context); }
      return *failed;
    }

    auto packet = Encode(++sequence, std::move(data));
    auto const now = clock();
    auto const delivery = DeliveryEstimate();
    auto const slack = config.latency_target - std::min(delivery, config.latency_target);
    std::uint64_t first{};
    if (config.max_attempts == 1 || slack <= kScheduleMargin + kMinSpacing ||
        pending.size() == kMaxPending) {
      return write(std::move(packet), first, std::nullopt);
    }
    auto const spacing = std::max(kMinSpacing, (slack - kScheduleMargin) /
                                                  (config.max_attempts - 1));
    auto& action = write(DataBuffer{packet}, first, std::nullopt);
    if (first != 0) {
      Pending item{std::move(packet), now + config.latency_target,
                   now + spacing, spacing};
      item.attempts[0] = first;
      pending.push_back(std::move(item));
      Schedule();
    }
    return action;
  }

  void OnOutcome(adaptive_datagram::DeliveryResult const& result) {
    using Status = adaptive_datagram::DeliveryStatus;
    if (result.status == Status::kDelivered || result.status == Status::kCancelled ||
        result.status == Status::kLocalFailure || result.status == Status::kExpired) {
      auto const removed = std::erase_if(pending, [&](auto const& item) {
        if (result.status == Status::kDelivered) {
          return std::find(item.attempts.begin(), item.attempts.end(),
                           result.sequence) != item.attempts.end();
        }
        return item.attempts[0] == result.sequence;
      });
      if (removed) { Schedule(); }
    }
  }

  void ProcessCopies() {
    auto const now = clock();
    auto const delivery = DeliveryEstimate();
    for (auto it = pending.begin(); it != pending.end();) {
      auto& item = *it;
      if (item.due > now) { ++it; continue; }
      if (now + delivery >= item.deadline) {
        it = pending.erase(it);
        continue;
      }
      auto const info = transport->stream_info();
      if (info.is_writable && item.packet.size() <= info.max_element_size && headroom()) {
        auto& attempt = item.attempts[item.submitted++];
        write(DataBuffer{item.packet}, attempt,
              std::chrono::duration_cast<Duration>(item.deadline - now));
      }
      if (item.submitted == config.max_attempts ||
          now + item.spacing + delivery >= item.deadline) {
        it = pending.erase(it);
        continue;
      }
      // A late event or a full queue can consume an attempt's slot in time.
      // Never release multiple overdue copies together.
      item.due = now + item.spacing;
      ++it;
    }
    Schedule();
  }

  void Schedule() {
    auto const first = std::min_element(pending.begin(), pending.end(),
        [](auto const& left, auto const& right) { return left.due < right.due; });
    if (first == pending.end()) { task.Reset(); return; }
    if (task && first->due == scheduled) { return; }
    scheduled = first->due;
    if (!context.scheduler().DelayedTask(task, [weak = weak_from_this()] {
          if (auto self = weak.lock()) {
            self->task.Reset();
            self->ProcessCopies();
          }
        }, scheduled)) {
      pending.clear();
    }
  }

  void Receive(DataBuffer const& packet) {
    if (packet.size() <= kHeaderSize) { return; }
    std::uint64_t number{};
    for (std::size_t i = 0; i < kHeaderSize; ++i) {
      number |= static_cast<std::uint64_t>(packet[i]) << (8 * i);
    }
    if (number == 0) { return; }
    if (number > highest_received) {
      auto const shift = number - highest_received;
      seen <<= static_cast<std::size_t>(std::min<std::uint64_t>(shift, seen.size()));
      highest_received = number;
    }
    auto const age = highest_received - number;
    if (age >= seen.size() || seen.test(static_cast<std::size_t>(age))) { return; }
    seen.set(static_cast<std::size_t>(age));
    output.Emit(DataBuffer(packet.begin() + kHeaderSize, packet.end()));
  }

  AeContext context;
  RepeatDatagramConfig config;
  AdaptiveDatagramStream::Clock clock;
  std::shared_ptr<ByteIStream> transport;
  std::function<WriteAction&(DataBuffer&&, std::uint64_t&, std::optional<Duration>)> write;
  std::function<bool()> headroom;
  std::function<Duration()> estimate;
  OutDataEvent output;
  std::optional<FailedWriteAction> failed;
  std::list<Pending> pending;
  TaskSubscription task;
  Subscription rx;
  Subscription outcomes;
  TimePoint scheduled{};
  std::uint64_t sequence{};
  std::uint64_t highest_received{};
  std::bitset<kReceiveWindow> seen{};
};

RepeatDatagramStream::RepeatDatagramStream(
    AeContext const& context, std::shared_ptr<AdaptiveDatagramStream> transport,
    RepeatDatagramConfig config, AdaptiveDatagramStream::Clock clock)
    : impl_{Impl::Make(context, std::move(transport), config, std::move(clock))} {}
RepeatDatagramStream::RepeatDatagramStream(
    AeContext const& context, std::shared_ptr<P2pAdaptiveDatagramStream> transport,
    RepeatDatagramConfig config, AdaptiveDatagramStream::Clock clock)
    : impl_{Impl::Make(context, std::move(transport), config, std::move(clock))} {}
RepeatDatagramStream::~RepeatDatagramStream() = default;
WriteAction& RepeatDatagramStream::Write(DataBuffer&& data) {
  return impl_->Write(std::move(data));
}
StreamInfo RepeatDatagramStream::stream_info() const { return impl_->Info(); }
RepeatDatagramStream::StreamUpdateEvent const& RepeatDatagramStream::stream_update_event() {
  return impl_->transport->stream_update_event();
}
RepeatDatagramStream::OutDataEvent const& RepeatDatagramStream::out_data_event() {
  return impl_->output;
}
void RepeatDatagramStream::Restream() {
  auto impl = impl_;
  impl->task.Reset();
  impl->pending.clear();
  impl->transport->Restream();
}
}  // namespace ae
#endif
