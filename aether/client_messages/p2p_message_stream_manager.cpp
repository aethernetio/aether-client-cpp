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

#include "aether/client_messages/p2p_message_stream_manager.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <utility>

#include "aether/client.h"
#include "aether/cloud_connections/cloud_server_connection.h"
#include "aether/work_cloud_api/client_api/client_api_safe.h"

#include "aether/client_messages/client_messages_tele.h"
#include "aether/peer/peer_delivery.h"
#include "aether/peer/peer_serialization.h"
#include "aether/peer/peer_transport.h"
#include "aether/peer/rendezvous_client.h"

namespace ae {

P2pMessageStreamManager::P2pMessageStreamManager(AeContext const& ae_context,
                                                 Ptr<Client> const& client)
    : ae_context_{ae_context},
      client_{client},
      cloud_connection_{&client->cloud_connection()},
      new_port_event_{ae_context_},
      on_message_received_sub_{CloudEventListener{
          ApiEventSubscriber{[this](ClientApiSafe& client_api,
                                    [[maybe_unused]] CloudServerConnection*
                                        server_connection) -> RegEventHandler {
            return client_api.send_message_event().Subscribe(
                [this](AeMessage const& message) {
                  NewMessageReceived(message);
                });
          }},
          *cloud_connection_, RequestPolicy::All{}}},
      route_changed_event_{ae_context_} {
  delivery_epoch_ = NewPeerDeliveryEpoch();
  AttachPeer();
}

P2pPortHandle P2pMessageStreamManager::CreatePort(Uid const& destination,
                                                  std::uint32_t stream,
                                                  PeerService service) {
  auto [port, is_new] = GetOrCreatePort(destination, stream, service);
  if (port->service() != service) {
    throw std::invalid_argument("Stream ID is bound to another service");
  }
  return P2pPortHandle{std::move(port)};
}

P2pMessageStreamManager::NewPortEvent const&
P2pMessageStreamManager::new_port_event() {
  return new_port_event_;
}

std::pair<std::shared_ptr<p2p_stream_internal::P2pReceivePort>, bool>
P2pMessageStreamManager::GetOrCreatePort(Uid const& destination,
                                         std::uint32_t stream,
                                         PeerService service) {
  CleanUpPorts();
  auto key = std::pair{destination, stream};
  auto it = ports_.find(key);
  if (it != std::end(ports_)) {
    if (auto existing = it->second.lock()) {
      return {std::move(existing), false};
    }
  }
  // Do not use std::make_shared here. GCC 16/libstdc++ emits a false
  // -Warray-bounds warning while destroying P2pReceivePort from
  // _Sp_counted_ptr_inplace because P2pReceivePort owns Event/RcPtr storage.
  auto port = std::shared_ptr<p2p_stream_internal::P2pReceivePort>{
      std::make_unique<p2p_stream_internal::P2pReceivePort>(
          ae_context_, destination, stream, service)};
  ports_[key] = port;
  return {port, true};
}

void P2pMessageStreamManager::RequireDirectReceive(PeerService const& service) {
  if (std::find(direct_services_.begin(), direct_services_.end(), service) == direct_services_.end()) {
    direct_services_.push_back(service);
  }
}

void P2pMessageStreamManager::NewMessageReceived(AeMessage const& message,
                                                 PeerRoute route) {
  Deliver(message.uid, message.data, route, nullptr);
}

void P2pMessageStreamManager::Deliver(Uid const& sender,
                                      DataBuffer const& frame, PeerRoute route,
                                      [[maybe_unused]] Uid const* session) {
  AETHER_TELED_DEBUG("New message received {}", sender);
  PeerDelivery delivery;
  if (!DecodePeerDelivery(frame, delivery) || delivery.epoch.empty() ||
      delivery.number == 0) {
    return;
  }
#if AE_SUPPORT_P2P
  if (session) {
    PeerDeliveryId id{delivery.epoch, delivery.number};
    if (ReceiptHistory(sender, *session).OnData(id)) {
      SendReceipt(sender, *session, {PeerReceiptMethod::kReceived, id});
    }
  }
#endif
  if (route == PeerRoute::kCloud &&
      std::find(direct_services_.begin(), direct_services_.end(), delivery.service) != direct_services_.end()) {
    return;
  }
  if (!receive_window_.Accept(sender, delivery)) {
    return;
  }
  auto [port, is_new] =
      GetOrCreatePort(sender, delivery.stream, delivery.service);
  if (port->service() != delivery.service) {
    return;
  }
  assert(port != nullptr);

  if (is_new) {
    auto handle = P2pPortHandle{port};
    new_port_event_.Emit(handle);
    if (handle) {
      return;
    }  // Application did not accept this incoming stream.
  }

  auto& stat =
      traffic_[{sender, delivery.stream}][static_cast<std::size_t>(route)];
  ++stat.received_messages;
  stat.received_bytes += delivery.data.size();
  port->Deliver(delivery.data);
}

DataBuffer P2pMessageStreamManager::Frame(std::uint32_t stream, DataBuffer data,
                                          PeerService service,
                                          std::uint64_t* number) {
  ++delivery_number_;
  if (number) {
    *number = delivery_number_;
  }
  return EncodePeerDelivery(PeerDelivery{kPeerDeliveryRaw, delivery_epoch_,
                                         delivery_number_, stream,
                                         std::move(data), service});
}

#if AE_SUPPORT_P2P
std::uint8_t P2pMessageStreamManager::RouteUsers::TcpPolicies() const {
  std::uint8_t policies{};
  for (std::size_t i = 1; i < tcp_route_masks.size(); ++i) {
    if (tcp_route_masks[i] != 0) {
      policies |= static_cast<std::uint8_t>(1u << i);
    }
  }
  return policies;
}

std::shared_ptr<PeerRouteHandover> P2pMessageStreamManager::TrackHandover(
    Uid const& peer, bool lan, bool direct, bool punch, bool udp_only) {
  std::erase_if(handovers_, [](auto const& it) { return it.second.expired(); });
  auto& weak = handovers_[{peer, lan, direct, punch, udp_only}];
  if (auto existing = weak.lock()) {
    return existing;
  }
  auto handover = std::make_shared<PeerRouteHandover>();
  weak = handover;
  return handover;
}

void P2pMessageStreamManager::RequestDirectReceipt(PeerRouteHandover& handover,
                                                   PeerPath const& path,
                                                   std::uint64_t number) {
  PeerDeliveryId id{delivery_epoch_, number};
  auto retry_after = std::max(
      std::chrono::microseconds{2'000'000},
      4 * std::chrono::microseconds{path.statistics.rtt_us.value_or(0)});
  if (handover.RequestReceipt(path.session, id, PeerRouteHandover::Clock::now(),
                              retry_after)) {
    SendReceipt(path.uid, path.session, {PeerReceiptMethod::kRequest, id});
  }
}

void P2pMessageStreamManager::SendReceipt(Uid const& peer, Uid const& session,
                                          PeerDeliveryReceipt const& receipt) {
  auto client = client_.Lock();
  if (auto* transport = client ? client->peer_transport() : nullptr) {
    transport->SendOnPath(peer, session, PeerEncode(receipt));
  }
}

PeerReceiptHistory& P2pMessageStreamManager::ReceiptHistory(
    Uid const& peer, Uid const& session) {
  auto key = std::pair{peer, session};
  auto found = ingress_.find(key);
  if (found == ingress_.end()) {
    // PeerTransport admits up to 64 simultaneous paths. Bound cold history
    // across reconnects without retaining a copy of the transport registry.
    if (ingress_.size() >= 64) {
      ingress_.erase(std::min_element(
          ingress_.begin(), ingress_.end(), [](auto const& a, auto const& b) {
            return a.second.last_used < b.second.last_used;
          }));
    }
    found = ingress_.try_emplace(key).first;
  }
  found->second.last_used = ++ingress_clock_;
  return found->second.receipts;
}

void P2pMessageStreamManager::ReceiveDirect(Uid const& sender,
                                            DataBuffer const& frame,
                                            PeerPath const& path) {
  auto owner = client_.Lock();
  if (!owner || !path.authenticated || path.uid != sender ||
      path.session.empty()) {
    return;
  }
  auto receipt = DecodePeerDeliveryReceipt(frame);
  if (!receipt) {
    Deliver(sender, frame, path.route, &path.session);
    return;
  }
  if (receipt->method == PeerReceiptMethod::kRequest) {
    if (ReceiptHistory(sender, path.session).OnRequest(receipt->id)) {
      SendReceipt(sender, path.session,
                  {PeerReceiptMethod::kReceived, receipt->id});
    }
    return;
  }
  bool changed = false;
  auto it = handovers_.lower_bound({sender, false, false, false, false});
  for (; it != handovers_.end() && std::get<0>(it->first) == sender; ++it) {
    if (auto handover = it->second.lock()) {
      changed |= handover->Confirm(path.session, receipt->id);
    }
  }
  if (changed) {
    route_changed_event_.Emit();
  }
}
#endif

void P2pMessageStreamManager::AttachPeer() {
  peer_received_sub_.Reset();
  peer_updates_sub_.Reset();
#if AE_SUPPORT_P2P
  ingress_.clear();
  for (auto const& [key, weak] : handovers_) {
    if (auto handover = weak.lock()) {
      handover->Select({});
    }
  }
  auto client = client_.Lock();
  if (auto* peer = client->peer_transport()) {
    for (auto const& [uid, users] : route_users_) {
      peer->SetKeepBackupChannels(uid, users.with_backup != 0);
      peer->SetTcpRoutePolicies(uid, users.TcpPolicies());
    }
    peer_received_sub_ = peer->path_message_event().Subscribe(
        MethodPtr<&P2pMessageStreamManager::ReceiveDirect>{this});
    peer_updates_sub_ = peer->changed_event().Subscribe(
        [this] { route_changed_event_.Emit(); });
  }
#endif
  route_changed_event_.Emit();
}

void P2pMessageStreamManager::RecordSent(Uid const& destination,
                                         std::uint32_t stream, PeerRoute route,
                                         std::size_t bytes) {
  auto& stat = traffic_[{destination, stream}][static_cast<std::size_t>(route)];
  ++stat.sent_messages;
  stat.sent_bytes += bytes;
}

void P2pMessageStreamManager::RetainPeerRoute(Uid const& destination,
                                              bool keep_backup,
                                              bool hole_punching,
                                              [[maybe_unused]] bool lan,
                                              [[maybe_unused]] bool direct_ip,
                                              [[maybe_unused]] bool udp_only) {
  auto& users = route_users_[destination];
  ++(keep_backup ? users.with_backup : users.without_backup);
  if (hole_punching) {
    ++hole_users_[destination];
  }
#if AE_SUPPORT_P2P
  auto mask = PeerRouteMask(lan, direct_ip, hole_punching);
  if (!udp_only && mask) {
    ++users.tcp_route_masks[mask];
  }
  auto client = client_.Lock();
  if (auto* peer = client->peer_transport()) {
    peer->SetKeepBackupChannels(destination, users.with_backup != 0);
    peer->SetTcpRoutePolicies(destination, users.TcpPolicies());
  }
  if (hole_punching) {
#  if AE_SUPPORT_P2P && AE_SUPPORT_HOLE_PUNCH
    if (auto* rendezvous = client->rendezvous_client()) {
      rendezvous->RequestPeer(destination);
    }
#  endif
  }
#endif
}
void P2pMessageStreamManager::ReleasePeerRoute(Uid const& destination,
                                               bool keep_backup,
                                               bool hole_punching,
                                               [[maybe_unused]] bool lan,
                                               [[maybe_unused]] bool direct_ip,
                                               [[maybe_unused]] bool udp_only) {
  auto found = route_users_.find(destination);
  if (found == route_users_.end()) {
    return;
  }
  auto& users = found->second;
  auto& count = keep_backup ? users.with_backup : users.without_backup;
  assert(count != 0);
  --count;
  if (hole_punching) {
    auto hole = hole_users_.find(destination);
    if (hole != hole_users_.end() && --hole->second == 0) {
      hole_users_.erase(hole);
#if AE_SUPPORT_P2P
      if (auto client = client_.Lock()) {
#  if AE_SUPPORT_P2P && AE_SUPPORT_HOLE_PUNCH
        if (auto* rendezvous = client->rendezvous_client()) {
          rendezvous->ReleasePeer(destination);
        }
#  endif
      }
#endif
    }
  }
#if AE_SUPPORT_P2P
  auto mask = PeerRouteMask(lan, direct_ip, hole_punching);
  if (!udp_only && mask) {
    auto& demand = users.tcp_route_masks[mask];
    assert(demand != 0 && "Releasing an unretained TCP route policy");
    --demand;
  }
  auto client = client_.Lock();
  if (auto* peer = client->peer_transport()) {
    peer->SetKeepBackupChannels(
        destination, users.with_backup != 0 || users.without_backup == 0);
    peer->SetTcpRoutePolicies(destination, users.TcpPolicies());
  }
#endif
  if (users.with_backup == 0 && users.without_backup == 0) {
    route_users_.erase(found);
  }
}
void P2pMessageStreamManager::AttachRendezvous() {
#if AE_SUPPORT_P2P
  if (auto client = client_.Lock()) {
#  if AE_SUPPORT_P2P && AE_SUPPORT_HOLE_PUNCH
    if (auto* rendezvous = client->rendezvous_client()) {
      for (auto const& [uid, count] : hole_users_) {
        rendezvous->RequestPeer(uid);
      }
    }
#  endif
  }
#endif
}

std::array<TransportStatistics, kPeerRouteCount>
P2pMessageStreamManager::Statistics(Uid const& destination,
                                    std::uint32_t stream) const {
  auto found = traffic_.find({destination, stream});
  return found == traffic_.end()
             ? std::array<TransportStatistics, kPeerRouteCount>{}
             : found->second;
}

void P2pMessageStreamManager::CleanUpPorts() {
  std::erase_if(ports_, [](auto const& p) { return p.second.expired(); });
  std::erase_if(traffic_,
                [this](auto const& p) { return !ports_.contains(p.first); });
}

}  // namespace ae
