// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/adaptive_datagram/versioned_unordered_stream.h"
#include "aether/errors.h"

#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include <algorithm>
#  include <array>
#  include <cassert>
#  include <deque>
#  include <limits>
#  include <map>
#  include <set>
#  include <stdexcept>
#  include <tuple>
#  include <utility>
#  include <vector>

#  include "aether/client_messages/p2p_adaptive_datagram_stream.h"

namespace ae {
namespace {
// The first nibble is the wire version. Integers are little endian. A data
// frame is {tag, key, version, total_bytes, offset, bytes...}; a completion
// ACK carries one or more (key, version) pairs. Byte offsets survive a carrier
// MTU change.
constexpr std::uint8_t kData = 0x11;
constexpr std::uint8_t kComplete = 0x12;
constexpr std::uint8_t kCompleteBatch = 0x13;
constexpr std::size_t kFresh = 8;
constexpr std::size_t kHistory = 16;
using Receipt =
    std::pair<VersionedUnorderedStream::Key, VersionedUnorderedStream::Version>;
constexpr std::size_t kPrefix = 1 + 2 * sizeof(std::uint64_t);
constexpr std::size_t kDataHeader = kPrefix + 2 * sizeof(std::uint32_t);

template <typename T>
void Append(DataBuffer& buffer, T value) {
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    buffer.push_back(static_cast<std::uint8_t>(value & 0xffU));
    value >>= 8;
  }
}

template <typename T>
T Read(DataBuffer const& buffer, std::size_t offset) {
  T value{};
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    value |= static_cast<T>(buffer[offset + i]) << (i * 8);
  }
  return value;
}

class AckTimings {
 public:
  explicit AckTimings(Duration initial) : initial_{initial}, delay_{initial} {}

  void Reset() {
    count_ = next_ = 0;
    delay_ = initial_;
    dirty_ = false;
  }

  void Record(Duration sample) {
    window_[next_] = sample;
    next_ = (next_ + 1) % window_.size();
    count_ = std::min(count_ + 1, window_.size());
    dirty_ = true;
  }

  Duration delay() const {
    if (!dirty_) {
      return delay_;
    }
    dirty_ = false;
    auto sorted = window_;
    auto p95 = sorted.begin() + ((count_ * 95 + 99) / 100 - 1);
    std::nth_element(sorted.begin(), p95, sorted.begin() + count_);
    auto const margin = std::max(Duration{5ms}, *p95 / 8);
    delay_ = *p95 + std::min(margin, Duration::max() - *p95);
    if (count_ < 4) {
      delay_ = std::max(delay_, initial_);
    }
    return delay_;
  }

  std::size_t count() const { return count_; }

 private:
  Duration initial_;
  mutable Duration delay_;
  mutable bool dirty_{};
  std::array<Duration, 100> window_{};
  std::size_t count_{}, next_{};
};

struct Assembly {
  explicit Assembly(std::size_t total)
      : bytes(total), present((total + 7ULL) / 8), remaining{total} {}

  bool Add(std::size_t offset, DataBuffer const& frame) {
    for (std::size_t i = kDataHeader; i != frame.size(); ++i, ++offset) {
      auto& group = present[offset / 8];
      auto const bit = static_cast<std::uint8_t>(1U << (offset % 8));
      if ((group & bit) == 0) {
        group |= bit;
        bytes[offset] = frame[i];
        --remaining;
      }
    }
    return remaining == 0;
  }

  DataBuffer bytes;
  DataBuffer present;
  std::size_t remaining;
};
}  // namespace

