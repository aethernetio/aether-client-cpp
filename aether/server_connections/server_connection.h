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

#ifndef AETHER_SERVER_CONNECTIONS_SERVER_CONNECTION_H_
#define AETHER_SERVER_CONNECTIONS_SERVER_CONNECTION_H_

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include "aether/peer/peer_types.h"

#include "aether-objects/ptr/ptr.h"
#include "aether-objects/ptr/ptr_view.h"
#include "aether/ae_context.h"
#include "aether/events/events.h"

#include "aether/server_connections/channel_select_action.h"
#include "aether/stream_api/istream.h"

namespace ae {
class Server;
class Channel;

struct ChannelEntry {
  PtrView<Channel> channel;
  std::optional<Protocol> protocol;
  bool failed = false;
};

class ServerUdpProbe {
 public:
  enum class Stage { kReachability, kAuthenticated };

  virtual ~ServerUdpProbe() = default;
  virtual DataBuffer Request(Stage stage) = 0;
  virtual bool Response(Stage stage, DataBuffer const& packet) = 0;
  // Log in on the selected route without changing the outstanding UDP
  // challenge.
  virtual DataBuffer Rebind() = 0;
};

class ServerConnection final : public ByteIStream {
 public:
  using ServerErrorEvent = Event<void()>;
  using ChannelChangedEvent = Event<void()>;

  ServerConnection(AeContext const& ae_context, Ptr<Server> const& server,
                   ServerUdpProbe* udp_probe = nullptr);

  WriteAction& Write(DataBuffer&& in_data) override;
  StreamUpdateEvent const& stream_update_event() override;
  StreamInfo stream_info() const override;
  OutDataEvent const& out_data_event() override;
  void Restream() override;

  ServerErrorEvent const& server_error_event();
  ChannelChangedEvent const& channel_changed_event();

  Ptr<Channel> current_channel() const;
  std::map<Endpoint, TransportStatistics> const& transport_statistics() const {
    return transport_statistics_;
  }

 private:
  friend struct ServerConnectionTestAccess;

  struct ChannelSlot {
    ChannelEntry* entry{};
    std::optional<ChannelSelectAction> build;
    std::unique_ptr<ByteIStream> stream;
    Subscription build_sub;
    Subscription state_sub;
    Subscription data_sub;

    void Reset();
  };

  void InitChannels();
  ChannelEntry* NextChannel(bool udp);
  void SelectChannel();
  void DeferSelectChannel();
  void Build(ChannelSlot& slot, ChannelEntry& entry);
  void Activate(ChannelSlot& slot);
  void StreamUpdated(ChannelSlot& slot);
  void ChannelFailed(ChannelSlot& slot);
  void BeginProbe(ServerUdpProbe::Stage stage);
  void SendProbe();
  void RetryUdp();
  void ReleasePrimary();
  void OnRead(ChannelSlot& slot, DataBuffer const& data);
  void ServerError();
  void DeferServerError();

  AeContext ae_context_;
  PtrView<Server> server_;
  ServerUdpProbe* udp_probe_;
  std::vector<ChannelEntry> channels_;
  ChannelSlot primary_;
  // Allocated only for registered clients allowed to use both UDP and TCP.
  std::unique_ptr<ChannelSlot> udp_;
  ChannelSlot* active_{};
  bool ever_active_{};
  bool full_connected_{};
  bool primary_used_{};
  std::size_t pending_primary_writes_{};
  MultiSubscription primary_writes_;
  ServerUdpProbe::Stage probe_stage_{};
  bool probe_sent_{};
  Subscription probe_write_sub_;
  TaskSubscription probe_timeout_;
  TaskSubscription retry_udp_;
  std::chrono::seconds retry_delay_{5};
  StreamInfo stream_info_{};
  OutDataEvent out_data_event_;
  StreamUpdateEvent stream_update_event_;
  ServerErrorEvent server_error_;
  ChannelChangedEvent channel_changed_;
  TaskSubscription defer_sub_;
  std::map<Endpoint, TransportStatistics> transport_statistics_;
};
}  // namespace ae

#endif  // AETHER_SERVER_CONNECTIONS_SERVER_CONNECTION_H_
