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

#ifndef AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_SAFE_H_
#define AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_SAFE_H_

#include <optional>

#include "aether/types/uid.h"

#include "aether/api_protocol/api_protocol.h"
#include "aether/crypto/key.h"
#include "aether/crypto/sign.h"
#include "aether/events/events.h"

#include "aether/work_cloud_api/ae_message.h"
#include "aether/work_cloud_api/client_timing.h"
#include "aether/work_cloud_api/cloud_configs.h"
#include "aether/work_cloud_api/server_descriptor.h"

#include "aether/work_cloud_api/server_api_by_uid.h"
#include "aether/work_cloud_api/work_replies.h"

namespace ae {
struct AccessGroup {
  AE_REFLECT_MEMBERS(owner, id, data);
  Uid owner;
  std::uint64_t id;
  DataBuffer data;
};


class ClientApiSafe : public DeclareApi<ClientApiSafe> {
 public:
  explicit ClientApiSafe(EventSystem& event_system);

  void ChangeParent(Uid const& uid);
  void ChangeAlias(Uid const& uid);
  void NewChildren(std::vector<Uid> const& uids);
  void SendInbox(Uid request, Uid receiver, std::string error, Uid parent,
                 std::int32_t depth, std::vector<InboxRule> rules);
  void SendRoomInbox(Uid request, std::string error);
  void SendMessages(std::vector<AeMessage> const& messages);

  void SendServerDescriptor(ServerDescriptor const& server_descriptor);
  void SendServerDescriptors(
      std::vector<ServerDescriptor> const& server_descriptors);
  void SendCloud(Uid const& uid, CloudDescriptor const& cloud);
  void SendClouds(std::vector<UidAndCloudDescriptor> const& clouds);

  void RequestTelemetry();

  void SendAccessGroups(std::vector<AccessGroup> const& access_group);
  void SendAccessGroupForClient(Uid const& uid,
                                std::vector<std::uint64_t> const& groups);
  void AddItemsToAccessGroup(std::uint64_t id, std::vector<Uid> const& groups);
  void RemoveItemsFromAccessGroup(std::uint64_t id,
                                  std::vector<Uid> const& groups);
  void AddAccessGroupsToClient(Uid const& uid,
                               std::vector<std::uint64_t> const& groups);
  void RemoveAccessGroupsFromClient(Uid const& uid,
                                    std::vector<std::uint64_t> const& groups);
  void SendAllAccessedClients(Uid const& uid,
                              std::vector<Uid> const& accessed_clients);
  void SendAccessCheckResults(std::vector<AccessCheckResult> const& results);
  void SendMessage(AeMessage const& message);

  void SendCLoudConfig(std::vector<CloudConfig> const& configs);

  // Session tags use the server's intpack wire encoding.
  void OnSessionId(PackedSize session_id);
  void OnResponseFor(PackedSize session_id);

  ReturnResultApi return_result;

  void ClientInteraction(Uid const& uid, SubApi<ServerApiByUidClient> calls);
  ServerApiByUidClient& by_uid() { return by_uid_; }

  void PingAck();
  void SendClientTiming(Uid const& uid, ClientTiming const& timing);
  void SendSignedUid(std::vector<Key> const& keys,
                     std::vector<Sign> const& signs);
  auto const& signed_uid_event() const { return signed_uid_event_; }

  Event<void()> ping_ack_event;

  void ProbeReport(ae::ProbeReport report);
  void SendAddToAccessGroupResult(Uid group_id, Uid uid, bool ok);
  void SendRemoveFromAccessGroupResult(Uid group_id, Uid uid, bool ok);
  void SendAccessGroupsOfClient(Uid uid, std::vector<Uid> group_ids);
  void SendAccessGroup(WorkAccessGroup group);
  void SendClientActivity(Uid uid, std::vector<ClientActivity> activities);
  void SendClientLogs(Uid uid, std::vector<ClientLogEntry> logs);
  void SendClientConnections(Uid uid, std::vector<ClientConnectionInfo> connections);
  void SendClientMessages(Uid uid, std::vector<MessageInfo> messages);
  void SendUap(Uid uid, Uap uap);
  void SendWebRtcSession(Uid uid, WebRtcSession session);
  void SendServers(std::vector<ServerDescriptorWithGeo> servers);
  void SendSelfDestructAck();
  void SendOpenReceiveWindowAck();
  void SendAlias(Uid alias);
  void SendSetAliasAck();
  void SendAccessedClients(Uid uid, std::vector<Uid> clients);
  void SendAccessCheckResult2(Uid uid1, Uid uid2, bool ok);
  void SendAccessCheckAck(Uid uid);
  void SendNewAccessGroupId(Uid owner, Uid group_id);

  void ReceiveAccessGroups(std::vector<WorkAccessGroup> groups);