struct VersionedUnorderedStream::Impl : std::enable_shared_from_this<Impl> {
  using Deadlines = std::multimap<TimePoint, Key>;
  struct Sending {
    Version version;
    DataBuffer bytes;
    SendPriority priority;
    std::uint64_t published_ticket;
    std::uint64_t tracked_sequence{};
    // Retain the data attempt number after its transport receipt, so a
    // logical ACK can establish forward progress at other keys.
    std::uint64_t single_handoff{};
    bool gap_retry{};
    std::size_t offset{};
    std::optional<std::uint64_t> ready_ticket{};
    std::optional<Deadlines::iterator> deadline{};
    bool retry{};
    // Start a logical measurement once the entire original version is on
    // the transport. Never attribute a receipt to a particular retry.
    std::optional<TimePoint> first_full_handoff{};
    std::optional<TimePoint> last_retry_handoff{};
    bool mixed_route{};
    std::optional<TimePoint> wait_from{};
    Duration backoff{};
  };
  struct Receiving {
    Version version{};
    std::optional<Version> complete;
    std::optional<Assembly> assembly;
    std::optional<DataBuffer> to_deliver;
  };
  struct PendingReceipt {
    Version version;
    Duration interval;
    Deadlines::iterator due;
  };
  struct Attempt {
    Key key;
    Version version;
    std::size_t bytes;
    bool completion_ack;
    std::uint64_t sequence{};
    WriteAction* action{};
    std::vector<Receipt> fresh{};
    std::vector<Receipt> covered{};
  };

  template <typename Adaptive>
  static std::shared_ptr<Impl> Make(AeContext const& context,
                                    std::shared_ptr<Adaptive> lower,
                                    VersionedUnorderedConfig config,
                                    AdaptiveDatagramStream::Clock clock) {
    if (!lower || config.initial_retry_delay == Duration{} ||
        config.retry_delay_multiplier == 0 || config.max_keys == 0 ||
        config.max_buffered_bytes < config.max_value_bytes ||
        config.max_value_bytes > std::numeric_limits<std::uint32_t>::max()) {
      Raise<std::invalid_argument>(
          "Invalid VersionedUnorderedStream configuration");
    }
    auto self = std::make_shared<Impl>(context, config, std::move(clock));
    self->transport = lower;
    auto* adaptive = lower.get();
    self->write = [adaptive](DataBuffer&& frame,
                             std::uint64_t& seq) -> WriteAction& {
      return adaptive->WriteTracked(std::move(frame), seq);
    };
    self->generation = [adaptive] { return adaptive->path_generation(); };
    self->route = self->generation();
    auto weak = self->weak_from_this();
    self->subscriptions +=
        lower->out_data_event().Subscribe([weak](DataBuffer const& frame) {
          if (auto s = weak.lock()) {
            s->Receive(frame);
          }
        });
    self->subscriptions += lower->handoff_event().Subscribe(
        [weak](std::uint64_t sequence, TimePoint at) {
          if (auto s = weak.lock()) {
            s->HandedOff(sequence, at);
          }
        });
    self->subscriptions += lower->delivery_event().Subscribe(
        [weak](adaptive_datagram::DeliveryResult const& result) {
          if (auto s = weak.lock()) {
            s->ObserveDelivery(result);
          }
        });
    self->subscriptions += lower->stream_update_event().Subscribe([weak] {
      if (auto s = weak.lock()) {
        s->Pump();
      }
    });
    return self;
  }

  Impl(AeContext const& context, VersionedUnorderedConfig config,
       AdaptiveDatagramStream::Clock clock)
      : context{context},
        config{config},
        clock{clock ? std::move(clock) : AdaptiveDatagramStream::Clock{Now}},
        timings{config.initial_retry_delay},
        completions{config.initial_retry_delay},
        received{context},
        acknowledged{context} {}

  ~Impl() { CancelAttempt(); }

  void ObserveRoute() {
    auto const current = generation();
    if (current == route) {
      return;
    }
    route = current;
    report_flights.clear();
    receipt_deadlines.clear();
    for (auto& [key, receipt] : pending_receipts) {
      receipt.due = receipt_deadlines.emplace(clock(), key);
    }
    timings.Reset();
    completions.Reset();
    // Old samples and old deadlines describe the old path. Keep the values and
    // pending new work; give outstanding acknowledgements a fresh interval.
    auto const now = clock();
    deadlines.clear();
    tracked_attempts.clear();
    later_receipts.fill(0);
    examined_sequence = 0;
    for (auto& [key, item] : sending) {
      item.tracked_sequence = 0;
      item.single_handoff = 0;
      item.gap_retry = false;
      item.mixed_route = item.mixed_route ||
                         item.first_full_handoff.has_value() ||
                         item.offset != 0 || item.retry;
      item.backoff = Duration{};
      if (item.wait_from) {
        item.wait_from = now;
      }
      if (item.deadline) {
        item.deadline = deadlines.emplace(now + RetryDelay(), key);
      }
    }
  }

