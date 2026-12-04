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

#ifndef AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_MANAGER_H_
#define AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_MANAGER_H_

#include <map>
#include <memory>
#include <tuple>
#include <vector>

#include "aether-objects/ptr/ptr.h"
#include "aether-objects/ptr/ptr_view.h"
#include "aether/ae_context.h"
#include "aether/client_messages/p2p_port_handle.h"
#include "aether/cloud_connections/cloud_subscription.h"
#include "aether/events/events.h"
#include "aether/peer/peer_delivery.h"
#include "aether/types/uid.h"

namespace ae {

class Client;

namespace p2p_stream_internal {
class P2pReceivePort;
}  // namespace p2p_stream_internal

class P2pMessageStreamManager {
 public:
  // A port handle transfers its receive-port ownership to exactly one
  // subscriber. Ownership transfer is synchronous: the subscriber must move
  // the handle during dispatch. This usage contract is not enforced at
  // runtime.
  using NewPortEvent = Event<void(P2pPortHandle&)>;

  P2pMessageStreamManager(AeContext const& ae_context,
                          Ptr<Client> const& client);

  P2pPortHandle CreatePort(Uid const& destination, std::uint32_t stream = 0,
                           PeerService service = {});
  DataBuffer Frame(std::uint32_t stream, DataBuffer data,
                   PeerService service = {}, std::uint64_t* number = nullptr);
#if AE_SUPPORT_P2P
  std::shared_ptr<PeerRouteHandover> TrackHandover(Uid const& peer, bool lan,
                                                   bool direct, bool punch,
                                                   bool udp_only);
  void RequestDirectReceipt(PeerRouteHandover& handover, PeerPath const& path,
                            std::uint64_t number);
#endif
  // Reject cloud delivery for this service before dispatch and deduplication.
  void RequireDirectReceive(PeerService const& service);
  void AttachPeer();
  void RetainPeerRoute(Uid const& destination, bool keep_backup,
                       bool hole_punching = true,
                       bool lan = AE_SUPPORT_LAN != 0,
                       bool direct_ip = AE_SUPPORT_DIRECT_IP != 0,
                       bool udp_only = false);
  void ReleasePeerRoute(Uid const& destination, bool keep_backup,
                        bool hole_punching = true,
                        bool lan = AE_SUPPORT_LAN != 0,
                        bool direct_ip = AE_SUPPORT_DIRECT_IP != 0,
                        bool udp_only = false);
  void AttachRendezvous();
  Event<void()> const& route_changed_event() const {
    return route_changed_event_;
  }
  void RecordSent(Uid const& destination, std::uint32_t stream, PeerRoute route,
                  std::size_t bytes);
  std::array<TransportStatistics, kPeerRouteCount> Statistics(
      Uid const& destination, std::uint32_t stream) const;
  NewPortEvent const& new_port_event();

 private:
  friend struct P2pMessageStreamManagerTestAccess;

  void NewMessageReceived(AeMessage const& message,
                          PeerRoute route = PeerRoute::kCloud);
  void Deliver(Uid const& sender, DataBuffer const& frame, PeerRoute route,
               Uid const* session);
#if AE_SUPPORT_P2P
  void ReceiveDirect(Uid const& sender, DataBuffer const& frame,
                     PeerPath const& path);
  void SendReceipt(Uid const& peer, Uid const& session,
                   PeerDeliveryReceipt const& receipt);
  PeerReceiptHistory& ReceiptHistory(Uid const& peer, Uid const& session);
#endif
  void CleanUpPorts();

  using PortsMap = std::map<std::pair<Uid, std::uint32_t>,
                            std::weak_ptr<p2p_stream_internal::P2pReceivePort>>;
  std::pair<std::shared_ptr<p2p_stream_internal::P2pReceivePort>, bool>
  GetOrCreatePort(Uid const& destination, std::uint32_t stream = 0,
                  PeerService service = {});

  AeContext ae_context_;
  PtrView<Client> client_;
  CloudServerConnections* cloud_connection_;
  PortsMap ports_;
  NewPortEvent new_port_event_;
  CloudEventListener on_message_received_sub_;
  Subscription peer_received_sub_;
  Subscription peer_updates_sub_;
  Event<void()> route_changed_event_;
  struct RouteUsers {
    std::size_t with_backup{};
    std::size_t without_backup{};
#if AE_SUPPORT_P2P
    std::array<std::size_t, 8> tcp_route_masks{};
    std::uint8_t TcpPolicies() const;
#endif
  };
  std::map<Uid, RouteUsers> route_users_;
  std::map<Uid, std::size_t> hole_users_;
#if AE_SUPPORT_P2P
  // Streams to one peer with identical eligible paths share the cutover.
  std::map<std::tuple<Uid, bool, bool, bool, bool>,
           std::weak_ptr<PeerRouteHandover>>
      handovers_;
  struct IngressHistory {
    PeerReceiptHistory receipts;
    std::uint64_t last_used{};
  };
  std::map<std::pair<Uid, Uid>, IngressHistory> ingress_;
  std::uint64_t ingress_clock_{};
#endif
  std::vector<PeerService> direct_services_;
  PeerDeliveryWindow receive_window_;
  Uid delivery_epoch_{};
  std::uint64_t delivery_number_{};
  std::map<std::pair<Uid, std::uint32_t>,
           std::array<TransportStatistics, kPeerRouteCount>>
      traffic_;
};

}  // namespace ae

#endif  // AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_MANAGER_H_
