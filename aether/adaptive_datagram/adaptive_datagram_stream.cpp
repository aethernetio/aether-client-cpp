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

#include "aether/adaptive_datagram/adaptive_datagram_stream.h"
#include "aether/transport/system_sockets/udp/udp_send_experiment.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <list>
#include <optional>
#include <type_traits>
#include <utility>

#include "aether/adaptive_datagram/adaptive_datagram_protocol.h"
#include "aether/adaptive_datagram/receipt_page.h"

namespace ae {
namespace adaptive_datagram_stream_internal {
using adaptive_datagram::Datagram;
using adaptive_datagram::Feedback;
using adaptive_datagram::ClockProbe;
using adaptive_datagram::ClockReply;
using adaptive_datagram::IAdaptiveDatagramApi;

std::uint64_t Micros(TimePoint time) {
  auto const us = std::chrono::duration_cast<std::chrono::microseconds>(
                      time.time_since_epoch())
                      .count();
  return static_cast<std::uint64_t>(std::max<std::int64_t>(0, us));
}

Duration Elapsed(TimePoint now, TimePoint before) {
  auto const us =
      std::chrono::duration_cast<std::chrono::microseconds>(now - before)
          .count();
  return Duration{static_cast<Duration::rep>(std::clamp<std::int64_t>(
      us, 0, std::numeric_limits<Duration::rep>::max()))};
}

std::int64_t LocalPeerTime(std::uint64_t remote, std::int64_t offset) {
  constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
  auto const value = static_cast<std::int64_t>(
      std::min(remote, static_cast<std::uint64_t>(kMax)));
  if (offset > 0 && value > kMax - offset) {
    return kMax;
  }
  return value + offset;
}

std::int64_t Difference(std::int64_t left, std::int64_t right) {
  constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
  constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
  if (right < 0 && left > kMax + right) {
    return kMax;
  }
  if (right > 0 && left < kMin + right) {
    return kMin;
  }
  return left - right;
}


class ApiSender final : public IAdaptiveDatagramApi {
 public:
  void Data(Datagram datagram) override {
    ClientMethod<&IAdaptiveDatagramApi::Data>(std::move(datagram));
  }
  void Report(Feedback feedback) override {
    ClientMethod<&IAdaptiveDatagramApi::Report>(std::move(feedback));
  }
  void Probe(ClockProbe probe) override {
    ClientMethod<&IAdaptiveDatagramApi::Probe>(probe);
  }
  void Reply(ClockReply reply) override {
    ClientMethod<&IAdaptiveDatagramApi::Reply>(reply);
  }
};

class PendingWrite final : public WriteAction {
 public:
  PendingWrite(AeContext const& context, Datagram packet, TimePoint deadline)
      : WriteAction{context}, packet{std::move(packet)}, deadline{deadline} {}
  void Stop() noexcept override { cancelled = true; }
  void Complete(Status status) {
    if (!is_finished() && !completing) {
      completing = true;
      SetStatus(status);
    }
  }
  Datagram packet;
  TimePoint deadline;
  bool submitted{false};
  bool cancelled{false};
  bool completing{false};
};

class RejectedWrite final : public WriteAction {
 public:
  RejectedWrite(AeContext const& context, std::weak_ptr<void> owner)
      : WriteAction{context} {
    task = context.scheduler().Task([this, owner = std::move(owner)] {
      auto const keep_alive = owner.lock();
      if (!keep_alive) {
        return;
      }
      task.Reset();
      SetStatus(Status::kFail);
    });
  }

 private:
  TaskSubscription task;
};
}  // namespace adaptive_datagram_stream_internal

struct AdaptiveDatagramStream::Impl : std::enable_shared_from_this<Impl> {
  using PendingWrite = adaptive_datagram_stream_internal::PendingWrite;
  using Datagram = adaptive_datagram::Datagram;
  using Feedback = adaptive_datagram::Feedback;
  using ClockProbe = adaptive_datagram::ClockProbe;
  using ClockReply = adaptive_datagram::ClockReply;
  using PeerClockEstimate = adaptive_datagram::PeerClockEstimate;
  using Status = adaptive_datagram::DeliveryStatus;
  using Result = adaptive_datagram::DeliveryResult;

  struct ApiReceiver final : adaptive_datagram::IAdaptiveDatagramApi {
    explicit ApiReceiver(Impl& impl) : impl{&impl} {}
    void Data(Datagram packet) override { impl->Receive(std::move(packet)); }
    void Report(Feedback feedback) override { impl->Receive(feedback); }
    void Probe(ClockProbe probe) override { impl->Receive(probe); }
    void Reply(ClockReply reply) override { impl->Receive(reply); }
    Impl* impl;
  };
  struct Flight {
    std::uint64_t sequence;
    std::uint64_t message_sequence;
    std::size_t size;
    TimePoint mature_at;
    TimePoint sent_at;
    TimePoint queued_at;
    bool on_time{false};
    bool confirmed_missing{false};
    bool ack_gap{false};
    bool reported_gap{false};
    Duration latency{0};
    Duration path_latency{0};
    std::size_t wire_bytes{0};
    bool holds_credit{true};
    TimePoint
        handed_at{};  // Later than the timestamp serialized into the frame.
  };

  Impl(AeContext const& context, adaptive_datagram::Config config, Clock clock)
      : context{context},
        config{config},
        clock{clock ? std::move(clock) : Clock{[] { return Now(); }}},
        controller{config.Validate() ? config : adaptive_datagram::Config{},
                   this->clock()},
        protocol{context},
        receiver{*this},
        updated{context},
        output{context},
        delivered{context},
        handed_off{context} {
    valid = config.Validate();
  }

  ~Impl() { Unlink(false); }

  template <typename Packet>
  DataBuffer Pack(Packet const& packet) {
    auto api = ApiContext<adaptive_datagram_stream_internal::ApiSender>{sender};
    if constexpr (std::is_same_v<Packet, Datagram>) {
      api->Data(packet);
    } else if constexpr (std::is_same_v<Packet, Feedback>) {
      api->Report(packet);
    } else if constexpr (std::is_same_v<Packet, ClockProbe>) {
      api->Probe(packet);
    } else {
      api->Reply(packet);
    }
    return DataBuffer{std::move(api)};
  }

