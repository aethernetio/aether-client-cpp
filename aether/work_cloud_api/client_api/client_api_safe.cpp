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

#include "aether/work_cloud_api/client_api/client_api_safe.h"

#include <cassert>

#include "aether/api_protocol/api_protocol.h"

#include "aether/tele.h"

namespace ae {

void ClientApiSafe::ProbeReport(ae::ProbeReport report) {
  work_reply_event_.Emit(work_reply::ProbeReport{std::move(report)});
}

void ClientApiSafe::SendAddToAccessGroupResult(Uid group_id, Uid uid, bool ok) {
  work_reply_event_.Emit(work_reply::SendAddToAccessGroupResult{std::move(group_id), std::move(uid), std::move(ok)});
}

void ClientApiSafe::SendRemoveFromAccessGroupResult(Uid group_id, Uid uid, bool ok) {
  work_reply_event_.Emit(work_reply::SendRemoveFromAccessGroupResult{std::move(group_id), std::move(uid), std::move(ok)});
}

void ClientApiSafe::SendAccessGroupsOfClient(Uid uid, std::vector<Uid> group_ids) {
  work_reply_event_.Emit(work_reply::SendAccessGroupsOfClient{std::move(uid), std::move(group_ids)});
}

void ClientApiSafe::SendAccessGroup(WorkAccessGroup group) {
  work_reply_event_.Emit(work_reply::SendAccessGroup{std::move(group)});
}

void ClientApiSafe::SendClientActivity(Uid uid, std::vector<ClientActivity> activities) {
  work_reply_event_.Emit(work_reply::SendClientActivity{std::move(uid), std::move(activities)});
}

void ClientApiSafe::SendClientLogs(Uid uid, std::vector<ClientLogEntry> logs) {
  work_reply_event_.Emit(work_reply::SendClientLogs{std::move(uid), std::move(logs)});
}

void ClientApiSafe::SendClientConnections(Uid uid, std::vector<ClientConnectionInfo> connections) {
  work_reply_event_.Emit(work_reply::SendClientConnections{std::move(uid), std::move(connections)});
}

void ClientApiSafe::SendClientMessages(Uid uid, std::vector<MessageInfo> messages) {
  work_reply_event_.Emit(work_reply::SendClientMessages{std::move(uid), std::move(messages)});
}

void ClientApiSafe::SendUap(Uid uid, Uap uap) {
  work_reply_event_.Emit(work_reply::SendUap{std::move(uid), std::move(uap)});
}

void ClientApiSafe::SendWebRtcSession(Uid uid, WebRtcSession session) {
  work_reply_event_.Emit(work_reply::SendWebRtcSession{std::move(uid), std::move(session)});
}

void ClientApiSafe::SendServers(std::vector<ServerDescriptorWithGeo> servers) {
  work_reply_event_.Emit(work_reply::SendServers{std::move(servers)});
}

void ClientApiSafe::SendSelfDestructAck() {
  work_reply_event_.Emit(work_reply::SendSelfDestructAck{});
}

void ClientApiSafe::SendOpenReceiveWindowAck() {
  work_reply_event_.Emit(work_reply::SendOpenReceiveWindowAck{});
}

void ClientApiSafe::SendAlias(Uid alias) {
  work_reply_event_.Emit(work_reply::SendAlias{std::move(alias)});
}

void ClientApiSafe::SendSetAliasAck() {
  work_reply_event_.Emit(work_reply::SendSetAliasAck{});
}

void ClientApiSafe::SendAccessedClients(Uid uid, std::vector<Uid> clients) {
  work_reply_event_.Emit(work_reply::SendAccessedClients{std::move(uid), std::move(clients)});
}

void ClientApiSafe::SendAccessCheckResult2(Uid uid1, Uid uid2, bool ok) {
  work_reply_event_.Emit(work_reply::SendAccessCheckResult2{std::move(uid1), std::move(uid2), std::move(ok)});
}

void ClientApiSafe::SendAccessCheckAck(Uid uid) {
  work_reply_event_.Emit(work_reply::SendAccessCheckAck{std::move(uid)});
}

void ClientApiSafe::SendNewAccessGroupId(Uid owner, Uid group_id) {
  work_reply_event_.Emit(work_reply::SendNewAccessGroupId{std::move(owner), std::move(group_id)});
}


void ServerApiByUidClient::SendBalance(std::int64_t balance) {
  reply_event_.Emit(target_uid_, Balance{balance});
}

void ServerApiByUidClient::SendSetParentAck() {
  reply_event_.Emit(target_uid_, SetParentAck{});
}

void ServerApiByUidClient::SendBlockAck() {
  reply_event_.Emit(target_uid_, BlockAck{});
}

void ServerApiByUidClient::SendCloudPosition(CloudConfig const& config) {
  reply_event_.Emit(target_uid_, CloudPosition{config});
}

void ServerApiByUidClient::SendParent(Uid const& uid) {
  reply_event_.Emit(target_uid_, Parent{uid});
}

void ServerApiByUidClient::SendBeneficiary(Uid const& uid) {
  reply_event_.Emit(target_uid_, Beneficiary{uid});
}

void ServerApiByUidClient::SendSetBeneficiaryAck() {
  reply_event_.Emit(target_uid_, SetBeneficiaryAck{});
}

void ServerApiByUidClient::SendBlockTime(std::int64_t time) {
  reply_event_.Emit(target_uid_, BlockTime{time});
}

void ServerApiByUidClient::SendUnblockAck() {
  reply_event_.Emit(target_uid_, UnblockAck{});
}

void ServerApiByUidClient::SendCreateTime(std::int64_t time) {
  reply_event_.Emit(target_uid_, CreateTime{time});
}

void ServerApiByUidClient::SendOnlineTime(std::int64_t time) {
  reply_event_.Emit(target_uid_, OnlineTime{time});
}

void ServerApiByUidClient::SendAddAccessGroupResult(Uid const& group_id, bool ok) {
  reply_event_.Emit(target_uid_, AddAccessGroupResult{group_id, ok});
}

void ServerApiByUidClient::SendRemoveAccessGroupResult(Uid const& group_id, bool ok) {
  reply_event_.Emit(target_uid_, RemoveAccessGroupResult{group_id, ok});
}

void ServerApiByUidClient::SendSetMsgQueueLimitAck() {
  reply_event_.Emit(target_uid_, SetMsgQueueLimitAck{});
}

void ServerApiByUidClient::SendSetMsgTimeLimitAck() {
  reply_event_.Emit(target_uid_, SetMsgTimeLimitAck{});
}

void ServerApiByUidClient::SendAddServersToCloudAck() {
  reply_event_.Emit(target_uid_, AddServersToCloudAck{});
}

void ServerApiByUidClient::SendRemoveServersFromCloudAck() {
  reply_event_.Emit(target_uid_, RemoveServersFromCloudAck{});
}


bool ServerApiByUidClient::Parse(Uid const& uid, ProtocolContext& context,
                                 DataBuffer const& data) {
  auto const previous_uid = target_uid_;
  target_uid_ = uid;
  auto parser = ApiParser{context, data};
  auto const parsed = parser.Parse(*this);
  target_uid_ = previous_uid;
  return parsed;
}

void ClientApiSafe::ClientInteraction(Uid const& uid,
                                      SubApi<ServerApiByUidClient> calls) {
  if (!by_uid_.Parse(uid, server_context().protocol_context(),
                     std::move(calls).buffer())) {
    server_context().reader().Cancel();
  }
}

ClientApiSafe::ClientApiSafe(EventSystem& event_system)
    : ping_ack_event{event_system},
      by_uid_{event_system},
      work_reply_event_{event_system},
      signed_uid_event_{event_system},
      send_message_event_{event_system},
      send_server_descriptor_event_{event_system},
      send_cloud_event_{event_system},
      request_telemetry_event_{event_system},