  void MarkReady(Key key, Sending& item) {
    // A matured retry competes by the age of the version. Fragments of
    // long messages still yield to other ready keys after each handoff.
    item.ready_ticket = item.offset == 0 ? item.published_ticket : ++ticket;
    ready.emplace(item.priority, *item.ready_ticket, key);
  }

  void RemoveReady(Key key, Sending& item) {
    if (item.ready_ticket) {
      ready.erase({item.priority, *item.ready_ticket, key});
      item.ready_ticket.reset();
    }
  }

  void CancelAttempt() {
    if (!active) {
      return;
    }
    auto* action = active->action;
    local_status.Reset();
    active.reset();
    if (action) {
      action->Stop();
    }
  }

  void ForgetAttempt(Sending& item) {
    if (item.tracked_sequence) {
      tracked_attempts.erase(item.tracked_sequence);
      item.tracked_sequence = 0;
    }
  }

  // Only first-time logical receipts of unrepeated versions provide
  // unambiguous evidence of the actual order of transport handoffs.
  void NoteProgress(Sending const& item) {
    if (item.mixed_route || item.last_retry_handoff || !item.single_handoff)
      return;
    auto number = item.single_handoff;
    for (auto& later : later_receipts) {
      if (number > later) std::swap(number, later);
    }
  }

  void RepairCoveredGaps(std::size_t budget) {
    auto const now = clock();
    auto const grace = timings.delay();
    auto it = tracked_attempts.upper_bound(examined_sequence);
    while (it != tracked_attempts.end() && it->first < later_receipts.back() &&
           budget) {
      auto const key = it->second;
      auto& item = sending.at(key);
      if (item.deadline && now < *item.wait_from + grace) break;
      examined_sequence = it->first;
      ++it;
      if (!item.deadline) continue;
      deadlines.erase(*item.deadline);
      item.deadline.reset();
      item.gap_retry = true;
      item.retry = true;
      item.offset = 0;
      MarkReady(key, item);
      --budget;
    }
  }

  void ObserveDelivery(adaptive_datagram::DeliveryResult const& result) {
    ObserveRoute();
    if (result.ack_timing && route == result.ack_timing->path_generation) {
      timings.Record(result.ack_timing->round_trip);
    }
    auto report = report_flights.find(result.sequence);
    if (report != report_flights.end()) {
      if (result.status == adaptive_datagram::DeliveryStatus::kDelivered) {
        for (auto const& [key, version] : report->second) {
          auto pending = pending_receipts.find(key);
          if (pending != pending_receipts.end() &&
              pending->second.version == version) {
            receipt_deadlines.erase(pending->second.due);
            pending_receipts.erase(pending);
          }
        }
      }
      report_flights.erase(report);
      Pump();
      return;
    }
    auto track = tracked_attempts.find(result.sequence);
    if (track == tracked_attempts.end()) return;
    auto const key = track->second;
    auto& item = sending.at(key);
    ForgetAttempt(item);
    if (item.gap_retry && item.ready_ticket &&
        result.status == adaptive_datagram::DeliveryStatus::kDelivered) {
      // The first copy made it while the inferred repair was queued.
      // Wait for logical completion. A transport ACK alone cannot finish it.
      RemoveReady(key, item);
      item.offset = item.bytes.size();
      item.gap_retry = false;
      item.retry = item.last_retry_handoff.has_value();
      Wait(key, item, *item.wait_from);
      Pump();
      return;
    }
    // kLost is the final verdict for this specific transport attempt.
    // A missing transport report, or an absent logical ACK, proves less.
    if ((result.status != adaptive_datagram::DeliveryStatus::kLost &&
         result.status != adaptive_datagram::DeliveryStatus::kLate) ||
        !item.deadline)
      return;
    deadlines.erase(*item.deadline);
    item.deadline.reset();
    item.wait_from.reset();
    item.offset = 0;
    item.retry = true;
    MarkReady(key, item);
    Pump();
  }