  StreamInfo Info() const {
    auto info = lower != nullptr ? lower->stream_info() : StreamInfo{};
    info.is_reliable = false;
    // Conservative allowance for protocol IDs, lengths and timestamps. The
    // actual serialized size is checked again before every lower Write.
    auto const limit =
        std::min(info.max_element_size, config.max_datagram_size);
    info.max_element_size = limit > 96 ? limit - 96 : 0;
    info.rec_element_size = info.max_element_size;
    info.is_writable = valid && info.is_writable && info.max_element_size > 0 &&
                       Queued() < config.max_queue_packets;
    return info;
  }

  void ResetPath() {
    ++path_generation;
    previous_path_last_sequence = packet_sequence;
    data_deferred_by_feedback = false;
    path_started_at_ = clock();
    ResetClock();
    controller.ResetPath(path_started_at_);
    for (auto& flight : flights) {
      flight.ack_gap = false;
      flight.reported_gap = false;
    }
    if (flights.empty() && Queued() == 0) {
      controller.Update(path_started_at_, Duration{0}, false, false);
    }
    latest_path_latency = Duration{0};
    last_live_sample = 0;
    delivery_measurement_at_.reset();
    measurement_saw_idle_ = true;
    peer_measurement_at_ = 0;
    acknowledged_wire_bytes_ = 0;
  }

  void Link(ByteIStream& stream) {
    auto const epoch = link_epoch;
    Unlink();
    if (link_epoch != epoch + 1) {
      return;
    }
    lower = &stream;
    lower_link_state = stream.stream_info().link_state;
    data_sub = lower->out_data_event().Subscribe([this](
                                                     DataBuffer const& data) {
      auto const keep_alive = shared_from_this();
      if (data.empty() || data.size() > config.max_datagram_size) {
        ++stats.malformed;
        return;
      }
      // ApiParser assumes complete method bodies in Debug. Preflight bounded
      // datagrams through the non-asserting reader before invoking dispatch.
      auto archive = seri::BinaryArchive<MessageBuffer>{
          MessageBuffer{const_cast<DataBuffer&>(data)},  // NOLINT(*const-cast*)
          data.size()};
      MessageId id{};
      if (archive.Load(id).IsErr()) {
        ++stats.malformed;
        return;
      }
      bool complete = false;
      if (id == 3) {
        Datagram packet;
        complete = !archive.Load(packet).IsErr();
      } else if (id == 4) {
        Feedback packet;
        complete = !archive.Load(packet).IsErr();
      } else if (id == 6) {
        ClockProbe packet;
        complete = !archive.Load(packet).IsErr();
      } else if (id == 7) {
        ClockReply packet;
        complete = !archive.Load(packet).IsErr();
      }
      if (!complete || archive.buffer().read_offset != data.size()) {
        ++stats.malformed;
        return;
      }
      auto parser = ApiParser{protocol, data};
      if (!parser.Parse(receiver)) {
        ++stats.malformed;
      }
    });
    update_sub = lower->stream_update_event().Subscribe([this] {
      auto const keep_alive = shared_from_this();
      auto const state = lower->stream_info().link_state;
      if (state != lower_link_state) {
        lower_link_state = state;
        if (state == LinkState::kLinked) {
          ResetPath();
        } else {
          ResetClock();
        }
      }
      updated.Emit();
      Wake(clock());
    });
    ResetPath();
    next_send = clock();
    Wake(clock());
    updated.Emit();
  }

  void Unlink(bool notify = true) {
    auto const epoch = ++link_epoch;
    task.Reset();
    data_sub.Reset();
    update_sub.Reset();
    std::array<WriteAction*, 8> previous{};
    for (std::size_t i = 0; i < writes.size(); ++i) {
      auto& slot = writes[i];
      slot.subscription.Reset();
      previous[i] = slot.action;
      slot.action = nullptr;
      slot.pending = nullptr;
      slot.busy = false;
    }
    lower = nullptr;
    ResetClock();
    for (auto& flight : flights) {
      FinishFlight(flight);
    }
    flights.clear();
    flight_credit = 0;
    // Keep the deduplication/session history across carrier relinks. Changing
    // the peer session requires a new stream instance with a new local ID.
    for (auto* action : previous) {
      if (action != nullptr && !action->is_finished()) {
        action->Stop();
        if (epoch != link_epoch) {
          return;
        }
      }
    }
    // Cancel pending application writes asynchronously while the stream lives.
    // Destruction simply releases them, as with the other runtime streams.
    for (auto& write : pending) {
      write->cancelled = true;
      if (notify) {
        write->Complete(WriteAction::Status::kStop);
      }
      if (epoch != link_epoch) {
        return;
      }
    }
  }

  std::size_t Queued() const {
    return static_cast<std::size_t>(std::count_if(
        pending.begin(), pending.end(),
        [](auto const& w) { return !w->submitted && !w->is_finished(); }));
  }

  WriteAction& Write(DataBuffer&& data, std::uint64_t* tracked = nullptr,
                     std::optional<Duration> limit = std::nullopt) {
    if (tracked) { *tracked = 0; }
    auto const info = Info();
    if (!info.is_writable || data.empty() ||
        data.size() > info.max_element_size || (limit && *limit == Duration{}) ||
        sequence == std::numeric_limits<std::uint64_t>::max()) {
      ++stats.rejected;
      if (!failed || failed->is_finished()) {
        failed.emplace(context, weak_from_this());
      }
      return *failed;
    }
    auto const now = clock();
    auto const lifetime =
        std::min(config.DatagramLifetime(), limit.value_or(Duration::max()));
    Datagram packet{
        {adaptive_datagram_stream_internal::Micros(now), 0, lifetime.count()},
        config.session_id,
        config.stream_id,
        ++sequence,
        std::move(data),
        static_cast<std::uint16_t>(config.max_in_flight_packets)};
    pending.push_back(std::make_unique<PendingWrite>(context, std::move(packet),
                                                     now + lifetime));
    ++stats.accepted;
    if (tracked) { *tracked = sequence; }
    Wake(now);
    return *pending.back();
  }

  void Wake(TimePoint at) {
    if (!valid || lower == nullptr || (task && at >= scheduled_at)) {
      return;
    }
    task.Reset();
    scheduled_at = at;
    task = context.scheduler().DelayedTask(
        [weak = weak_from_this()] {
          if (auto self = weak.lock()) {
            self->task.Reset();
            self->Tick();
          }
        },
        at);
    assert(task && "Adaptive datagram task allocation failed");
  }