      send_cloud_configs_{event_system},
      client_timing_event_{event_system},
      session_id_event_{event_system},
      response_for_event_{event_system},
      ping_ack_context_event_{event_system} {}

void ClientApiSafe::PingAck() {
  // Snapshot the marker at decode time, before queued or reentrant callbacks
  // can parse another packet and change the current response context.
  ping_ack_context_event_.Emit(response_session_id_);
  ping_ack_event.Emit();
}

void ClientApiSafe::SendSignedUid(std::vector<Key> const& keys,
                                  std::vector<Sign> const& signs) {
  signed_uid_event_.Emit(keys, signs);
}

void ClientApiSafe::SendClientTiming(Uid const& uid,
                                     ClientTiming const& timing) {
  client_timing_event_.Emit(uid, timing);
}

void ClientApiSafe::ChangeParent(Uid const& uid) {
  work_reply_event_.Emit(work_reply::ChangeParent{uid});
}

void ClientApiSafe::ChangeAlias(Uid const& alias) {
  work_reply_event_.Emit(work_reply::ChangeAlias{alias});
}

void ClientApiSafe::SendRoomInbox(Uid request, std::string error) {
  work_reply_event_.Emit(work_reply::RoomInboxResult{request, std::move(error)});
}

void ClientApiSafe::SendInbox(Uid request, Uid receiver, std::string error,
                              Uid parent, std::int32_t depth, std::vector<InboxRule> rules) {
  work_reply_event_.Emit(work_reply::Inbox{request, receiver, std::move(error),
                                           parent, depth, std::move(rules)});
}

void ClientApiSafe::NewChildren(std::vector<Uid> const& uids) {
  work_reply_event_.Emit(work_reply::NewChildren{uids});
}

void ClientApiSafe::SendMessages(std::vector<AeMessage> const& messages) {
  for (auto const& msg : messages) {
    send_message_event_.Emit(msg);
  }
}

void ClientApiSafe::SendServerDescriptor(
    ServerDescriptor const& server_descriptor) {
  send_server_descriptor_event_.Emit(server_descriptor);
}

void ClientApiSafe::SendServerDescriptors(
    std::vector<ServerDescriptor> const& server_descriptors) {
  for (auto const& sd : server_descriptors) {
    send_server_descriptor_event_.Emit(sd);
  }
}

void ClientApiSafe::SendCloud(Uid const& uid, CloudDescriptor const& cloud) {
  send_cloud_event_.Emit(uid, cloud);
}

void ClientApiSafe::SendClouds(
    std::vector<UidAndCloudDescriptor> const& clouds) {
  for (auto const& cloud : clouds) {
    send_cloud_event_.Emit(cloud.uid, cloud.cloud);
  }
}

void ClientApiSafe::RequestTelemetry() { request_telemetry_event_.Emit(); }

void ClientApiSafe::ReceiveAccessGroups(std::vector<WorkAccessGroup> groups) {
  work_reply_event_.Emit(work_reply::SendAccessGroups{std::move(groups)});
}

void ClientApiSafe::ReceiveAccessGroupForClient(Uid uid, std::vector<Uid> groups) {
  work_reply_event_.Emit(work_reply::SendAccessGroupForClient{uid, std::move(groups)});
}

void ClientApiSafe::ReceiveAddItemsToAccessGroup(Uid id, std::vector<Uid> groups) {
  work_reply_event_.Emit(work_reply::AddItemsToAccessGroup{id, std::move(groups)});
}

void ClientApiSafe::ReceiveRemoveItemsFromAccessGroup(Uid id, std::vector<Uid> groups) {
  work_reply_event_.Emit(work_reply::RemoveItemsFromAccessGroup{id, std::move(groups)});
}

void ClientApiSafe::ReceiveAddAccessGroupsToClient(Uid uid, std::vector<Uid> groups) {
  work_reply_event_.Emit(work_reply::AddAccessGroupsToClient{uid, std::move(groups)});
}

void ClientApiSafe::ReceiveRemoveAccessGroupsFromClient(Uid uid, std::vector<Uid> groups) {
  work_reply_event_.Emit(work_reply::RemoveAccessGroupsFromClient{uid, std::move(groups)});
}

void ClientApiSafe::SendAccessGroups(
    [[maybe_unused]] std::vector<AccessGroup> const& access_group) {
  AETHER_TELED_DEBUG("SendAccessGroups");
}
void ClientApiSafe::SendAccessGroupForClient(
    [[maybe_unused]] Uid const& uid,
    [[maybe_unused]] std::vector<std::uint64_t> const& groups) {
  AETHER_TELED_DEBUG("SendAccessGroupForClient");
}
void ClientApiSafe::AddItemsToAccessGroup(
    [[maybe_unused]] std::uint64_t id,
    [[maybe_unused]] std::vector<Uid> const& groups) {
  AETHER_TELED_DEBUG("AddItemsToAccessGroup");
}
void ClientApiSafe::RemoveItemsFromAccessGroup(
    [[maybe_unused]] std::uint64_t id,
    [[maybe_unused]] std::vector<Uid> const& groups) {
  AETHER_TELED_DEBUG("RemoveItemsFromAccessGroup");
}
void ClientApiSafe::AddAccessGroupsToClient(
    [[maybe_unused]] Uid const& uid,
    [[maybe_unused]] std::vector<std::uint64_t> const& groups) {
  AETHER_TELED_DEBUG("AddAccessGroupsToClient");
}
void ClientApiSafe::RemoveAccessGroupsFromClient(
    [[maybe_unused]] Uid const& uid,
    [[maybe_unused]] std::vector<std::uint64_t> const& groups) {
  AETHER_TELED_DEBUG("RemoveAccessGroupsFromClient");
}
void ClientApiSafe::SendAllAccessedClients(Uid const& uid, std::vector<Uid> const& clients) {
  work_reply_event_.Emit(work_reply::SendAllAccessedClients{uid, clients});
}
void ClientApiSafe::SendAccessCheckResults(std::vector<AccessCheckResult> const& results) {
  work_reply_event_.Emit(work_reply::SendAccessCheckResults{results});
}

void ClientApiSafe::SendMessage(AeMessage const& msg) {
  send_message_event_.Emit(msg);
}

void ClientApiSafe::SendCLoudConfig(std::vector<CloudConfig> const& configs) {
  AETHER_TELED_DEBUG("Received cloud configs count {}", configs.size());
  send_cloud_configs_.Emit(configs);
}

void ClientApiSafe::OnSessionId(PackedSize session_id) {
  session_id_ = session_id;
  AE_TELED_DEBUG("Session id assigned {}",
                 static_cast<std::uint64_t>(session_id));
  session_id_event_.Emit(session_id);
}

void ClientApiSafe::OnResponseFor(PackedSize session_id) {
  response_session_id_ = session_id;
  response_for_event_.Emit(session_id);
}

}  // namespace ae