  void RemoveSending(Key key, Sending& item) {
    ForgetAttempt(item);
    RemoveReady(key, item);
    if (item.deadline) {
      deadlines.erase(*item.deadline);
    }
    if (active && !active->completion_ack && active->key == key) {
      CancelAttempt();
    }
    tx_bytes -= item.bytes.size();
    sending.erase(key);
  }

  WriteResult Publish(Key key, Version version, DataBuffer&& data,
                      SendPriority priority) {
    auto previous = sent_versions.find(key);
    if (previous != sent_versions.end() && version <= previous->second) {
      return WriteResult::kStaleVersion;
    }
    if (data.size() > config.max_value_bytes) {
      return WriteResult::kTooLarge;
    }
    auto it = sending.find(key);
    auto const old_bytes = it == sending.end() ? 0 : it->second.bytes.size();
    if ((previous == sent_versions.end() &&
         sent_versions.size() == config.max_keys) ||
        data.size() > config.max_buffered_bytes - (tx_bytes - old_bytes)) {
      return WriteResult::kNoCapacity;
    }
    if (it != sending.end()) {
      RemoveSending(key, it->second);
    }
    sent_versions[key] = version;
    tx_bytes += data.size();
    auto item =
        sending
            .emplace(key, Sending{version, std::move(data), priority, ++ticket})
            .first;
    MarkReady(key, item->second);
    Pump();
    return WriteResult::kAccepted;
  }

  bool SetPriority(Key key, Version version, SendPriority priority) {
    auto it = sending.find(key);
    if (it == sending.end() || it->second.version != version) {
      return false;
    }
    auto& item = it->second;
    if (item.ready_ticket) {
      ready.erase({item.priority, *item.ready_ticket, key});
      ready.emplace(priority, *item.ready_ticket, key);
    }
    item.priority = priority;
    return true;
  }

  Duration BaseRetryDelay() const {
    return std::max(timings.delay(), completions.delay());
  }

  Duration ScaleRetryDelay(Duration delay) const {
    return Duration{static_cast<Duration::rep>(std::min<std::uint64_t>(
        Duration::max().count(),
        std::uint64_t{delay.count()} * config.retry_delay_multiplier))};
  }

  Duration RetryDelay() const { return ScaleRetryDelay(BaseRetryDelay()); }

  TimePoint RetryAt(Sending const& item) const {
    return *item.wait_from +
           ScaleRetryDelay(std::max(BaseRetryDelay(), item.backoff));
  }

  void Wait(Key key, Sending& item, TimePoint from) {
    item.wait_from = from;
    item.deadline = deadlines.emplace(RetryAt(item), key);
  }