  void Outcome(std::uint64_t seq, std::size_t bytes, Status status,
               Duration latency, TimePoint now,
               Duration path_latency = Duration{0},
               std::optional<TimePoint> sent_at = std::nullopt,
               std::optional<Duration> ack_round_trip = std::nullopt) {
    // Producer overflow is reported separately: reducing the network rate in
    // response to producer queue expiry would make that same queue grow faster.
    if (status == Status::kDelivered || status == Status::kLost ||
        status == Status::kLate) {
      controller.RecordOutcome(now, bytes, status == Status::kDelivered ||
                                   (!config.control_latency && status == Status::kLate),
                               path_latency, sent_at);
    } else if (status == Status::kUnconfirmed) {
      controller.RecordUnconfirmed(now, sent_at);
    }
    switch (status) {
      case Status::kDelivered:
        ++stats.delivered;
        break;
      case Status::kLost:
        ++stats.lost;
        break;
      case Status::kUnconfirmed:
        ++stats.unconfirmed;
        break;
      case Status::kLate:
        ++stats.late;
        break;
      case Status::kExpired:
        ++stats.expired;
        break;
      case Status::kCancelled:
        ++stats.cancelled;
        break;
      case Status::kLocalFailure:
        ++stats.local_failures;
        break;
    }
    delivered.Emit(Result{
        seq, status, bytes, latency,
        ack_round_trip
            ? std::optional{Result::AckTiming{*ack_round_trip, path_generation}}
            : std::nullopt});
  }

  struct ActiveWrite {
    WriteAction* action{};
    PendingWrite* pending{};
    Subscription subscription;
    std::uint64_t generation{};
    bool busy{};
  };

  ActiveWrite* FreeSlot() {
    auto end = writes.begin() + write_limit;
    auto slot = std::find_if(writes.begin(), end,
                             [](auto const& w) { return !w.busy; });
    return slot == end ? nullptr : &*slot;
  }

  void ReleaseCredit(Flight& flight) {
    if (flight.holds_credit) {
      flight.holds_credit = false;
      --flight_credit;
    }
  }

  void FinishFlight(Flight& flight) {
    ReleaseCredit(flight);
    if (flight.ack_gap) {
      flight.ack_gap = false;
      controller.ResolveAckGap(flight.sent_at);
    }
  }

  bool AutoClock() const {
    return config.auto_clock_sync && config.peer_clock_offset_us == 0 &&
           config.peer_clock_uncertainty == Duration::zero();
  }

  void ResetClock() {
    clock_samples.fill(std::nullopt);
    next_clock_sample = 0;
    peer_clock.reset();
    last_clock_read.reset();
    clock_peer_session = 0;
    clock_probes.fill({});
    startup_probes = 0;
    pending_clock_reply.reset();
    last_peer_probe = 0;
    next_clock_probe = {};
    clock_followup_after = {};
    next_clock_reply = {};
  }

  void ObserveClockTime(TimePoint now) {
    if (last_clock_read && now < *last_clock_read) {
      // Local timestamps and all outstanding probes belonged to the old
      // timeline. A later visit to that time must not revive those samples.
      ResetClock();
      next_send = now;
      Wake(now);
    }
    last_clock_read = now;
  }

  static PeerClockEstimate DriftAdjusted(PeerClockEstimate estimate, TimePoint now) {
    // Widen by 1000 ppm for relative drift between exchanges, including
    // gradual OS clock corrections on either endpoint.
    auto const age = adaptive_datagram_stream_internal::Elapsed(now, estimate.measured_at);
    estimate.uncertainty += Duration{(age.count() + 999) / 1000};
    return estimate;
  }

  void SelectClockSample(TimePoint now) {
    peer_clock.reset();
    for (auto& sample : clock_samples) {
      if (!sample) {
        continue;
      }
      if (now - sample->measured_at >= std::chrono::seconds{20}) {
        sample.reset();
        continue;
      }
      auto const bound = DriftAdjusted(*sample, now).uncertainty;
      if (!peer_clock || bound < DriftAdjusted(*peer_clock, now).uncertainty ||
          (bound == DriftAdjusted(*peer_clock, now).uncertainty &&
           sample->measured_at > peer_clock->measured_at)) {
        peer_clock = *sample;
      }
    }
  }

  std::optional<PeerClockEstimate> ClockEstimate(TimePoint now) {
    if (!AutoClock()) {
      return PeerClockEstimate{config.peer_clock_offset_us,
                               config.peer_clock_uncertainty, path_started_at_};
    }
    ObserveClockTime(now);
    if (peer_clock && now - peer_clock->measured_at >= std::chrono::seconds{20}) {
      SelectClockSample(now);
    }
    // Normal data and ACK processing reads one cached sample, retaining its
    // original timestamp for drift and expiry even when newer probes arrive.
    return peer_clock ? std::optional{DriftAdjusted(*peer_clock, now)} : std::nullopt;
  }

  bool IsClockPeer(std::uint64_t session) const {
    return session != 0 &&
           (config.peer_session_id == 0 || session == config.peer_session_id) &&
           (peer_session == 0 || session == peer_session) &&
           (clock_peer_session == 0 || session == clock_peer_session);
  }

  void Receive(ClockProbe const& probe) {
    auto const now = clock();
    ObserveClockTime(now);
    if (lower_link_state != LinkState::kLinked || !IsClockPeer(probe.session) ||
        probe.stream != config.stream_id || probe.token == 0 ||
        probe.token <= last_peer_probe || now < next_clock_reply) {
      return;
    }
    last_peer_probe = probe.token;
    // Coalesce requests while the lower stream is blocked. The time spent
    // waiting to write the reply will be removed using its transmit stamp.
    pending_clock_reply = ClockReply{probe, config.session_id,
        adaptive_datagram_stream_internal::Micros(now), 0};
    Wake(now);
  }

