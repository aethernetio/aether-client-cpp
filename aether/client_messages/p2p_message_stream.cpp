/*
 * Copyright 2024 Aethernet Inc.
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

#include "aether/client_messages/p2p_message_stream.h"

#include <algorithm>
#include <chrono>
#include "aether/channels/channel.h"

#include "aether/config.h"

#include "aether/client.h"
#include "aether/cloud.h"

#include "aether/cloud_connections/cloud_request.h"
#include "aether/cloud_connections/cloud_server_connection.h"
#include "aether/cloud_connections/cloud_subscription.h"

#include "aether/client_messages/client_messages_tele.h"
#include "aether/client_messages/p2p_stream_write_budget.h"
#include "aether/transport/system_sockets/udp/udp_send_experiment.h"
#include "aether/peer/peer_serialization.h"
#include "aether/peer/peer_transport.h"

namespace ae {
namespace p2p_stream_internal {
class MessageSendStream final : public IStream<AeMessage, AeMessage> {
 public:
  explicit MessageSendStream(EventContext auto const& context,
                             CloudServerConnections& cloud_connection,
                             RequestPolicy::Variant request_policy)
      : cloud_connection_{&cloud_connection},
        request_policy_{request_policy},
        out_data_event_{context},
        stream_update_event_{context},
        servers_update_sub_{cloud_connection_->servers_update_event().Subscribe(
            MethodPtr<&MessageSendStream::UpdateServers>{this})} {
    UpdateServers();
  }

  WriteAction& Write(AeMessage&& message) override {
    return SendMessage(message);
  }

  WriteAction& SendMessage(AeMessage const& message) {
    return cloud_connection_->CallApi(
        ApiCall{[&](ApiContext<AuthorizedApi>& auth_api, auto*) {
          auth_api->SendMessage(message);
        }},
        request_policy_);
  }

  StreamInfo stream_info() const override { return stream_info_; }
  OutDataEvent const& out_data_event() override { return out_data_event_; }
  StreamUpdateEvent const& stream_update_event() override {
    return stream_update_event_;
  }

  void Restream() override { cloud_connection_->Restream(); }
  bool udp_endpoint() const { return udp_endpoint_; }
  bool tcp_endpoint() const { return tcp_endpoint_; }
  bool only_udp() const { return udp_endpoint_ && all_selected_udp_; }
  bool all_writable() const { return all_writable_; }

 private:
  void UpdateServers() {
    streams_update_sub_.Reset();
    cloud_connection_->ForServers(
        [this](auto* sc) {
          if (auto* con = sc->client_connection(); con != nullptr) {
            streams_update_sub_ += con->stream_update_event().Subscribe(
                MethodPtr<&MessageSendStream::UpdateStream>{this});
          }
        },
        request_policy_);
    UpdateStream();
  }

  void UpdateStream() {
    std::vector<StreamInfo> infos;
    udp_endpoint_ = false;
    tcp_endpoint_ = false;
    all_selected_udp_ = true;
    all_writable_ = true;
    cloud_connection_->ForServers(
        [&](auto* sc) {
          if (auto* con = sc->client_connection(); con != nullptr) {
            auto info = con->stream_info();
            auto channel = con->server_connection().current_channel();
            auto endpoint = channel ? channel->endpoint() : std::nullopt;
            // CallApi also visits unlinked selected connections. Such a
            // connection may buffer a write and later come up over TCP.
            all_selected_udp_ &= info.link_state == LinkState::kLinked &&
                                 endpoint &&
                                 endpoint->protocol == Protocol::kUdp;
            all_writable_ &= info.is_writable;
            if (endpoint && info.link_state == LinkState::kLinked) {
              udp_endpoint_ |= endpoint->protocol == Protocol::kUdp;
              tcp_endpoint_ |= endpoint->protocol == Protocol::kTcp;
            }
            if (endpoint && endpoint->protocol == Protocol::kUdp) {
              info.max_element_size =
                  MaxP2pStreamRelayPayloadBytesForDatagramBudget(
                      info.max_element_size);
              info.rec_element_size =
                  MaxP2pStreamRelayPayloadBytesForDatagramBudget(
                      info.rec_element_size);
            }
            infos.emplace_back(info);
          }
        },
        request_policy_);

    if (infos.empty()) {
      stream_info_ = {};
      stream_update_event_.Emit();
      return;
    }

    // get min rec element size and min max element size
    stream_info_.rec_element_size = std::invoke([&]() {
      auto min = std::min_element(
          std::begin(infos), std::end(infos), [](auto const& a, auto const& b) {
            return a.rec_element_size < b.rec_element_size;
          });
      return min->rec_element_size;
    });
    stream_info_.max_element_size = std::invoke([&]() {
      auto min = std::min_element(
          std::begin(infos), std::end(infos), [](auto const& a, auto const& b) {
            return a.max_element_size < b.max_element_size;
          });
      return min->max_element_size;
    });
    // if any linked or unlinked or all error
    stream_info_.link_state = std::invoke([&]() {
      if (std::any_of(std::begin(infos), std::end(infos), [](auto const& i) {
            return i.link_state == LinkState::kLinked;
          })) {
        return LinkState::kLinked;
      }
      if (std::any_of(std::begin(infos), std::end(infos), [](auto const& i) {
            return i.link_state == LinkState::kUnlinked;
          })) {
        return LinkState::kUnlinked;
      }
      return LinkState::kLinkError;
    });
    // if any is writable
    stream_info_.is_writable = std::invoke([&]() {
      return std::any_of(std::begin(infos), std::end(infos),
                         [](auto const& i) { return i.is_writable; });
    });
    // if all reliable
    stream_info_.is_reliable = std::invoke([&]() {
      return std::all_of(std::begin(infos), std::end(infos),
                         [](auto const& i) { return i.is_reliable; });
    });

    AETHER_TELED_DEBUG(
        "Message send stream link state {}, rec_write_size {}, max_write_size "
        "{}",
        stream_info_.link_state, stream_info_.rec_element_size,
        stream_info_.max_element_size);

    stream_update_event_.Emit();
  }

  CloudServerConnections* cloud_connection_;
  RequestPolicy::Variant request_policy_;

  StreamInfo stream_info_;
  bool udp_endpoint_{};
  bool tcp_endpoint_{};
  bool all_selected_udp_{};
  bool all_writable_{};
  OutDataEvent out_data_event_;
  StreamUpdateEvent stream_update_event_;

  Subscription servers_update_sub_;
  MultiSubscription streams_update_sub_;
};
}  // namespace p2p_stream_internal

P2pStream::P2pStream(AeContext const& ae_context, Ptr<Client> const& client,
                     Uid destination, P2pPortHandle handle,
                     RequestPolicy::Variant send_request_policy,
                     StreamRoutePolicy route_policy,
                     StreamSendPolicy send_policy,
#if AE_SUPPORT_RAW_BALANCER
                     RawSendBinding binding,
#endif
                     TransportMode transport_mode)
    : ae_context_{ae_context},
      client_{client},
      destination_{std::move(destination)},
      handle_{std::move(handle)},
      send_request_policy_{std::move(send_request_policy)},
      route_policy_{route_policy},
      send_policy_{send_policy},
      transport_mode_{transport_mode},
#if AE_SUPPORT_RAW_BALANCER
      binding_{std::move(binding)},
#endif
      buffer_write_{ae_context_, MethodPtr<&P2pStream::OnWrite>{this}},
      out_data_event_{ae_context_},
      stream_update_event_{ae_context_},
      peer_writes_{ae_context_} {
  AETHER_TELE_DEBUG(kP2pMessageStreamNew, "P2pStream created for {}",
                    destination_);
  assert(!destination_.empty());
  if (!send_policy_.max_packet_bytes ||
      send_policy_.max_packet_bytes > AE_SOCKET_SEND_BUFFER_BYTES - 256) {
    throw std::invalid_argument("Invalid stream packet budget");
  }
#if AE_SUPPORT_RAW_BALANCER
  if (binding_.resource &&
      (!handle_ || send_policy_.max_packet_bytes <= kRawHeaderBytes)) {
    throw std::invalid_argument(
        "Balanced Raw needs a return port and frame budget");
  }
  auto& queue = binding_.resource ? *binding_.resource
                                  : client->send_queue(!route_policy_.cloud);
#else
  auto& queue = client->send_queue(!route_policy_.cloud);
#endif
  send_writable_sub_ = queue.writable_event().Subscribe([this] {
    if (!buffer_write_.is_buffer_on()) {
      buffer_write_.buffer_off();
    }
    auto owner = client_.Lock();
    bool writable = owner && HasCredit(*owner);
    if (queue_writable_ != writable) {
      queue_writable_ = writable;
      stream_update_event_.Emit();
    }
  });
  client->message_stream_manager().RetainPeerRoute(
      destination_, route_policy_.keep_backup_channels,
      route_policy_.hole_punching, route_policy_.lan, route_policy_.direct_ip,
      transport_mode_ == TransportMode::kUdpOnly);

  if (handle_) {
    ConnectReceive();
  }
#if AE_SUPPORT_P2P
  if (route_policy_.cloud && (route_policy_.lan || route_policy_.direct_ip ||
                              route_policy_.hole_punching)) {
    handover_ = client->message_stream_manager().TrackHandover(
        destination_, route_policy_.lan, route_policy_.direct_ip,
        route_policy_.hole_punching,
        transport_mode_ == TransportMode::kUdpOnly);
  }
  peer_changed_sub_ =
      client->message_stream_manager().route_changed_event().Subscribe(
          MethodPtr<&P2pStream::UpdatePeerRoute>{this});
  UpdatePeerRoute();
#else
  ConnectSend();
#endif
#if AE_SUPPORT_RAW_BALANCER
  if (binding_.resource) {
    try {
      raw_flow_ = binding_.resource->OpenRawFlow(this, send_policy_.priority,
                                                 binding_.weight);
    } catch (...) {
      client->message_stream_manager().ReleasePeerRoute(
          destination_, route_policy_.keep_backup_channels,
          route_policy_.hole_punching, route_policy_.lan,
          route_policy_.direct_ip, transport_mode_ == TransportMode::kUdpOnly);
      throw;
    }
  }
#endif
}

P2pStream::~P2pStream() {
  send_writable_sub_.Reset();
  peer_changed_sub_.Reset();
#if AE_SUPPORT_P2P
  release_relay_.Reset();
  pending_relay_writes_.clear();
#endif
#if AE_SUPPORT_RAW_BALANCER
  if (raw_flow_) {
    binding_.resource->CloseRawFlow(*raw_flow_, this);
  }
#endif
  if (auto client = client_.Lock()) {
#if AE_SUPPORT_RAW_BALANCER
    if (!raw_flow_) {
      client->send_queue(!route_policy_.cloud).Cancel(this);
    }
#else
    client->send_queue(!route_policy_.cloud).Cancel(this);
#endif
    client->message_stream_manager().ReleasePeerRoute(
        destination_, route_policy_.keep_backup_channels,
        route_policy_.hole_punching, route_policy_.lan, route_policy_.direct_ip,
        transport_mode_ == TransportMode::kUdpOnly);
  }
}

WriteAction& P2pStream::Write(DataBuffer&& data) {
  bool rejected = data.size() > send_policy_.max_packet_bytes;
#if AE_SUPPORT_RAW_BALANCER
  if (raw_flow_) {
    if (auto* action = TryWriteRaw(std::move(data))) {
      return *action;
    }
    rejected = true;
  }
#endif
  if (rejected) {
    if (!failed_write_ || failed_write_->is_finished()) {
      failed_write_.emplace(ae_context_);
    }
    return *failed_write_;
  }
  AETHER_TELED_DEBUG("Write message for uid {} size:{}", destination_,
                     data.size());
  AeMessage message_data{destination_, std::move(data)};
  return buffer_write_.Write(std::move(message_data));
}

bool P2pStream::TryWriteImmediateDirectDatagram(DataBuffer&& data) {
#if AE_SUPPORT_P2P
  auto const size = data.size();
  if (!CanWriteImmediateDirectDatagram() ||
      size > send_policy_.max_packet_bytes || size >= 57000) {
    return false;
  }
  auto client = client_.Lock();
  auto* peer = client ? client->peer_transport() : nullptr;
  auto path = client ? DirectPath(*client) : std::optional<PeerPath>{};
  if (!peer || !path || path->protocol != Protocol::kUdp) {
    return false;
  }
  auto stream = handle_ ? handle_.stream_id() : 0;
  auto& manager = client->message_stream_manager();
  auto frame = manager.Frame(stream, std::move(data),
                             handle_ ? handle_.service() : PeerService{});
  if (!peer->Send(destination_, frame, route_policy_.lan, route_policy_.direct_ip,
                  nullptr, route_policy_.hole_punching, &*path, true)) {
    return false;
  }
  manager.RecordSent(destination_, stream, path->route, size);
  return true;
#else
  static_cast<void>(data);
  return false;
#endif
}

bool P2pStream::HasCredit(Client& client) const {
  auto bytes = send_policy_.max_packet_bytes + 128u;
#if AE_SUPPORT_RAW_BALANCER
  if (binding_.resource) {
    return raw_flow_ && binding_.resource->CanQueueRaw(*raw_flow_, bytes);
  }
#endif
  return client.send_queue(!route_policy_.cloud)
      .CanEnqueue(send_policy_.priority, bytes);
}
#if AE_SUPPORT_RAW_BALANCER
WriteAction* P2pStream::TryWriteRaw(DataBuffer&& data) {
  if (!raw_flow_ ||
      data.size() > send_policy_.max_packet_bytes - kRawHeaderBytes) {
    return nullptr;
  }
  unsigned bytes = static_cast<unsigned>(data.size()) + kRawHeaderBytes + 128u;
  if (!binding_.resource->CanQueueRaw(*raw_flow_, bytes)) {
    return nullptr;
  }
  // Bound retained allocation even for a small vector with a huge capacity.
  DataBuffer payload(data.begin(), data.end());
  auto* entry = binding_.resource->EnqueueRaw(
      *raw_flow_, this, bytes, [this, payload = std::move(payload)] {
        auto tag = binding_.resource->NextRawReceipt();
        AeMessage message{destination_, RawFrame(tag, payload)};
        return SendNow(message);
      });
  auto writable = binding_.resource->CanQueueRaw(
      *raw_flow_, send_policy_.max_packet_bytes + 128u);
  if (writable != queue_writable_) {
    queue_writable_ = writable;
    stream_update_event_.Emit();
  }
  return entry;
}
#endif
P2pStream::StreamUpdateEvent const& P2pStream::stream_update_event() {
  return stream_update_event_;
}

StreamInfo P2pStream::stream_info() const {
  return InspectSendPathTransport().aggregated;
}

P2pStream::OutDataEvent const& P2pStream::out_data_event() {
  return out_data_event_;
}

void P2pStream::Restream() {
  AETHER_TELED_DEBUG("Restream message stream");
  auto client_ptr = client_.Lock();
  assert(client_ptr);
  client_ptr->cloud_connection().Restream();
  if (message_send_stream_) {
    message_send_stream_->Restream();
  }
}

void P2pStream::WriteOut(DataBuffer const& data) {
  AETHER_TELED_DEBUG("Read message from uid {} {}", destination_, data.size());
#if AE_SUPPORT_RAW_BALANCER
  if (raw_flow_) {
    if (auto tag = ReadRawHeader(data, true)) {
      binding_.resource->ObserveRawReceipt(*raw_flow_, *tag);
    }
    return;
  }
#endif
  out_data_event_.Emit(data);
}

Uid const& P2pStream::destination() const { return destination_; }

void P2pStream::ConnectReceive() {
  out_data_sub_ =
      handle_.out_data_event().Subscribe(MethodPtr<&P2pStream::WriteOut>{this});
}

void P2pStream::ConnectSend() {
  if (!route_policy_.cloud || connecting_cloud_ || message_send_stream_) {
    return;
  }
  connecting_cloud_ = true;
  auto client_ptr = client_.Lock();
  assert(client_ptr);

  auto* get_client_cloud =
      client_ptr->cloud_manager()->TryGetCloud(destination_);
  if (get_client_cloud == nullptr) {
    connecting_cloud_ = false;
    ae_context_.scheduler().DelayedTask(
        cloud_retry_sub_, [this] { ConnectSend(); },
        std::chrono::milliseconds{100});
    return;
  }
  cloud_retry_sub_.Reset();

  get_client_cloud_sub_ = get_client_cloud->result_event().Subscribe(
      [this, client_ptr](Result<Cloud::ptr, int>&& result) {
        connecting_cloud_ = false;
        if (result) {
          auto cloud = std::move(result).value();
          dest_cloud_conn_ = MakeDestinationCloudConn(
              cloud.Load(), client_ptr->server_connection_manager()
                                .GetServerConnectionFactory());
          message_send_stream_ =
              std::make_unique<p2p_stream_internal::MessageSendStream>(
                  ae_context_, *dest_cloud_conn_, send_request_policy_);
          relay_update_sub_ =
              message_send_stream_->stream_update_event().Subscribe(
                  MethodPtr<&StreamUpdateEvent::Emit>{&stream_update_event_});
          AETHER_TELED_DEBUG("Send connected");
          buffer_write_.buffer_off();
          stream_update_event_.Emit();
        } else {
          AETHER_TELED_ERROR("Send connection failed ");
#if AE_SUPPORT_P2P
          if (handover_ && client_ptr->peer_transport()) {
            // Discovery and relay lookup proceed independently. Leave initial
            // writes buffered if neither route has become available yet.
            if (DirectPath(*client_ptr)) {
              buffer_write_.buffer_off();
            }
            ae_context_.scheduler().DelayedTask(
                cloud_retry_sub_,
                [this] {
                  cloud_retry_sub_.Reset();
                  UpdatePeerRoute();
                },
                std::chrono::seconds{1});
            return;
          }
#endif
          buffer_write_.Drop();
          buffer_write_.buffer_on();
        }
      });
}

bool P2pStream::RelayUsable() const {
  return message_send_stream_ &&
         message_send_stream_->stream_info().link_state == LinkState::kLinked &&
         (transport_mode_ == TransportMode::kAny ||
          message_send_stream_->only_udp());
}

#if AE_SUPPORT_P2P
std::optional<PeerPath> P2pStream::DirectPath(Client& client) const {
  if (route_policy_.lan || route_policy_.direct_ip ||
      route_policy_.hole_punching) {
    if (auto* peer = client.peer_transport()) {
      auto path =
          peer->BestPath(destination_, route_policy_.lan,
                         route_policy_.direct_ip, route_policy_.hole_punching);
      if (path && (transport_mode_ == TransportMode::kAny ||
                   path->protocol == Protocol::kUdp)) {
        return path;
      }
    }
  }
  return {};
}

void P2pStream::UpdatePeerRoute() {
  auto client = client_.Lock();
  if (!client) {
    return;
  }
  auto path = DirectPath(*client);
  if (handover_) {
    handover_->Select(path ? path->session : Uid{});
  }
  if (path) {
    buffer_write_.buffer_off();
  }
  if (!route_policy_.keep_backup_channels && path && handover_ &&
      handover_->Confirmed(path->session)) {
    PruneFinishedRelayWrites();
    if (pending_relay_writes_.empty()) {
      cloud_retry_sub_.Reset();
      get_client_cloud_sub_.Reset();
      relay_update_sub_.Reset();
      message_send_stream_.reset();
      dest_cloud_conn_.reset();
      connecting_cloud_ = false;
    }
  } else if (!cloud_retry_sub_) {
    ConnectSend();
  }
  stream_update_event_.Emit();
}

void P2pStream::PruneFinishedRelayWrites() {
  // A failed/replaced lower transport may destroy its action before emitting
  // a terminal status. Never dereference an action across that transition.
  pending_relay_writes_.remove_if([this](auto const& write) {
    return !ae_context_.event_system().IsRegistered(write.finished_event);
  });
}

bool P2pStream::RelayCopyAvailable() {
  constexpr std::size_t kMaxPendingRelayCopies = 3;
  if (pending_relay_writes_.size() >= kMaxPendingRelayCopies) {
    PruneFinishedRelayWrites();
  }
  return pending_relay_writes_.size() < kMaxPendingRelayCopies;
}
#endif

WriteAction* P2pStream::SendRelay(AeMessage const& frame,
                                  [[maybe_unused]] bool mirror) {
  auto& action = message_send_stream_->SendMessage(frame);
#if AE_SUPPORT_P2P
  if (handover_ && (mirror || !route_policy_.keep_backup_channels) &&
      !action.is_finished()) {
    auto slot = pending_relay_writes_.emplace(pending_relay_writes_.end());
    auto registration = action.finished_event().Subscribe([this, slot] {
      pending_relay_writes_.erase(slot);
      if (!route_policy_.keep_backup_channels &&
          pending_relay_writes_.empty()) {
        // The finishing write can be owned by the cloud connection itself.
        ae_context_.scheduler().TaskIfAbsent(release_relay_,
                                             [this] { UpdatePeerRoute(); });
      }
    });
    slot->finished_event = registration.key;
    slot->completion = registration;
  }
#endif
  return &action;
}

std::unique_ptr<CloudServerConnections> P2pStream::MakeDestinationCloudConn(
    Ptr<Cloud> const& cloud,
    std::unique_ptr<IServerConnectionFactory> factory) {
  return std::make_unique<CloudServerConnections>(
      ae_context_, cloud, std::move(factory), AE_CLOUD_MAX_SERVER_CONNECTIONS);
}

WriteAction* P2pStream::OnWrite(AeMessage&& message) {
  auto client = client_.Lock();
  if (!client) {
    return nullptr;
  }
  auto& queue = client->send_queue(!route_policy_.cloud);
  WriteAction* action{};
  if (queue.CanEnqueue(send_policy_.priority, message.data.size() + 128)) {
    auto bytes = message.data.size() + 128;
    auto dispatch = [this, message = std::move(message)] {
      return SendNow(message);
    };
    static bool const parallel_cloud_udp =
        udp_send_experiment::ActiveLimit() > 1;
    if (parallel_cloud_udp) {
      action = queue.Enqueue(
          this, send_policy_.priority, bytes, std::move(dispatch), [this] {
            auto path = InspectSendPathTransport();
            return path.linked_udp_endpoint && !path.linked_tcp_endpoint &&
                   !path.direct_udp_endpoint;
          });
    } else {
      action = queue.Enqueue(this, send_policy_.priority, bytes,
                             std::move(dispatch));
    }
  }
  bool writable = queue.CanEnqueue(send_policy_.priority,
                                   send_policy_.max_packet_bytes + 128);
  if (queue_writable_ != writable) {
    queue_writable_ = writable;
    stream_update_event_.Emit();
  }
  return action;
}

WriteAction* P2pStream::SendNow(AeMessage const& message) {
  auto client = client_.Lock();
  if (!client) {
    return nullptr;
  }
  std::optional<AeMessage> prepared;
  std::uint64_t number{};
  auto& manager = client->message_stream_manager();
  auto stream = handle_ ? handle_.stream_id() : 0;
  auto frame = [&]() -> AeMessage const& {
    if (!prepared) {
      prepared.emplace(AeMessage{
          destination_,
          manager.Frame(stream, message.data,
                        handle_ ? handle_.service() : PeerService{}, &number)});
    }
    return *prepared;
  };
  WriteAction* relay_action{};
  bool relay_too_small{};
  auto submit_relay = [&](bool mirror) {
    if (relay_action || !RelayUsable()) {
      return;
    }
    auto info = message_send_stream_->stream_info();
    relay_too_small = message.data.size() > info.max_element_size;
    if (info.is_writable && !relay_too_small &&
        (transport_mode_ == TransportMode::kAny || message_send_stream_->all_writable())) {
      manager.RecordSent(destination_, stream, PeerRoute::kCloud,
                         message.data.size());
      relay_action = SendRelay(frame(), mirror);
    }
  };
#if AE_SUPPORT_P2P
  PeerWriteAction* direct_action{};
  auto path = DirectPath(*client);
  bool confirmed = false;
  if (handover_) {
    handover_->Select(path ? path->session : Uid{});
    confirmed = path && handover_->Confirmed(path->session);
    // A relay copy can finish asynchronously after direct writes move on.
    // Keep a stalled relay bounded independently of the client priority queue.
    if (!confirmed && (!path || RelayCopyAvailable())) {
      submit_relay(path.has_value());
    }
  }
  PeerSendResult failure = PeerSendResult::kBlocked;
  if (path && message.data.size() > MaxDirectPeerPayload() &&
      frame().data.size() > kPeerWireBudget) {
    failure = PeerSendResult::kTooLarge;
  } else if (path && peer_writes_.available()) {
    // Reserve a local completion before submitting bytes. A retry after a
    // successful handoff must never assign a second delivery number.
    auto* action = peer_writes_.Create(ae_context_, true);
    auto* peer = client->peer_transport();
    if (action && peer &&
        peer->Send(destination_, frame().data, route_policy_.lan,
                   route_policy_.direct_ip, nullptr,
                   route_policy_.hole_punching, &*path,
                   transport_mode_ == TransportMode::kUdpOnly, &failure)) {
      direct_action = action;
      manager.RecordSent(destination_, stream, path->route,
                         message.data.size());
      if (!handover_) {
        return direct_action;
      }
      // Send may have used another authenticated path following local socket
      // pressure. Evidence for the originally selected path does not transfer.
      handover_->Select(path->session);
      if (handover_->Confirmed(path->session)) {
        return direct_action;
      }
      manager.RequestDirectReceipt(*handover_, *path, number);
      if (!message_send_stream_ && !cloud_retry_sub_) {
        ConnectSend();
      }
    }
  }
  if (!direct_action && confirmed && failure == PeerSendResult::kBlocked) {
    auto current = DirectPath(*client);
    if (current && handover_->Confirmed(current->session)) {
      return nullptr;  // Preserve normal socket backpressure on a healthy path.
    }
  }
  if (direct_action) {
    if (!relay_action && RelayCopyAvailable()) {
      submit_relay(true);
    }
    return direct_action;
  }
  if (failure == PeerSendResult::kTooLarge && !RelayUsable()) {
    // A permanent record-size rejection cannot clear on the next socket tick.
    relay_too_small = true;
  }
#endif
  // Direct backpressure, a hard failure, or a different path selected during
  // the send can require a relay fallback even after an earlier cutover.
  submit_relay(false);
  if (relay_too_small && !relay_action) {
    if (!failed_write_ || failed_write_->is_finished()) {
      failed_write_.emplace(ae_context_);
    }
    return &*failed_write_;
  }
  return relay_action;
}

std::array<TransportStatistics, kPeerRouteCount> P2pStream::statistics() const {
  auto owner = client_.Lock();
  auto result = owner->message_stream_manager().Statistics(
      destination_, handle_ ? handle_.stream_id() : 0);
  if (dest_cloud_conn_) {
    dest_cloud_conn_->ForServers(
        [&](auto* server) {
          auto* connection = server->client_connection();
          if (!connection) {
            return;
          }
          auto channel = connection->server_connection().current_channel();
          if (!channel) {
            return;
          }
          auto const& samples =
              channel->channel_statistics().response_time_statistics();
          if (!samples.empty()) {
            auto sample = samples.template percentile<50>().count();
            if (!result[0].rtt_us || sample < *result[0].rtt_us) {
              result[0].rtt_us = sample;
            }
          }
        },
        send_request_policy_);
  }
#if AE_SUPPORT_P2P
  auto client = client_.Lock();
  if (client) {
    if (auto* peer = client->peer_transport()) {
      for (auto const& info : peer->registry().clients()) {
        if (info.uid != destination_) {
          continue;
        }
        for (auto const& path : info.paths) {
          auto& stat = result[static_cast<std::size_t>(path.route)];
          stat.wire_sent_bytes += path.statistics.wire_sent_bytes;
          stat.wire_received_bytes += path.statistics.wire_received_bytes;
          stat.probes_sent += path.statistics.probes_sent;
          stat.probes_received += path.statistics.probes_received;
          stat.probes_lost += path.statistics.probes_lost;
          if (path.connected) {
            stat.recent_loss_per_mille = path.statistics.recent_loss_per_mille;
            stat.loss_samples = path.statistics.loss_samples;
          }
          if (path.connected && path.statistics.rtt_us &&
              (!stat.rtt_us || *path.statistics.rtt_us < *stat.rtt_us)) {
            stat.rtt_us = path.statistics.rtt_us;
            stat.jitter_us = path.statistics.jitter_us;
          }
        }
      }
    }
  }
#endif
  return result;
}

P2pStream::SendPathTransportView P2pStream::InspectSendPathTransport() const {
  SendPathTransportView view;
  auto client = client_.Lock();
  if (!client) {
    return view;
  }
  auto& info = view.aggregated;
  if (message_send_stream_) {
    info = message_send_stream_->stream_info();
    view.relay_udp_endpoint = message_send_stream_->udp_endpoint();
    view.relay_tcp_endpoint = message_send_stream_->tcp_endpoint();
    view.relay_for_payload = RelayUsable();
    if (transport_mode_ == TransportMode::kUdpOnly) {
      info.is_writable &= message_send_stream_->all_writable();
    }
    if (!view.relay_for_payload && info.link_state == LinkState::kLinked) {
      info.link_state = LinkState::kLinkError;
      info.is_writable = false;
    }
  }
#if AE_SUPPORT_P2P
  if (auto path = DirectPath(*client)) {
    view.direct_udp_endpoint = path->protocol == Protocol::kUdp;
    view.direct_tcp_endpoint = path->protocol == Protocol::kTcp;
    view.direct_confirmed = handover_ && handover_->Confirmed(path->session);
    view.relay_for_payload &= !view.direct_confirmed;
    auto payload_limit = std::min<std::size_t>(send_policy_.max_packet_bytes,
                                               MaxDirectPeerPayload());
    if (view.relay_for_payload && info.is_writable) {
      payload_limit = std::min(payload_limit, info.max_element_size);
    }
    info = {std::min<std::size_t>(1000, payload_limit), payload_limit,
            view.direct_tcp_endpoint &&
                (!view.relay_for_payload || info.is_reliable),
            LinkState::kLinked, true};
  }
#endif
  view.linked_udp_endpoint =
      view.direct_udp_endpoint ||
      (view.relay_for_payload && view.relay_udp_endpoint);
  view.linked_tcp_endpoint =
      view.direct_tcp_endpoint ||
      (view.relay_for_payload && view.relay_tcp_endpoint);
  info.max_element_size = std::min<std::size_t>(info.max_element_size,
                                                send_policy_.max_packet_bytes);
#if AE_SUPPORT_RAW_BALANCER
  if (binding_.resource) {
    info.max_element_size -=
        std::min<std::size_t>(info.max_element_size, kRawHeaderBytes);
  }
#endif
  info.rec_element_size =
      std::min(info.rec_element_size, info.max_element_size);
  info.is_writable = info.is_writable && HasCredit(*client);
  return view;
}
#if AE_SUPPORT_RAW_BALANCER
std::optional<std::span<std::uint8_t const>> RawReceiptSink::Receive(
    P2pStream& reverse, DataBuffer const& frame) {
  auto tag = ReadRawHeader(frame, false);
  if (!tag) {
    return {};
  }
  if (!sending_ && reverse.stream_info().is_writable) {
    auto& write = reverse.Write(RawAck(*tag));
    sending_ =
        write.status_event().Subscribe([this](auto) { sending_.Reset(); });
  }
  return std::span{frame}.subspan(kRawHeaderBytes);
}
#endif
}  // namespace ae