  void RecordCompletion(Sending const& item) {
    if (item.mixed_route || !item.first_full_handoff) {
      return;
    }
    // After a retransmission the ACK can be for either copy. Time since
    // the most recent handoff is a lower bound. Use it only to extend the
    // estimate; counting our own retry wait as service time inflates RTO
    // on a path with genuine packet loss.
    auto const from =
        item.last_retry_handoff.value_or(*item.first_full_handoff);
    auto const now = clock();
    if (now < from) {
      return;
    }
    auto const us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - from);
    auto const sample =
        std::min(us, std::chrono::microseconds{Duration::max()});
    if (!item.last_retry_handoff || sample > completions.delay()) {
      completions.Record(std::chrono::duration_cast<Duration>(sample));
    }
  }

  void HandedOff(std::uint64_t sequence, TimePoint at) {
    if (!active || sequence != active->sequence) {
      return;
    }
    auto const attempt = *active;
    local_status.Reset();
    active.reset();
    if (attempt.completion_ack) {
      auto const interval =
          std::clamp(timings.delay(), Duration{20ms}, Duration{100ms});
      for (auto const& [key, version] : attempt.fresh) {
        auto it = pending_receipts.find(key);
        if (it != pending_receipts.end()) {
          receipt_deadlines.erase(it->second.due);
        }
        pending_receipts.insert_or_assign(
            key, PendingReceipt{version, interval,
                                receipt_deadlines.emplace(at + interval, key)});
      }
      // Advance only timers actually due. Incidental overlap must not keep
      // postponing an unconfirmed receipt indefinitely.
      DeferDueReceipts(attempt.covered, at);
      report_flights.emplace(sequence, attempt.covered);
      // Older evicted attempts can no longer retire a receipt. The receipt
      // itself remains pending until a more recent copy succeeds.
      if (report_flights.size() > std::max<std::size_t>(config.max_keys, 16)) {
        report_flights.erase(report_flights.begin());
      }
      for (auto const& receipt : attempt.fresh) {
        history.push_back(receipt);
        if (history.size() > kHistory) history.pop_front();
      }
      for (auto const& [key, version] : attempt.fresh) {
        auto& state = receiving.at(key);
        if (state.complete == version && state.to_deliver) {
          auto data = std::move(*state.to_deliver);
          state.to_deliver.reset();
          rx_bytes -= data.size();
          received.Emit(key, version, data);
        }
      }
    } else {
      auto& item = sending.at(attempt.key);
      if (item.retry) {
        item.last_retry_handoff = at;
        if (item.offset == 0) {
          ++retry_rounds;
          // Limit only the extra backoff. A slower measured ACK path can
          // still raise the base timeout above four seconds.
          item.backoff = 2 * std::min(Duration{2s},
                                      std::max(item.backoff, BaseRetryDelay()));
        }
      }
      if (item.offset == 0 && attempt.bytes == item.bytes.size()) {
        ForgetAttempt(item);
        tracked_attempts.emplace(sequence, attempt.key);
        item.single_handoff = item.tracked_sequence = sequence;
        item.gap_retry = false;
      }
      item.wait_from.reset();
      item.offset += attempt.bytes;
      if (item.offset == item.bytes.size()) {
        if (!item.first_full_handoff) {
          item.first_full_handoff = at;
          item.last_retry_handoff.reset();
        }
        Wait(attempt.key, item, at);
      } else {
        MarkReady(attempt.key, item);
      }
    }
    Pump();
  }

  void DeferDueReceipts(std::vector<Receipt> const& covered, TimePoint at) {
    for (auto const& [key, version] : covered) {
      auto it = pending_receipts.find(key);
      if (it == pending_receipts.end() || it->second.version != version ||
          it->second.due->first > at)
        continue;
      auto& entry = it->second;
      receipt_deadlines.erase(entry.due);
      entry.interval = std::min(Duration{2s}, entry.interval * 2);
      entry.due = receipt_deadlines.emplace(at + entry.interval, key);
    }
  }

  void FailedBeforeHandoff(std::uint64_t sequence) {
    if (!active || active->sequence != sequence) {
      return;
    }
    auto const attempt = *active;
    local_status.Reset();
    active.reset();
    if (attempt.completion_ack) {
      DeferDueReceipts(attempt.covered, clock());
      for (auto const& [key, version] : attempt.fresh)
        RememberAck(key, version);
    } else {
      Wait(attempt.key, sending.at(attempt.key), clock());
    }
    Pump();
  }

  void Dispatch(DataBuffer frame, Attempt attempt) {
    auto& action = write(std::move(frame), attempt.sequence);
    if (attempt.sequence == 0) {
      return;
    }
    attempt.action = &action;
    active = attempt;
    last_was_ack = attempt.completion_ack;
    if (attempt.completion_ack) {
      for (auto const& receipt : attempt.fresh) {
        ack_order.pop_front();
        ack_queue.erase(receipt.first);
      }
    } else {
      RemoveReady(attempt.key, sending.at(attempt.key));
    }
    local_status = action.status_event().Subscribe(
        [weak = weak_from_this(),
         sequence = attempt.sequence](WriteAction::Status status) {
          if (status != WriteAction::Status::kSuccess) {
            if (auto s = weak.lock()) {
              s->FailedBeforeHandoff(sequence);
            }
          }
        });
  }

  void SendNext(std::size_t mtu) {
    if (mtu < kPrefix) {
      return;
    }
    // A queued retry may have waited behind other keys while a longer
    // completion delay was learned. Reconsider it before spending bandwidth.
    while (!ready.empty()) {
      auto const key = std::get<2>(*ready.begin());
      auto& item = sending.at(key);
      if (item.gap_retry || !item.wait_from || RetryAt(item) <= clock()) {
        break;
      }
      RemoveReady(key, item);
      item.deadline = deadlines.emplace(RetryAt(item), key);
    }
    // A continuously busy reverse direction and a busy local producer must
    // both make progress within the same Adaptive pacing budget.
    bool const data_ready = !ready.empty() && mtu > kDataHeader;
    auto const now = clock();
    bool const fresh_due =
        !ack_order.empty() && (ack_order.size() >= kFresh || now >= ack_due);
    bool const replay_due =
        !receipt_deadlines.empty() && receipt_deadlines.begin()->first <= now;
    if ((fresh_due || replay_due) && (!data_ready || !last_was_ack)) {
      auto const capacity =
          std::min(kFresh + kHistory, (mtu - 1) / (kPrefix - 1));
      Attempt attempt{0, 0, 0, true};
      if (fresh_due) {
        for (auto key : ack_order) {
          attempt.fresh.emplace_back(key, ack_queue.at(key));
          if (attempt.fresh.size() == std::min(kFresh, capacity)) break;
        }
      }
      attempt.covered = attempt.fresh;
      auto const limit =
          attempt.fresh.empty()
              ? capacity
              : std::min(capacity, attempt.fresh.size() + kHistory);
      auto append = [&](Receipt receipt) {
        if (std::find(attempt.covered.begin(), attempt.covered.end(),
                      receipt) == attempt.covered.end())
          attempt.covered.push_back(receipt);
      };
      for (auto it = receipt_deadlines.begin();
           it != receipt_deadlines.end() && it->first <= now &&
           attempt.covered.size() < limit;
           ++it) {
        append({it->second, pending_receipts.at(it->second).version});
      }
      if (!attempt.fresh.empty()) {
        for (auto it = history.rbegin();
             it != history.rend() && attempt.covered.size() < limit; ++it)
          append(*it);
      }
      DataBuffer frame{attempt.covered.size() == 1 ? kComplete
                                                   : kCompleteBatch};
      frame.reserve(1 + (kPrefix - 1) * attempt.covered.size());
      for (auto const& [key, version] : attempt.covered) {
        Append(frame, key);
        Append(frame, version);
      }
      Dispatch(std::move(frame), std::move(attempt));
      return;
    }
    if (!data_ready) {
      return;
    }
    auto const key = std::get<2>(*ready.begin());
    auto const& item = sending.at(key);
    auto const size =
        std::min(mtu - kDataHeader, item.bytes.size() - item.offset);
    DataBuffer frame;
    frame.reserve(kDataHeader + size);
    frame.push_back(kData);
    Append(frame, key);
    Append(frame, item.version);
    Append(frame, static_cast<std::uint32_t>(item.bytes.size()));
    Append(frame, static_cast<std::uint32_t>(item.offset));
    auto const* start = item.bytes.data() + item.offset;
    frame.insert(frame.end(), start, start + size);
    Dispatch(std::move(frame), {key, item.version, size, false});
  }

  void Schedule(TimePoint now) {
    bool const flush_pending = !active && !ack_order.empty() && ack_due > now;
    bool const replay_pending = !active && !receipt_deadlines.empty() &&
                                receipt_deadlines.begin()->first > now;
    if (deadlines.empty() && !flush_pending && !replay_pending) {
      timer.Reset();
      return;
    }
    auto nearest =
        deadlines.empty() ? TimePoint::max() : deadlines.begin()->first;
    if (replay_pending)
      nearest = std::min(nearest, receipt_deadlines.begin()->first);
    if (flush_pending) nearest = std::min(nearest, ack_due);
    if (timer && scheduled == nearest) {
      return;
    }
    scheduled = nearest;
    context.scheduler().DelayedTask(
        timer,
        [weak = weak_from_this()] {
          if (auto s = weak.lock()) {
            s->timer.Reset();
            s->Pump();
          }
        },
        nearest);
    assert(timer && "Versioned retry timer allocation failed");
  }

  void Pump() {
    ObserveRoute();
    auto const info = transport->stream_info();
    if (info.link_state != LinkState::kLinked) {
      timer.Reset();
      return;
    }
    auto const now = clock();
    while (!deadlines.empty() && deadlines.begin()->first <= now) {
      auto const key = deadlines.begin()->second;
      auto& item = sending.at(key);
      deadlines.erase(deadlines.begin());
      item.deadline.reset();
      auto const due = RetryAt(item);
      if (due > now) {
        item.deadline = deadlines.emplace(due, key);
        continue;
      }
      item.offset = 0;
      item.retry = true;
      MarkReady(key, item);
    }
    if (!active && info.is_writable) {
      SendNext(info.max_element_size);
    }
    Schedule(now);
  }

  void RememberAck(Key key, Version version) {
    auto [it, inserted] = ack_queue.try_emplace(key, version);
    if (inserted) {
      if (ack_order.empty()) ack_due = clock() + Duration{2ms};
      ack_order.push_back(key);
    } else {
      it->second = std::max(it->second, version);
    }
  }

  void QueueAck(Key key, Version version) {
    if (!active || !active->completion_ack ||
        std::find(active->fresh.begin(), active->fresh.end(),
                  Receipt{key, version}) == active->fresh.end()) {
      RememberAck(key, version);
    }
    Pump();
  }

  void Receive(DataBuffer const& frame) {
    if (frame.size() < kPrefix) {
      return;
    }
    auto const key = Read<Key>(frame, 1);
    auto const version = Read<Version>(frame, 1 + sizeof(Key));
    if ((frame[0] == kComplete && frame.size() == kPrefix) ||
        (frame[0] == kCompleteBatch &&
         (frame.size() - 1) % (kPrefix - 1) == 0 &&
         (frame.size() - 1) / (kPrefix - 1) <= kFresh + kHistory)) {
      // Process the complete batch before dispatching any queued retries.
      std::array<Receipt, kFresh + kHistory> completed;
      std::size_t count = 0;
      ObserveRoute();
      for (std::size_t pos = 1; pos < frame.size(); pos += kPrefix - 1) {
        auto const key = Read<Key>(frame, pos);
        auto const version = Read<Version>(frame, pos + sizeof(Key));
        auto it = sending.find(key);
        if (it != sending.end() && it->second.version == version) {
          NoteProgress(it->second);
          RecordCompletion(it->second);
          RemoveSending(key, it->second);
          completed[count++] = {key, version};
        }
      }
      if (count) {
        // Each batch clocks at most two inferred repairs, all paced by
        // Adaptive. Repeated history cannot mint additional repair credit.
        RepairCoveredGaps(std::min<std::size_t>(2, count));
        Pump();
        for (std::size_t i = 0; i < count; ++i)
          acknowledged.Emit(completed[i].first, completed[i].second);
      }
      return;
    }
    if (frame[0] != kData || frame.size() < kDataHeader) {
      return;
    }
    auto const total = Read<std::uint32_t>(frame, kPrefix);
    auto const offset = Read<std::uint32_t>(frame, kPrefix + sizeof(total));
    auto const length = frame.size() - kDataHeader;
    if (total > config.max_value_bytes || offset > total ||
        length > total - offset || (length == 0 && total != 0)) {
      return;
    }

    auto it = receiving.find(key);
    if (it == receiving.end()) {
      if (receiving.size() == config.max_keys) {
        return;
      }
      it = receiving.try_emplace(key).first;
    }
    auto& state = it->second;
    if (state.complete == version) {
      QueueAck(key, version);
      return;
    }
    if (version < state.version) {
      return;
    }
    if (state.version < version) {
      if (state.assembly) {
        rx_bytes -= state.assembly->bytes.size();
        state.assembly.reset();
      }
      if (state.to_deliver) {
        rx_bytes -= state.to_deliver->size();
        state.to_deliver.reset();
      }
      state.version = version;
    }
    if (!state.assembly) {
      if (total > config.max_buffered_bytes - rx_bytes) {
        return;
      }
      state.assembly.emplace(total);
      rx_bytes += total;
    }
    if (state.assembly->bytes.size() != total ||
        !state.assembly->Add(offset, frame)) {
      return;
    }
    state.to_deliver.emplace(std::move(state.assembly->bytes));
    state.assembly.reset();
    state.complete = version;
    QueueAck(key, version);
  }

  AeContext context;
  VersionedUnorderedConfig config;
  AdaptiveDatagramStream::Clock clock;
  AckTimings timings;
  AckTimings completions;
  ReceivedEvent received;
  AcknowledgedEvent acknowledged;
  std::shared_ptr<ByteIStream> transport;
  std::function<WriteAction&(DataBuffer&&, std::uint64_t&)> write;
  std::function<std::uint64_t()> generation;
  std::uint64_t route{}, ticket{}, retry_rounds{};
  std::size_t tx_bytes{}, rx_bytes{};
  std::map<Key, Version> sent_versions;
  std::map<Key, Sending> sending;
  std::set<std::tuple<SendPriority, std::uint64_t, Key>> ready;
  Deadlines deadlines;
  std::map<std::uint64_t, Key> tracked_attempts;
  std::array<std::uint64_t, 3> later_receipts{};
  std::uint64_t examined_sequence{};
  std::map<Key, Receiving> receiving;
  std::map<Key, Version> ack_queue;
  std::deque<Key> ack_order;
  std::deque<Receipt> history;
  TimePoint ack_due{};
  std::map<Key, PendingReceipt> pending_receipts;
  Deadlines receipt_deadlines;
  std::map<std::uint64_t, std::vector<Receipt>> report_flights;
  bool last_was_ack{};
  std::optional<Attempt> active;
  TimePoint scheduled{};
  TaskSubscription timer;
  Subscription local_status;
  MultiSubscription subscriptions;
};