  void Receive(ClockReply const& reply) {
    auto const now = clock();
    ObserveClockTime(now);
    auto const& probe = reply.probe;
    if (!AutoClock() || lower_link_state != LinkState::kLinked ||
        probe.session != config.session_id || probe.stream != config.stream_id ||
        !IsClockPeer(reply.responder_session) || probe.token == 0) {
      return;
    }
    auto& outstanding = clock_probes[probe.token % clock_probes.size()];
    if (outstanding.token != probe.token || outstanding.sent_at_us != probe.sent_at_us) {
      return;
    }
    outstanding = {};
    auto const t1 = probe.sent_at_us;
    auto const t2 = reply.received_at_us;
    auto const t3 = reply.replied_at_us;
    auto const t4 = adaptive_datagram_stream_internal::Micros(now);
    if (t4 < t1 || t3 < t2 || t3 - t2 > t4 - t1 || t4 - t1 > 10000000 ||
        t3 > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return;
    }
    // Nonnegative forward and reverse transit bound local-minus-peer offset
    // to [t1-t2, t4-t3]. Its midpoint estimates offset even with asymmetric
    // paths; the half-width includes all of that unmeasured asymmetry.
    auto const span = (t4 - t1) - (t3 - t2);
    auto const low = static_cast<std::int64_t>(t1) - static_cast<std::int64_t>(t2);
    auto const offset = low + static_cast<std::int64_t>(span / 2);
    auto const error = Duration{static_cast<Duration::rep>(
        (span + 1) / 2 + 2 + (t4 - t1 + 999) / 1000)};
    auto const prior = ClockEstimate(now);
    // Distinct offset intervals cannot belong to these clocks under the
    // configured drift allowance. Discard samples and outstanding replies
    // from before the step. An older reordered probe cannot establish a step.
    if (prior) {
      auto const diff = adaptive_datagram_stream_internal::Difference(offset, prior->offset_us);
      auto const tolerance = static_cast<std::int64_t>(error.count()) + prior->uncertainty.count();
      if (diff < -tolerance || diff > tolerance) {
        if (probe.token < newest_clock_sample_token) {
          return;
        }
        clock_samples.fill(std::nullopt);
        clock_probes.fill({});
      }
    }
    clock_peer_session = reply.responder_session;
    newest_clock_sample_token = std::max(newest_clock_sample_token, probe.token);
    clock_samples[next_clock_sample] = PeerClockEstimate{offset, error, now};
    next_clock_sample = (next_clock_sample + 1) % clock_samples.size();
    SelectClockSample(now);

    // A probe delayed by a large burst is a poor basis for one-way deadlines.
    // Try once more after the burst, at most once per normal refresh period.
    if (error > std::chrono::milliseconds{20} &&
        (!prior || error.count() > prior->uncertainty.count() * 4U ||
         peer_clock->uncertainty > std::chrono::milliseconds{100}) &&
        now >= clock_followup_after) {
      next_clock_probe = std::min(next_clock_probe, now + std::chrono::milliseconds{250});
      clock_followup_after = now + std::chrono::seconds{5};
    }
  }

  bool SendClockIfDue(TimePoint now) {
    if (lower_link_state != LinkState::kLinked ||
        (!pending_clock_reply && (!AutoClock() || now < next_clock_probe)) ||
        lower->stream_info().max_element_size < 64) {
      return false;
    }
    if (pending_clock_reply) {
      auto reply = *pending_clock_reply;
      pending_clock_reply.reset();
      reply.replied_at_us = adaptive_datagram_stream_internal::Micros(now);
      next_clock_reply = now + std::chrono::milliseconds{25};
      Submit(Pack(reply), nullptr, now, true);
      return true;
    }
    auto token = ++last_clock_token;
    if (token == 0) {
      token = ++last_clock_token;
    }
    ClockProbe probe{config.session_id, config.stream_id, token,
                     adaptive_datagram_stream_internal::Micros(now)};
    clock_probes[token % clock_probes.size()] = probe;
    if (startup_probes < 4) {
      ++startup_probes;
      next_clock_probe = now + std::chrono::milliseconds{200};
    } else {
      next_clock_probe = now + std::chrono::seconds{5};
    }
    Submit(Pack(probe), nullptr, now, true);
    return true;
  }

  void Submit(DataBuffer wire, PendingWrite* write, TimePoint now,
              bool clock_control = false) {
    auto const epoch = link_epoch;
    auto const bytes = wire.size();
    if (bytes > config.max_datagram_size ||
        bytes > lower->stream_info().max_element_size) {
      if (write != nullptr) {
        auto const seq = write->packet.sequence;
        auto it =
            std::find_if(flights.begin(), flights.end(),
                         [seq](auto const& f) { return f.sequence == seq; });
        if (it != flights.end()) {
          FinishFlight(*it);
          auto const f = *it;
          flights.erase(it);
          Outcome(f.message_sequence, f.size, Status::kLocalFailure,
                  Duration{0}, now);
          if (epoch != link_epoch) {
            return;
          }
        }
        write->Complete(WriteAction::Status::kFail);
      }
      ++stats.malformed;
      return;
    }
    auto const rate = controller.rate_bytes_per_second();
    if (write != nullptr && !flights.empty()) {
      flights.back().wire_bytes = bytes;
    }
    auto const spacing = std::chrono::microseconds{static_cast<std::int64_t>(
        std::max<std::uint64_t>(1, (bytes * 1000000ULL + rate - 1) / rate))};
    // Keep the wire schedule across late scheduler ticks. Limit catch-up to
    // one millisecond and at most four datagrams at the current rate.
    auto const credit = std::min(std::chrono::microseconds{1000}, spacing * 3);
    next_send = std::max(next_send, now - credit) + spacing;
    auto* slot = FreeSlot();
    assert(slot != nullptr);
    slot->busy = true;
    slot->pending = write;
    auto const generation = ++slot->generation;
    auto const producer = write ? flights.back().message_sequence : 0;
    auto const handed_at = write ? clock() : now;
    if (write) {
      flights.back().handed_at = handed_at;
    }
    auto& action = lower->Write(std::move(wire));
    if (epoch != link_epoch) {
      return;
    }
    slot->action = &action;
    slot->subscription = action.status_event().Subscribe(
        [this, bytes, slot, generation, clock_control](WriteAction::Status s) {
          if (!slot->busy || slot->generation != generation) {
            return;
          }
          auto const keep_alive = shared_from_this();
          auto const epoch = link_epoch;
          auto* pending_write = slot->pending;
          slot->action = nullptr;
          slot->pending = nullptr;
          slot->busy = false;
          slot->subscription.Reset();
          if (s == WriteAction::Status::kSuccess) {
            stats.wire_bytes += bytes;
            if (pending_write != nullptr) {
              ++stats.sent;
            } else if (!clock_control) {
              ++stats.feedback_sent;
            }
          }
          if (pending_write != nullptr) {
            if (s != WriteAction::Status::kSuccess) {
              auto const seq = pending_write->packet.sequence;
              auto it = std::find_if(
                  flights.begin(), flights.end(),
                  [seq](auto const& f) { return f.sequence == seq; });
              if (it != flights.end()) {
                auto const size = it->size;
                auto const message_sequence = it->message_sequence;
                FinishFlight(*it);
                flights.erase(it);
                auto const now = clock();
                auto const status = pending_write->cancelled
                                        ? Status::kCancelled
                                        : (now >= pending_write->deadline
                                               ? Status::kExpired
                                               : Status::kLocalFailure);
                Outcome(message_sequence, size, status, Duration{0}, now);
                if (epoch != link_epoch) {
                  return;
                }
              }
            }
            pending_write->Complete(
                pending_write->cancelled ? WriteAction::Status::kStop : s);
          }
          Wake(clock());
        });
    if (producer != 0) {
      handed_off.Emit(producer, handed_at);
    }
  }