  void ReceiveAccessGroupForClient(Uid uid, std::vector<Uid> groups);

  void ReceiveAddItemsToAccessGroup(Uid id, std::vector<Uid> groups);

  void ReceiveRemoveItemsFromAccessGroup(Uid id, std::vector<Uid> groups);

  void ReceiveAddAccessGroupsToClient(Uid uid, std::vector<Uid> groups);

  void ReceiveRemoveAccessGroupsFromClient(Uid uid, std::vector<Uid> groups);

  auto const& work_reply_event() const { return work_reply_event_; }

  API_LIST(METHOD(86, SendRoomInbox), METHOD(85, SendInbox), METHOD(23, ProbeReport),
           METHOD(27, SendAddToAccessGroupResult),
           METHOD(28, SendRemoveFromAccessGroupResult),
           METHOD(30, SendAccessGroupsOfClient),
           METHOD(31, SendAccessGroup),
           METHOD(34, SendClientActivity),
           METHOD(35, SendClientLogs),
           METHOD(36, SendClientConnections),
           METHOD(37, SendClientMessages),
           METHOD(38, SendUap),
           METHOD(39, SendWebRtcSession),
           METHOD(40, SendServers),
           METHOD(42, SendSelfDestructAck),
           METHOD(43, SendOpenReceiveWindowAck),
           METHOD(44, SendAlias),
           METHOD(45, SendSetAliasAck),
           METHOD(32, SendAccessedClients),
           METHOD(33, SendAccessCheckResult2),
           METHOD(29, SendAccessCheckAck),
           METHOD(26, SendNewAccessGroupId),
           METHOD(3, ChangeParent), METHOD(4, ChangeAlias),
           METHOD(5, NewChildren), METHOD(6, SendMessages),
           METHOD(7, SendServerDescriptor), METHOD(8, SendServerDescriptors),
           METHOD(9, SendCloud), METHOD(10, SendClouds),
           METHOD(11, RequestTelemetry), METHOD(12, ReceiveAccessGroups),
           METHOD(13, ReceiveAccessGroupForClient),
           METHOD(14, ReceiveAddItemsToAccessGroup),
           METHOD(15, ReceiveRemoveItemsFromAccessGroup),
           METHOD(16, ReceiveAddAccessGroupsToClient),
           METHOD(17, ReceiveRemoveAccessGroupsFromClient),
           METHOD(18, SendAllAccessedClients),
           METHOD(19, SendAccessCheckResults), METHOD(20, SendMessage),

           METHOD(21, SendCLoudConfig), METHOD(22, ClientInteraction), METHOD(24, PingAck),
           METHOD(41, SendClientTiming), METHOD(71, SendSignedUid),
           METHOD(72, OnSessionId), METHOD(73, OnResponseFor));

  auto const& send_message_event() { return send_message_event_; }
  auto const& send_cloud_event() { return send_cloud_event_; }
  auto const& send_server_descriptor_event() {
    return send_server_descriptor_event_;
  }
  auto const& request_telemetry_event() { return request_telemetry_event_; }
  auto const& send_cloud_configs() { return send_cloud_configs_; }
  auto const& client_timing_event() const { return client_timing_event_; }

  std::optional<std::int16_t> response_back_id() const {
    return response_back_id_;
  }

  std::uint64_t session_id() const { return session_id_; }
  std::uint64_t response_session_id() const { return response_session_id_; }
  void ResetResponseContext() { response_session_id_ = 0; }

  auto const& session_id_event() { return session_id_event_; }
  auto const& response_for_event() { return response_for_event_; }
  auto const& ping_ack_context_event() { return ping_ack_context_event_; }

 private:
  friend class ClientApiUnsafe;
  std::optional<std::int16_t> response_back_id_;
  ServerApiByUidClient by_uid_;
  Event<void(WorkReply const&)> work_reply_event_;
  Event<void(std::vector<Key> const&, std::vector<Sign> const&)>
      signed_uid_event_;
  Event<void(AeMessage const& message)> send_message_event_;
  Event<void(ServerDescriptor const& server_descriptor)>
      send_server_descriptor_event_;
  Event<void(Uid const& uid, CloudDescriptor const& cloud)> send_cloud_event_;
  Event<void()> request_telemetry_event_;
  Event<void(std::vector<CloudConfig> const& configs)> send_cloud_configs_;

  Event<void(Uid const&, ClientTiming const&)> client_timing_event_;
  Event<void(std::uint64_t)> session_id_event_;
  Event<void(std::uint64_t)> response_for_event_;
  Event<void(std::uint64_t)> ping_ack_context_event_;
  std::uint64_t session_id_{0};
  std::uint64_t response_session_id_{0};
};
}  // namespace ae

#endif  // AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_SAFE_H_