VersionedUnorderedStream::VersionedUnorderedStream(
    AeContext const& context, std::shared_ptr<AdaptiveDatagramStream> transport,
    VersionedUnorderedConfig config, AdaptiveDatagramStream::Clock clock)
    : impl_{Impl::Make(context, std::move(transport), config,
                       std::move(clock))} {}
VersionedUnorderedStream::VersionedUnorderedStream(
    AeContext const& context,
    std::shared_ptr<P2pAdaptiveDatagramStream> transport,
    VersionedUnorderedConfig config, AdaptiveDatagramStream::Clock clock)
    : impl_{Impl::Make(context, std::move(transport), config,
                       std::move(clock))} {}
VersionedUnorderedStream::~VersionedUnorderedStream() = default;

VersionedUnorderedStream::WriteResult VersionedUnorderedStream::Write(
    Key key, Version version, DataBuffer&& data, SendPriority priority) {
  return impl_->Publish(key, version, std::move(data), priority);
}
bool VersionedUnorderedStream::SetPriority(Key key, Version version,
                                           SendPriority priority) {
  return impl_->SetPriority(key, version, priority);
}
VersionedUnorderedStream::ReceivedEvent const&
VersionedUnorderedStream::received_event() const {
  return impl_->received;
}
VersionedUnorderedStream::AcknowledgedEvent const&
VersionedUnorderedStream::acknowledged_event() const {
  return impl_->acknowledged;
}
VersionedUnorderedStatistics VersionedUnorderedStream::statistics() const {
  return {impl_->RetryDelay(),        impl_->timings.count(),
          impl_->sending.size(),      impl_->retry_rounds,
          impl_->completions.count(), impl_->completions.delay()};
}
}  // namespace ae
#endif  // AE_SUPPORT_ADAPTIVE_DATAGRAM