  void Tick() {
    auto const epoch = link_epoch;
    auto const now = clock();
    ObserveClockTime(now);
    auto const queue_was_full = Queued() >= config.max_queue_packets;
    // Reap actions only on a later scheduler turn, after their terminal event.
    pending.remove_if([](auto const& w) { return w->is_finished(); });
    for (auto& w : pending) {
      auto const lifetime = Duration{w->packet.lifetime_us};
      if (!w->submitted &&
          (w->cancelled ||
           now + std::min(latest_path_latency, lifetime / 2) >= w->deadline)) {
        auto const result =
            Result{w->packet.sequence,
                   w->cancelled ? Status::kCancelled : Status::kExpired,
                   w->packet.payload.size(), lifetime};
        w->submitted = true;
        Outcome(result.sequence, result.payload_bytes, result.status,
                result.latency, now);
        if (epoch != link_epoch) {
          return;
        }
        w->Complete(w->cancelled ? WriteAction::Status::kStop
                                 : WriteAction::Status::kFail);
        if (epoch != link_epoch) {
          return;
        }
      }
    }
    for (auto& slot : writes) {
      if (slot.pending != nullptr && slot.action != nullptr &&
          (slot.pending->cancelled || now >= slot.pending->deadline)) {
        slot.action->Stop();
        if (epoch != link_epoch) {
          return;
        }
      }
    }
    auto const had_flights = !flights.empty();
    while (!flights.empty() && flights.front().mature_at <= now) {
      FinishFlight(flights.front());
      auto const f = flights.front();
      flights.pop_front();
      Outcome(f.message_sequence, f.size,
              f.confirmed_missing ? Status::kLost : Status::kUnconfirmed,
              Duration{0}, now, Duration{0}, f.sent_at);
      if (epoch != link_epoch) {
        return;
      }
    }
    auto const it =
        std::find_if(pending.begin(), pending.end(), [](auto const& w) {
          return !w->submitted && !w->cancelled && !w->is_finished();
        });
    auto const queue_age = it == pending.end()
                               ? Duration{0}
                               : adaptive_datagram_stream_internal::Elapsed(
                                     now, (*it)->deadline - Duration{(*it)->packet.lifetime_us});
    auto const sender_active = it != pending.end() || had_flights;
    if (!sender_active) {
      measurement_saw_idle_ = true;
    }
    controller.Update(now, queue_age, false, sender_active,
                      flights.empty() ? std::nullopt : std::optional{flights.back().sent_at},
                      it != pending.end());

    bool submitted = false;
    if (FreeSlot() != nullptr && lower->stream_info().is_writable &&
        now >= next_send) {
      bool const data_ready =
          it != pending.end() && flight_credit < config.max_in_flight_packets &&
          flights.size() < std::max(config.max_in_flight_packets,
                                    config.max_history_packets) &&
          packet_sequence != std::numeric_limits<std::uint64_t>::max() &&
          (!controller.metrics().feedback_stale || now >= next_probe);
      bool const feedback_due = peer_session != 0 && now >= next_feedback &&
                                now <= last_receive + config.feedback_timeout;
      // When wakes are farther apart than feedback_interval, a report can be
      // due on every writable turn. Give ready payload the next such turn.
      if ((!data_ready || packet_sequence != previous_path_last_sequence) &&
          SendClockIfDue(now)) {
        submitted = true;
      } else if (feedback_due && !(data_ready && data_deferred_by_feedback)) {
        data_deferred_by_feedback = data_ready;
        submitted = true;
        SendFeedback(now);
      } else if (data_ready) {
        data_deferred_by_feedback = false;
        auto& w = **it;
        w.submitted = true;
        auto const message_sequence = w.packet.sequence;
        w.packet.sequence = ++packet_sequence;
        w.packet.sent_at_us = adaptive_datagram_stream_internal::Micros(now);
        flights.push_back(Flight{w.packet.sequence, message_sequence,
                                 w.packet.payload.size(),
                                 w.deadline + config.feedback_timeout, now,
                                 w.deadline - Duration{w.packet.lifetime_us}});
        ++flight_credit;
        next_probe = now + config.feedback_timeout;
        submitted = true;
        Submit(Pack(w.packet), &w, now);
        if (epoch != link_epoch) {
          return;
        }
        w.packet.payload.clear();
      } else {
        // A blocked window or an idle source does not accumulate wire credit.
        next_send = now;
      }
    }
    if (epoch != link_epoch) {
      return;
    }
    // Small bounded scheduling quantum also expires data during blocked writes.
    auto next = now + std::chrono::milliseconds{1};
    if (submitted && next_send <= now) {
      next = now;
    } else if (next_send > now) {
      next = std::min(next, next_send);
    }
    Wake(next);
    if (queue_was_full && Info().is_writable) {
      updated.Emit();
    }
  }

