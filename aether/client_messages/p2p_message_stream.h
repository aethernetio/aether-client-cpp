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

#ifndef AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_H_
#define AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_H_

#include <cstdint>
#include <list>
#include <memory>
#include <optional>

#include "aether/client_messages/priority_send_queue.h"
#include "aether/common.h"
#include "aether/config.h"

#include "aether-objects/ptr/ptr_view.h"
#include "aether/ae_context.h"
#include "aether/types/uid.h"

#include "aether/write_action/buffer_write.h"

#include "aether/client_messages/p2p_port_handle.h"
#include "aether/cloud_connections/cloud_server_connections.h"
#include "aether/connection_manager/client_cloud_manager.h"

#include "aether/actions/action_pool.h"
#include "aether/peer/peer_delivery.h"
#include "aether/peer/peer_types.h"
#include "aether/peer/peer_write_action.h"
#include "aether/prepared_packet/packet_encoder.h"
#include "aether/streams/stream_definition.h"
#include "aether/tasks/manual_task_scheduler.h"

namespace ae {
class Client;
class Cloud;
class PeerTransport;
namespace p2p_stream_internal {
class MessageSendStream;
}  // namespace p2p_stream_internal

#if AE_SUPPORT_RAW_BALANCER
struct RawSendBinding {
  std::shared_ptr<PrioritySendQueue> resource;
  unsigned weight{1};
};

#endif
class P2pStream final : public ByteIStream {
 public:
  enum class TransportMode { kAny, kUdpOnly };
  P2pStream(
      AeContext const& ae_context, Ptr<Client> const& client, Uid destination,
      P2pPortHandle handle,
      RequestPolicy::Variant send_request_policy = RequestPolicy::MainServer{},
      StreamRoutePolicy route_policy = {}, StreamSendPolicy send_policy = {},
#if AE_SUPPORT_RAW_BALANCER
      RawSendBinding binding = {},
#endif
      TransportMode transport_mode = TransportMode::kAny);

  ~P2pStream() override;

  AE_CLASS_NO_COPY_MOVE(P2pStream);

  WriteAction& Write(DataBuffer&& data) override;
  // Direct-only opt-in. A successful call has already submitted the datagram
  // to the local socket. False means no bytes were accepted. Call from the
  // stream's scheduler thread, as for Write().
  [[nodiscard]] bool TryWriteImmediateDirectDatagram(DataBuffer&& data);
  StreamUpdateEvent const& stream_update_event() override;
  StreamInfo stream_info() const override;
  OutDataEvent const& out_data_event() override;
  void Restream() override;

#if AE_SUPPORT_RAW_BALANCER
  // Valid for a bound Raw producer. A null return leaves the input untouched.
  WriteAction* TryWriteRaw(DataBuffer&& data);
#endif
  void WriteOut(DataBuffer const& data);
  Uid const& destination() const;
  struct SendPathTransportView {
    StreamInfo aggregated{};
    // Eligible transports for an application write at this instant.
    bool linked_udp_endpoint{false};
    bool linked_tcp_endpoint{false};
    bool direct_udp_endpoint{false};
    bool direct_tcp_endpoint{false};
    bool direct_confirmed{false};
    bool relay_for_payload{false};
    // These relay channels may remain linked as warm backups after cutover.
    bool relay_udp_endpoint{false};
    bool relay_tcp_endpoint{false};
  };
  SendPathTransportView InspectSendPathTransport() const;
  std::array<TransportStatistics, kPeerRouteCount> statistics() const;

 private:
  static constexpr auto kBufferCapacity = AE_P2P_MESSAGE_STREAM_BUFFER_CAPACITY;
  using Buffer = BufferWrite<AeMessage, kBufferCapacity>;

  void ConnectReceive();
  void ConnectSend();
  bool RelayUsable() const;
  WriteAction* SendRelay(AeMessage const& frame, bool mirror);
#if AE_SUPPORT_P2P
  std::optional<PeerPath> DirectPath(Client& client) const;
  void UpdatePeerRoute();
  void PruneFinishedRelayWrites();
  bool RelayCopyAvailable();
#endif

  std::unique_ptr<CloudServerConnections> MakeDestinationCloudConn(
      Ptr<Cloud> const& cloud,
      std::unique_ptr<IServerConnectionFactory> factory);
  WriteAction* OnWrite(AeMessage&& message);
  WriteAction* SendNow(AeMessage const& message);
  bool CanWriteImmediateDirectDatagram() const {
#if AE_SUPPORT_RAW_BALANCER
    if (binding_.resource) {
      return false;
    }
#endif
    return !route_policy_.cloud && send_policy_.immediate_direct_datagram;
  }

  AeContext ae_context_;
  PtrView<Client> client_;
  Uid destination_{};

  P2pPortHandle handle_;
  RequestPolicy::Variant send_request_policy_;
  StreamRoutePolicy route_policy_;
  StreamSendPolicy send_policy_;
  TransportMode transport_mode_;
  bool HasCredit(Client& client) const;
#if AE_SUPPORT_RAW_BALANCER
  RawSendBinding binding_;
  std::optional<unsigned> raw_flow_;
#endif
  bool queue_writable_{true};
  Subscription send_writable_sub_;
  std::optional<FailedWriteAction> failed_write_;
  bool connecting_cloud_{};
#if AE_SUPPORT_P2P
  std::shared_ptr<PeerRouteHandover> handover_;
  struct PendingRelayWrite {
    EventSystem::Key finished_event{};
    Subscription completion;
  };
  std::list<PendingRelayWrite> pending_relay_writes_;
  TaskSubscription release_relay_;
#endif

  // connection to destination cloud
  std::unique_ptr<CloudServerConnections> dest_cloud_conn_;
  Buffer buffer_write_;
  std::unique_ptr<p2p_stream_internal::MessageSendStream> message_send_stream_;

  OutDataEvent out_data_event_;
  StreamUpdateEvent stream_update_event_;

  Subscription get_client_cloud_sub_;
  Subscription relay_update_sub_;
  TaskSubscription cloud_retry_sub_;
  Subscription out_data_sub_;
  Subscription peer_changed_sub_;
  ActionPool<AeContext, PeerWriteAction, 64> peer_writes_;
};

#if AE_SUPPORT_RAW_BALANCER
// Receiver half of a dedicated simplex balanced port. Keep this object and
// the ordinary reverse P2pStream alive while receiving. The returned view
// expires with the incoming DataBuffer. Receipts themselves are best effort.
class RawReceiptSink {
 public:
  RawReceiptSink() = default;
  AE_CLASS_NO_COPY_MOVE(RawReceiptSink)
  std::optional<std::span<std::uint8_t const>> Receive(P2pStream& reverse,
                                                       DataBuffer const& frame);

 private:
  Subscription sending_;
};

#endif
}  // namespace ae

#endif  // AETHER_CLIENT_MESSAGES_P2P_MESSAGE_STREAM_H_
