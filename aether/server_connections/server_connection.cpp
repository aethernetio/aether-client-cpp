/*
 * Copyright 2025 Aethernet Inc.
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

#include "aether/server_connections/server_connection.h"

#include <algorithm>
#include <cassert>
#include <utility>

#include "aether/aether.h"
#include "aether/channels/channel.h"
#include "aether/server.h"

#include "aether/tele.h"

namespace ae {

ServerConnection::ServerConnection(AeContext const& ae_context,
                                   Ptr<Server> const& server,
                                   ServerUdpProbe* udp_probe)
    : ae_context_{ae_context},
      server_{server},
      udp_probe_{udp_probe},
      out_data_event_{ae_context_},
      stream_update_event_{ae_context_},
      server_error_{ae_context_},
      channel_changed_{ae_context_} {
  InitChannels();
  SelectChannel();
}

WriteAction& ServerConnection::Write(DataBuffer&& in_data) {
  // Write allowed only if stream_info.is_writable == true
  assert(stream_info_.is_writable && "Channel is not writable");
  assert(active_ != nullptr && active_->stream && "no active channel");

  if (auto channel = current_channel(); channel) {
    if (auto endpoint = channel->endpoint()) {
      auto& stat = transport_statistics_[*endpoint];
      ++stat.sent_messages;
      stat.sent_bytes += in_data.size();
      stat.wire_sent_bytes += in_data.size();
    }
  }
  auto& slot = *active_;
  auto& write = slot.stream->Write(std::move(in_data));
  if (udp_ && &slot == &primary_ && !write.is_finished()) {
    // The socket owns its actions. Keep it alive across an upgrade until each
    // accepted write has delivered its terminal notification to its caller.
    ++pending_primary_writes_;
    primary_writes_ += write.finished_event().Subscribe([this]() {
      --pending_primary_writes_;
      if (pending_primary_writes_ == 0 && active_ == udp_.get()) {
        DeferSelectChannel();
      }
    });
  }
  return write;
}

ServerConnection::StreamUpdateEvent const&
ServerConnection::stream_update_event() {
  return stream_update_event_;
}

StreamInfo ServerConnection::stream_info() const { return stream_info_; }

ServerConnection::OutDataEvent const& ServerConnection::out_data_event() {
  return out_data_event_;
}

void ServerConnection::Restream() {
  if (active_ != nullptr) {
    ChannelFailed(*active_);
  }
}

ServerConnection::ServerErrorEvent const&
ServerConnection::server_error_event() {
  return server_error_;
}

ServerConnection::ChannelChangedEvent const&
ServerConnection::channel_changed_event() {
  return channel_changed_;
}

Ptr<Channel> ServerConnection::current_channel() const {
  if (active_ == nullptr) {
    return {};
  }
  // ensure server is alive
  [[maybe_unused]] auto server = server_.Lock();
  assert(server && "Server is null");

  // ensure channel is alive
  return active_->entry->channel.Lock();
}

void ServerConnection::InitChannels() {
  auto server = server_.Lock();
  assert(server && "Server is null");

  std::vector<Ptr<Channel>> channels;
  channels.reserve(server->channels.size());
  for (auto c : server->channels) {
    // channel must be loaded before use
    assert(c.is_valid() && "Channel is not loaded");
    channels.emplace_back(c.Load());
  }
  // sort channels by the fastest
  std::sort(std::begin(channels), std::end(channels),
            [&](Ptr<Channel> const& left, Ptr<Channel> const& right) {
              auto l_conn_type = left->transport_properties().connection_type;
              auto r_conn_type = right->transport_properties().connection_type;
              // select the fastest connection type
              if (l_conn_type != r_conn_type) {
                return l_conn_type > r_conn_type;
              }
              // select the lower connection time
              auto l_build_time = left->TransportBuildTimeout();
              auto r_build_time = right->TransportBuildTimeout();
              if (l_build_time != r_build_time) {
                return l_build_time < r_build_time;
              }
              // select the lower ping time
              return left->ResponseTimeout() < right->ResponseTimeout();
            });

  channels_.reserve(channels.size());
  bool has_udp = false;
  bool has_tcp = false;
  for (auto const& c : channels) {
    auto const endpoint = c->endpoint();
    std::optional<Protocol> protocol;
    if (endpoint) {
      protocol = endpoint->protocol;
      has_udp |= protocol == Protocol::kUdp;
      has_tcp |= protocol == Protocol::kTcp;
    }
    channels_.push_back({c, protocol});
  }
  if (udp_probe_ != nullptr && has_udp && has_tcp) {
    udp_ = std::make_unique<ChannelSlot>();
  }
}

void ServerConnection::ChannelSlot::Reset() {
  build_sub.Reset();
  state_sub.Reset();
  data_sub.Reset();
  build.reset();
  stream.reset();
  entry = nullptr;
}

ChannelEntry* ServerConnection::NextChannel(bool udp) {
  if (udp_ && !udp) {
    auto tcp = std::find_if(
        channels_.begin(), channels_.end(), [](ChannelEntry const& entry) {
          return !entry.failed && entry.protocol == Protocol::kTcp;
        });
    if (tcp != channels_.end()) {
      return &*tcp;
    }
  }
  for (auto& entry : channels_) {
    if (!entry.failed && (!udp_ || (entry.protocol == Protocol::kUdp) == udp)) {
      return &entry;
    }
  }
  return nullptr;
}

void ServerConnection::SelectChannel() {
  if (stream_info_.link_state == LinkState::kLinkError) {
    return;
  }
  if (primary_.entry != nullptr && primary_.entry->failed) {
    ReleasePrimary();
  }
  if (udp_ && udp_->entry != nullptr && udp_->entry->failed) {
    udp_->Reset();
  }
  if (udp_ && active_ == udp_.get()) {
    // An arbitrary asynchronous TransportBuilder owns its outstanding
    // operation until terminal completion (or its bounded build deadline).
    if (primary_.entry != nullptr && primary_.build->is_finished() &&
        pending_primary_writes_ == 0) {
      ReleasePrimary();
    }
    return;
  }
  if (udp_ && udp_->entry == nullptr && !retry_udp_) {
    if (auto* next = NextChannel(true)) {
      Build(*udp_, *next);
    } else if (active_ == &primary_) {
      RetryUdp();
    }
  }
  if (active_ == nullptr) {
    if (primary_.stream && !primary_.entry->failed) {
      // UDP can fail while a previously usable TCP socket is still draining.
      Activate(primary_);
    } else if (primary_.entry == nullptr) {
      if (auto* next = NextChannel(false)) {
        Build(primary_, *next);
      } else if (!udp_ || udp_->entry == nullptr) {
        DeferServerError();
      }
    }
  }
}

void ServerConnection::DeferSelectChannel() {
  // A TransportBuilder result, socket read, or write terminal may be on the
  // stack. Retire/rebuild its owner only after that callback has unwound.
  if (!defer_sub_) {
    defer_sub_ = ae_context_.scheduler().Task([this]() {
      defer_sub_.Reset();
      SelectChannel();
    });
    assert(defer_sub_ && "failed to schedule channel selection");
  }
}

void ServerConnection::Build(ChannelSlot& slot, ChannelEntry& entry) {
  slot.entry = &entry;
  slot.build.emplace(ae_context_, entry);
  slot.build_sub = slot.build->result_event().Subscribe(
      [this, &slot](ChannelSelectAction::ResultType& result) {
        if (!result) {
          ChannelFailed(slot);
          return;
        }
        slot.stream = std::move(result).value();
        slot.state_sub = slot.stream->stream_update_event().Subscribe(
            [this, &slot]() { StreamUpdated(slot); });
        slot.data_sub = slot.stream->out_data_event().Subscribe(
            [this, &slot](DataBuffer const& data) { OnRead(slot, data); });
        if (&slot == udp_.get()) {
          BeginProbe(ServerUdpProbe::Stage::kReachability);
        } else if (active_ == nullptr) {
          Activate(slot);
        } else {
          DeferSelectChannel();
        }
      });
  slot.build->Start();
}

void ServerConnection::Activate(ChannelSlot& slot) {
  active_ = &slot;
  if (&slot == &primary_) {
    primary_used_ = true;
  }
  auto channel = slot.entry->channel.Lock();
  auto const& props = channel->transport_properties();
  stream_info_ = {props.rec_packet_size, props.max_packet_size,
                  props.reliability == Reliability::kReliable,
                  LinkState::kLinked, slot.stream->stream_info().is_writable};
  if (std::exchange(ever_active_, true)) {
    if (&slot == &primary_ && udp_ && stream_info_.is_writable) {
      Write(udp_probe_->Rebind());
    }
    channel_changed_.Emit();
  }
  stream_update_event_.Emit();
  if (udp_) {
    DeferSelectChannel();
  }
}

void ServerConnection::StreamUpdated(ChannelSlot& slot) {
  auto const info = slot.stream->stream_info();
  if (info.link_state == LinkState::kLinkError) {
    ChannelFailed(slot);
  } else if (active_ == &slot) {
    if (stream_info_.is_writable != info.is_writable) {
      stream_info_.is_writable = info.is_writable;
      stream_update_event_.Emit();
    }
  } else if (&slot == udp_.get() && !slot.entry->failed) {
    SendProbe();
  }
}

void ServerConnection::ChannelFailed(ChannelSlot& slot) {
  if (slot.entry->failed) {
    return;
  }
  slot.entry->failed = true;
  slot.state_sub.Reset();
  slot.data_sub.Reset();
  if (&slot == udp_.get()) {
    probe_timeout_.Reset();
    probe_write_sub_.Reset();
    // An authenticated login can update the server's downlink even when its
    // answer is lost. Rebind the still-working TCP socket in that case.
    if (active_ == &primary_ && probe_sent_ &&
        probe_stage_ == ServerUdpProbe::Stage::kAuthenticated &&
        stream_info_.is_writable) {
      Write(udp_probe_->Rebind());
    }
    probe_sent_ = false;
  }
  if (active_ == &slot) {
    if (&slot == &primary_ && retry_udp_) {
      // TCP died during the upgrade cooldown; UDP is now a recovery path.
      retry_udp_.Reset();
      for (auto& entry : channels_) {
        if (entry.protocol == Protocol::kUdp) {
          entry.failed = false;
        }
      }
    }
    active_ = nullptr;
    stream_info_ = {};
    if (full_connected_ && !udp_) {
      ServerError();
      return;
    }
    full_connected_ = false;
    stream_update_event_.Emit();
  }
  DeferSelectChannel();
}

void ServerConnection::BeginProbe(ServerUdpProbe::Stage stage) {
  probe_stage_ = stage;
  probe_sent_ = false;
  probe_write_sub_.Reset();
  auto const timeout =
      std::clamp(udp_->entry->channel.Lock()->ResponseTimeout(),
                 Duration{250ms}, Duration{5s});
  probe_timeout_ = ae_context_.scheduler().DelayedTask(
      [this]() { ChannelFailed(*udp_); }, timeout);
  assert(probe_timeout_ && "failed to schedule UDP response deadline");
  SendProbe();
}

void ServerConnection::SendProbe() {
  if (probe_sent_ || !udp_->stream->stream_info().is_writable) {
    return;
  }
  probe_sent_ = true;
  auto const stage = probe_stage_;
  auto& write = udp_->stream->Write(udp_probe_->Request(stage));
  if (active_ != udp_.get() && !udp_->entry->failed && probe_stage_ == stage) {
    probe_write_sub_ =
        write.status_event().Subscribe([this](WriteAction::Status status) {
          if (status != WriteAction::Status::kSuccess) {
            ChannelFailed(*udp_);
          }
        });
  }
}

void ServerConnection::RetryUdp() {
  retry_udp_ = ae_context_.scheduler().DelayedTask(
      [this]() {
        retry_udp_.Reset();
        for (auto& entry : channels_) {
          if (entry.protocol == Protocol::kUdp) {
            entry.failed = false;
          }
        }
        SelectChannel();
      },
      retry_delay_);
  assert(retry_udp_ && "failed to schedule a UDP retry");
  retry_delay_ = std::min(retry_delay_ * 2, std::chrono::seconds{60});
}

void ServerConnection::ReleasePrimary() {
  bool const rebind = primary_used_ && udp_ && active_ == udp_.get() &&
                      stream_info_.is_writable;
  primary_writes_.Reset();
  pending_primary_writes_ = 0;
  primary_used_ = false;
  primary_.Reset();
  if (rebind) {
    // Login packets still queued on TCP can change the server's reply route.
    // Reaffirm the authenticated UDP binding after old writes have drained.
    Write(udp_probe_->Rebind());
  }
}

void ServerConnection::ServerError() {
  AETHER_TELED_ERROR("SERVER_CONNECTION_ERROR");
  retry_udp_.Reset();
  stream_info_.link_state = LinkState::kLinkError;
  stream_info_.is_writable = false;
  server_error_.Emit();
  stream_update_event_.Emit();
}

void ServerConnection::DeferServerError() {
  stream_info_.is_writable = false;
  defer_sub_ = ae_context_.scheduler().Task([&]() { ServerError(); });
  if (!defer_sub_) {
    AETHER_TELED_ERROR(
        "DeferServerError schedule failed; invoking ServerError");
    ServerError();
  }
}

void ServerConnection::OnRead(ChannelSlot& slot, DataBuffer const& data) {
  if (auto channel = slot.entry->channel.Lock(); channel) {
    if (auto endpoint = channel->endpoint()) {
      auto& stat = transport_statistics_[*endpoint];
      ++stat.received_messages;
      stat.received_bytes += data.size();
      stat.wire_received_bytes += data.size();
      auto const& samples =
          channel->channel_statistics().response_time_statistics();
      if (!samples.empty()) {
        stat.rtt_us = samples.template percentile<50>().count();
      }
    }
  }
  if (&slot == udp_.get() && active_ != &slot) {
    auto const stage = probe_stage_;
    if (!probe_sent_ || !udp_probe_->Response(stage, data) ||
        slot.entry->failed) {
      return;
    }
    if (stage == ServerUdpProbe::Stage::kReachability) {
      BeginProbe(ServerUdpProbe::Stage::kAuthenticated);
    } else {
      probe_timeout_.Reset();
      probe_write_sub_.Reset();
      full_connected_ = true;
      Activate(slot);
    }
    return;
  }
  if (active_ == &slot) {
    full_connected_ = true;
  } else if (!primary_used_) {
    return;
  }
  out_data_event_.Emit(data);
}

}  // namespace ae