  void Receive(Datagram packet) {
    auto const now = clock();
    if (packet.session == 0 ||
        (config.peer_session_id != 0 &&
         packet.session != config.peer_session_id) ||
        packet.stream != config.stream_id || packet.sequence == 0 ||
        packet.lifetime_us == 0 || packet.receipt_window == 0 ||
        packet.payload.empty()) {
      ++stats.malformed;
      return;
    }
    if (peer_session != packet.session) {
      // An instance has one peer session. A new instance/session is negotiated
      // by its owner through Unlink/LinkOut, not by arbitrary delayed packets.
      if (peer_session != 0) {
        return;
      }
      if (clock_peer_session != 0 && clock_peer_session != packet.session) {
        ResetClock();
      }
      peer_session = packet.session;
      receipt_ring.resize(packet.receipt_window);
    }
    if (receipt_ring.size() != packet.receipt_window) {
      ++stats.malformed;
      return;
    }
    if (packet.sequence > largest_received) {
      auto const advance = std::min<std::uint64_t>(
          packet.sequence - largest_received, receipt_ring.size());
      auto const index = static_cast<std::size_t>(
          (packet.sequence - advance + 1) % receipt_ring.size());
      auto const tail =
          std::min<std::size_t>(advance, receipt_ring.size() - index);
      std::fill_n(receipt_ring.data() + index, tail, 0);
      std::fill_n(receipt_ring.begin(), advance - tail, 0);
      largest_received = packet.sequence;
    }
    auto const slot =
        static_cast<std::size_t>(packet.sequence % receipt_ring.size());
    if (largest_received - packet.sequence >= receipt_ring.size() ||
        receipt_ring[slot] != 0) {
      ++stats.duplicates;
      return;
    }
    // The sender's queue residence is measurable even during bootstrap.
    // Without calibration two machines' absolute stamps cannot establish
    // that a received packet has missed its deadline.
    bool timely = packet.sent_at_us >= packet.queued_at_us &&
                  packet.sent_at_us - packet.queued_at_us <= packet.lifetime_us;
    if (auto estimate = ClockEstimate(now)) {
      auto const local_sent = adaptive_datagram_stream_internal::LocalPeerTime(
          packet.queued_at_us, estimate->offset_us);
      auto const age = adaptive_datagram_stream_internal::Difference(
          static_cast<std::int64_t>(adaptive_datagram_stream_internal::Micros(now)),
          local_sent);
      auto const uncertainty = static_cast<std::int64_t>(estimate->uncertainty.count());
      timely = timely && age >= -uncertainty && age <= packet.lifetime_us + uncertainty;
    }
    receipt_ring[slot] = timely ? 2 : 1;
    echo_sent = packet.sent_at_us;
    received_at = adaptive_datagram_stream_internal::Micros(now);
    sampled_sequence = packet.sequence;
    last_receive = now;
    if (timely) {
      output.Emit(packet.payload);
    }
    Wake(now);
  }

  void SendFeedback(TimePoint now) {
    auto const oldest =
        largest_received -
        std::min<std::uint64_t>(largest_received, receipt_ring.size()) + 1;
    if (next_page_end < oldest) {
      next_page_end = largest_received;
      round_oldest = oldest;
      next_round = now + config.feedback_interval;
    }
    auto const floor = std::max(oldest, round_oldest);
    Feedback page;
    page.session = peer_session;
    page.stream = config.stream_id;
    page.report = ++report_sequence;
    page.largest_sequence = largest_received;
    page.echo_sent_at_us = echo_sent;
    page.received_at_us = received_at;
    page.sampled_sequence = sampled_sequence;
    page.reported_at_us = adaptive_datagram_stream_internal::Micros(now);
    page.range_offset =
        static_cast<std::uint16_t>(largest_received - next_page_end);
    auto const limit = std::min(config.max_datagram_size,
                                lower->stream_info().max_element_size);
    // Allow for variable-width timestamps, method ID and vector length.
    constexpr std::size_t kPageHeaderAllowance = 96;
    if (limit <= kPageHeaderAllowance) {
      next_feedback = now + config.feedback_interval;
      return;
    }
    adaptive_datagram::receipt_page_internal::Encode(
        page, receipt_ring, static_cast<std::size_t>(next_page_end - floor + 1),
        limit - kPageHeaderAllowance, config.compact_feedback);
    next_page_end -= page.count;
    auto wire = Pack(page);
    // Bound reverse traffic to one quarter of this direction's wire rate.
    // Each round sends all of its pages; later pages share the rate budget.
    auto const rate = controller.rate_bytes_per_second();
    auto const gap = (wire.size() * std::uint64_t{4000000} + rate - 1) / rate;
    next_feedback =
        now + std::chrono::microseconds{static_cast<std::int64_t>(gap)};
    if (next_page_end < floor) {
      next_page_end = 0;
      next_feedback = std::max(next_feedback, next_round);
    }
    Submit(std::move(wire), nullptr, now);
  }

  void Receive(Feedback const& feedback) {
    if (feedback.session != config.session_id ||
        feedback.stream != config.stream_id || feedback.report == 0 ||
        feedback.largest_sequence > packet_sequence ||
        feedback.largest_sequence == 0) {
      return;
    }
    auto const now = clock();
    auto const now_us = adaptive_datagram_stream_internal::Micros(now);
    if (feedback.echo_sent_at_us > now_us) {
      return;
    }
    DataBuffer states;
    if (!adaptive_datagram::receipt_page_internal::Decode(
            feedback, config.max_in_flight_packets, states)) {
      ++stats.malformed;
      return;
    }
    auto const end = feedback.largest_sequence - feedback.range_offset;
    auto const begin = end - (feedback.count - 1);
    auto const in_page = [begin, end](std::uint64_t seq) {
      return seq >= begin && seq <= end;
    };
    // Reordered pages still carry independent positive receipts. Only a new
    // report can refresh the path liveness clock.
    auto const new_report = feedback.report > last_report;
    last_report = std::max(last_report, feedback.report);
    auto const sample = std::find_if(
        flights.begin(), flights.end(),
        [&](auto const& f) { return f.sequence == feedback.sampled_sequence; });
    auto const valid_sample =
        sample != flights.end() && in_page(feedback.sampled_sequence) &&
        states[static_cast<std::size_t>(end - feedback.sampled_sequence)] !=
            0 &&
        sample->sent_at >= path_started_at_ &&
        feedback.echo_sent_at_us ==
            adaptive_datagram_stream_internal::Micros(sample->sent_at) &&
        feedback.reported_at_us >= feedback.received_at_us;
    auto const fresh_sample = new_report && valid_sample &&
                              feedback.sampled_sequence > last_live_sample;
    auto rtt = controller.metrics().rtt;
    if (fresh_sample) {
      auto const hold = feedback.reported_at_us >= feedback.received_at_us
                            ? feedback.reported_at_us - feedback.received_at_us
                            : 0;
      auto const elapsed = now_us - feedback.echo_sent_at_us;
      rtt = Duration{static_cast<Duration::rep>(
          std::min<std::uint64_t>(elapsed - std::min(elapsed, hold),
                                  std::numeric_limits<Duration::rep>::max()))};
      last_live_sample = feedback.sampled_sequence;
    }
    if (new_report) {
      // The high-water mark advances even if this page covers older receipts
      // or the sender has already retired this flight. It proves progress only.
      auto const watermark = feedback.largest_sequence > previous_path_last_sequence
                                 ? feedback.largest_sequence : 0;
      controller.FeedbackReceived(now, fresh_sample ? rtt : Duration{}, watermark);
    }
    std::uint64_t new_wire_bytes = 0;
    auto const estimate = ClockEstimate(now);
    auto const local_report = adaptive_datagram_stream_internal::LocalPeerTime(
        feedback.reported_at_us, estimate ? estimate->offset_us : 0);
    // Detach ACKed flights before user callbacks, which may feed another
    // report into the stream or unlink it. Moving nodes returns credit without
    // copying records or allocating a second outcome history.
    std::list<Flight> confirmed;
    auto const reorder_wait = std::max(
        {std::chrono::microseconds{20000},
         std::chrono::microseconds{config.feedback_interval} * 3,
         std::chrono::microseconds{rtt} * 2});
    for (auto it = flights.begin(); it != flights.end();) {
      auto current = it++;
      auto& f = *current;
      auto const covered = in_page(f.sequence);
      auto const missing_reported =
          covered || (new_report && f.sequence > feedback.largest_sequence);
      auto const deadline = f.mature_at - config.feedback_timeout;
      auto const state =
          covered ? states[static_cast<std::size_t>(end - f.sequence)] : 0;
      if (state == 0) {
        // A recent report that has already reached later packets lets a hole
        // stop occupying send credit. Keep its record for a reordered ACK or
        // for the normal deadline; this is not a final loss classification.
        if (new_report && f.sequence < feedback.largest_sequence) {
          auto const behind = feedback.largest_sequence - f.sequence;
          auto const past_receipt_window = behind >= config.max_in_flight_packets;
          auto const aged_gap = rtt != Duration::zero() && covered &&
                                now - f.sent_at >= reorder_wait;
          if (past_receipt_window || aged_gap) {
            ReleaseCredit(f);
            if (config.react_to_ack_gaps && !f.ack_gap &&
                f.sent_at >= path_started_at_ &&
                (aged_gap || (f.reported_gap && now - f.sent_at >= reorder_wait))) {
              f.ack_gap = true;
              controller.RecordAckGap(f.sent_at);
            }
          }
          f.reported_gap |= covered;
        }
        // The earliest plausible reporting time must be past the deadline.
        if (estimate && missing_reported &&
            adaptive_datagram_stream_internal::Difference(
                local_report, static_cast<std::int64_t>(
                                  adaptive_datagram_stream_internal::Micros(deadline))) >=
                static_cast<std::int64_t>(estimate->uncertainty.count())) {
          f.confirmed_missing = true;
        }
        continue;
      }
      if (f.sent_at >= path_started_at_) {
        new_wire_bytes += f.wire_bytes;
      }
      f.on_time = state == 2;
      // Only the echoed sample measures the one-way delay.
      if (estimate && fresh_sample && f.sequence == feedback.sampled_sequence) {
        auto const local_receive =
            adaptive_datagram_stream_internal::LocalPeerTime(
                feedback.received_at_us, estimate->offset_us);
        auto const sent = static_cast<std::int64_t>(
            adaptive_datagram_stream_internal::Micros(f.sent_at));
        auto const ack_arrived = static_cast<std::int64_t>(now_us);
        auto const uncertainty =
            static_cast<std::int64_t>(estimate->uncertainty.count());
        auto const plausible = sent <= ack_arrived &&
            adaptive_datagram_stream_internal::Difference(sent, local_receive) <= uncertainty &&
            adaptive_datagram_stream_internal::Difference(local_receive, ack_arrived) <= uncertainty;
        // Snap only the clock-derived point estimate to causal bounds when its
        // uncertainty interval overlaps them; never infer an earlier send.
        auto const receive_estimate = plausible ? std::clamp(local_receive, sent, ack_arrived)
                                                : local_receive;
        auto const age = adaptive_datagram_stream_internal::Difference(
            receive_estimate,
            static_cast<std::int64_t>(
                adaptive_datagram_stream_internal::Micros(f.queued_at)));
        f.latency =
            Duration{static_cast<Duration::rep>(std::clamp<std::int64_t>(
                age, 0, std::numeric_limits<Duration::rep>::max()))};
        auto const path_age = adaptive_datagram_stream_internal::Difference(
            receive_estimate, sent);
        f.path_latency =
            Duration{static_cast<Duration::rep>(std::clamp<std::int64_t>(
                path_age, 0, std::numeric_limits<Duration::rep>::max()))};
        // Clock correction must place reception between submission and this
        // feedback's arrival. An impossible sample still carries a receipt.
        if (plausible && age >= path_age &&
            age <= std::numeric_limits<Duration::rep>::max()) {
          latest_path_latency = f.path_latency;
          controller.ObserveLatency(f.path_latency, f.sent_at, f.latency);
        }
      }
      FinishFlight(f);
      confirmed.splice(confirmed.end(), flights, current);
    }
    if (!delivery_measurement_at_) {
      delivery_measurement_at_ = now;
      peer_measurement_at_ = feedback.reported_at_us;
    } else {
      acknowledged_wire_bytes_ += new_wire_bytes;
      auto const elapsed = adaptive_datagram_stream_internal::Elapsed(
                               now, *delivery_measurement_at_)
                               .count();
      auto const peer_elapsed =
          feedback.reported_at_us >= peer_measurement_at_
              ? feedback.reported_at_us - peer_measurement_at_
              : 0;
      auto const interval = std::max<std::uint64_t>(elapsed, peer_elapsed);
      if (fresh_sample && interval >= config.control_interval.count() &&
          acknowledged_wire_bytes_ != 0) {
        // Bytes per wall-clock second across an idle period measure the source,
        // not the available path. They must not cap the next burst.
        controller.ObserveDeliveryRate(
            now, acknowledged_wire_bytes_ * 1000000 / interval,
            !measurement_saw_idle_ &&
                interval <= config.feedback_timeout.count());
        measurement_saw_idle_ = false;
        delivery_measurement_at_ = now;
        peer_measurement_at_ = feedback.reported_at_us;
        acknowledged_wire_bytes_ = 0;
      }
    }
    auto const epoch = link_epoch;
    for (auto const& flight : confirmed) {
      Outcome(flight.message_sequence, flight.size,
              flight.on_time ? Status::kDelivered : Status::kLate,
              flight.latency, now, flight.path_latency, flight.sent_at,
              flight.sequence > previous_path_last_sequence &&
                      now >= flight.handed_at
                  ? std::optional{adaptive_datagram_stream_internal::Elapsed(
                        now, flight.handed_at)}
                  : std::nullopt);
      if (epoch != link_epoch) {
        return;
      }
    }
    Wake(now);
  }

  AeContext context;
  adaptive_datagram::Config config;
  Clock clock;
  adaptive_datagram::RateController controller;
  ProtocolContext protocol;
  adaptive_datagram_stream_internal::ApiSender sender;
  ApiReceiver receiver;
  StreamUpdateEvent updated;
  OutDataEvent output;
  DeliveryEvent delivered;
  HandoffEvent handed_off;
  ByteIStream* lower{};
  LinkState lower_link_state{LinkState::kUnlinked};
  bool valid{};
  std::uint64_t link_epoch{};
  std::uint64_t path_generation{};
  std::optional<PeerClockEstimate> peer_clock;
  // Five startup exchanges plus one regular and one exceptional probe per
  // five seconds fit in the twenty-second evidence window.
  std::array<std::optional<PeerClockEstimate>, 16> clock_samples{};
  std::size_t next_clock_sample{};
  std::uint64_t newest_clock_sample_token{};
  std::optional<TimePoint> last_clock_read;
  std::uint64_t clock_peer_session{};
  std::array<ClockProbe, 8> clock_probes{};
  unsigned startup_probes{};
  std::uint64_t last_clock_token{};
  std::uint64_t last_peer_probe{};
  std::optional<ClockReply> pending_clock_reply;
  TimePoint next_clock_probe{};
  TimePoint clock_followup_after{};
  TimePoint next_clock_reply{};
  std::uint64_t previous_path_last_sequence{};
  TaskSubscription task;
  Subscription data_sub;
  Subscription update_sub;
  std::optional<adaptive_datagram_stream_internal::RejectedWrite> failed;
  std::list<std::unique_ptr<PendingWrite>> pending;
  std::list<Flight> flights;
  std::size_t flight_credit{};
  std::array<ActiveWrite, 8> writes{};
  std::size_t const write_limit{udp_send_experiment::ActiveLimit()};
  std::uint64_t sequence{};
  std::uint64_t packet_sequence{};
  std::uint64_t peer_session{};
  std::uint64_t largest_received{};
  std::uint64_t report_sequence{};
  std::uint64_t last_report{};
  std::uint64_t last_live_sample{};
  std::optional<TimePoint> delivery_measurement_at_;
  TimePoint path_started_at_{};
  std::uint64_t peer_measurement_at_{};
  std::uint64_t acknowledged_wire_bytes_{};
  bool measurement_saw_idle_{true};
  std::uint64_t echo_sent{};
  std::uint64_t received_at{};
  std::uint64_t sampled_sequence{};
  DataBuffer receipt_ring;
  std::uint64_t next_page_end{};
  std::uint64_t round_oldest{};
  TimePoint next_round{};
  TimePoint scheduled_at{};
  TimePoint next_send{};
  TimePoint next_feedback{};
  bool data_deferred_by_feedback{};
  TimePoint next_probe{};
  TimePoint last_receive{};
  Duration latest_path_latency{0};
  adaptive_datagram::StreamStatistics stats;
};

AdaptiveDatagramStream::AdaptiveDatagramStream(AeContext const& context,
                                               adaptive_datagram::Config config,
                                               Clock clock)
    : impl_{std::make_shared<Impl>(context, config, std::move(clock))} {}
AdaptiveDatagramStream::~AdaptiveDatagramStream() { impl_->Unlink(false); }
void AdaptiveDatagramStream::LinkOut(ByteIStream& stream) {
  auto impl = impl_;
  impl->Link(stream);
}
void AdaptiveDatagramStream::Unlink() {
  auto impl = impl_;
  impl->Unlink();
  impl->updated.Emit();
}
WriteAction& AdaptiveDatagramStream::Write(DataBuffer&& data) {
  return impl_->Write(std::move(data));
}
WriteAction& AdaptiveDatagramStream::WriteTracked(
    DataBuffer&& data, std::uint64_t& sequence,
    std::optional<Duration> lifetime) {
  return impl_->Write(std::move(data), &sequence, lifetime);
}
StreamInfo AdaptiveDatagramStream::stream_info() const { return impl_->Info(); }
AdaptiveDatagramStream::StreamUpdateEvent const&
AdaptiveDatagramStream::stream_update_event() {
  return impl_->updated;
}
AdaptiveDatagramStream::OutDataEvent const&
AdaptiveDatagramStream::out_data_event() {
  return impl_->output;
}
AdaptiveDatagramStream::DeliveryEvent const&
AdaptiveDatagramStream::delivery_event() {
  return impl_->delivered;
}
AdaptiveDatagramStream::HandoffEvent const&
AdaptiveDatagramStream::handoff_event() {
  return impl_->handed_off;
}
std::uint64_t AdaptiveDatagramStream::path_generation() const {
  return impl_->path_generation;
}
std::optional<adaptive_datagram::PeerClockEstimate>
AdaptiveDatagramStream::peer_clock_estimate() const {
  return impl_->ClockEstimate(impl_->clock());
}
void AdaptiveDatagramStream::Restream() {
  auto impl = impl_;
  impl->ResetPath();
  if (impl->lower != nullptr) {
    impl->lower->Restream();
  }
  impl->updated.Emit();
}
void AdaptiveDatagramStream::OnPathChanged() {
  auto impl = impl_;
  impl->ResetPath();
  impl->updated.Emit();
}
adaptive_datagram::StreamStatistics AdaptiveDatagramStream::statistics() const {
  auto stats = impl_->stats;
  stats.queued = impl_->Queued();
  stats.in_flight = impl_->flights.size();
  return stats;
}
adaptive_datagram::RateControllerMetrics const&
AdaptiveDatagramStream::metrics() const {
  return impl_->controller.metrics();
}
std::uint64_t AdaptiveDatagramStream::rate_bytes_per_second() const {
  return impl_->controller.rate_bytes_per_second();
}
bool AdaptiveDatagramStream::valid() const { return impl_->valid; }
}  // namespace ae
