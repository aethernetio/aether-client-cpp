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

#include "aether/work_cloud_api/work_server_api/authorized_api.h"

namespace ae {

void AuthorizedApi::SetRoomInbox(Uid const& request, std::vector<RoomInbox> const& receivers) {
  ClientMethod<&AuthorizedApi::SetRoomInbox>(request, receivers);
}

void AuthorizedApi::Inbox(Uid const& request, Uid const& receiver,
                          std::string const& action, std::string const& scope,
                          Uid const& source, std::int32_t depth) {
  ClientMethod<&AuthorizedApi::Inbox>(request, receiver, action, scope, source, depth);
}

void ServerApiByUid::GetBalance() {
  ClientMethod<&ServerApiByUid::GetBalance>();
}

void ServerApiByUid::SetParent(Uid const& uid) {
  ClientMethod<&ServerApiByUid::SetParent>(uid);
}

void ServerApiByUid::Block() {
  ClientMethod<&ServerApiByUid::Block>();
}

void ServerApiByUid::GetPosition() {
  ClientMethod<&ServerApiByUid::GetPosition>();
}

void ServerApiByUid::GetParent() {
  ClientMethod<&ServerApiByUid::GetParent>();
}

void ServerApiByUid::GetBeneficiary() {
  ClientMethod<&ServerApiByUid::GetBeneficiary>();
}

void ServerApiByUid::SetBeneficiary(Uid const& uid) {
  ClientMethod<&ServerApiByUid::SetBeneficiary>(uid);
}

void ServerApiByUid::GetBlockTime() {
  ClientMethod<&ServerApiByUid::GetBlockTime>();
}

void ServerApiByUid::Unblock() {
  ClientMethod<&ServerApiByUid::Unblock>();
}

void ServerApiByUid::CreateTime() {
  ClientMethod<&ServerApiByUid::CreateTime>();
}

void ServerApiByUid::OnlineTime() {
  ClientMethod<&ServerApiByUid::OnlineTime>();
}

void ServerApiByUid::AddAccessGroup(Uid const& group_id) {
  ClientMethod<&ServerApiByUid::AddAccessGroup>(group_id);
}

void ServerApiByUid::RemoveAccessGroup(Uid const& group_id) {
  ClientMethod<&ServerApiByUid::RemoveAccessGroup>(group_id);
}

void ServerApiByUid::SetMsgQueueLimit(std::int32_t limit) {
  ClientMethod<&ServerApiByUid::SetMsgQueueLimit>(limit);
}

void ServerApiByUid::SetMsgTimeLimit(std::int32_t seconds) {
  ClientMethod<&ServerApiByUid::SetMsgTimeLimit>(seconds);
}

void ServerApiByUid::AddServersToCloud(std::vector<ServerId> const& sids) {
  ClientMethod<&ServerApiByUid::AddServersToCloud>(sids);
}

void ServerApiByUid::RemoveServersFromCloud(std::vector<ServerId> const& sids) {
  ClientMethod<&ServerApiByUid::RemoveServersFromCloud>(sids);
}


void AuthorizedApi::BackId(std::int16_t id) {
  ClientMethod<&AuthorizedApi::BackId>(id);
}

void AuthorizedApi::SendMulticast(std::vector<Uid> const& uids, DataBuffer const& data) {
  ClientMethod<&AuthorizedApi::SendMulticast>(uids, data);
}

void AuthorizedApi::SendMessageWithResult(AeMessage const& msg) {
  ClientMethod<&AuthorizedApi::SendMessageWithResult>(msg);
}

void AuthorizedApi::CreateAccessGroup(Uid const& owner, std::vector<Uid> const& uids) {
  ClientMethod<&AuthorizedApi::CreateAccessGroup>(owner, uids);
}

void AuthorizedApi::AddToAccessGroup(Uid const& group_id, Uid const& uid) {
  ClientMethod<&AuthorizedApi::AddToAccessGroup>(group_id, uid);
}

void AuthorizedApi::RemoveFromAccessGroup(Uid const& group_id, Uid const& uid) {
  ClientMethod<&AuthorizedApi::RemoveFromAccessGroup>(group_id, uid);
}

void AuthorizedApi::GetAccessGroups(Uid const& uid) {
  ClientMethod<&AuthorizedApi::GetAccessGroups>(uid);
}

void AuthorizedApi::GetAccessGroup(Uid const& group_id) {
  ClientMethod<&AuthorizedApi::GetAccessGroup>(group_id);
}

void AuthorizedApi::GetAllAccessedClients(Uid const& uid) {
  ClientMethod<&AuthorizedApi::GetAllAccessedClients>(uid);
}

void AuthorizedApi::CheckAccessForSendMessage2(Uid const& uid1, Uid const& uid2) {
  ClientMethod<&AuthorizedApi::CheckAccessForSendMessage2>(uid1, uid2);
}

void AuthorizedApi::RequestAccessGroupsForClients(std::vector<Uid> const& uids) {
  ClientMethod<&AuthorizedApi::RequestAccessGroupsForClients>(uids);
}

void AuthorizedApi::RequestAccessGroupsItems(std::vector<Uid> const& ids) {
  ClientMethod<&AuthorizedApi::RequestAccessGroupsItems>(ids);
}

void AuthorizedApi::SendAccessGroupForClient(Uid const& uid, std::vector<Uid> const& groups) {
  ClientMethod<&AuthorizedApi::SendAccessGroupForClient>(uid, groups);
}

void AuthorizedApi::AddItemsToAccessGroup(Uid const& id, std::vector<Uid> const& groups) {
  ClientMethod<&AuthorizedApi::AddItemsToAccessGroup>(id, groups);
}

void AuthorizedApi::RemoveItemsFromAccessGroup(Uid const& id, std::vector<Uid> const& groups) {
  ClientMethod<&AuthorizedApi::RemoveItemsFromAccessGroup>(id, groups);
}

void AuthorizedApi::AddAccessGroupsToClient(Uid const& uid, std::vector<Uid> const& groups) {
  ClientMethod<&AuthorizedApi::AddAccessGroupsToClient>(uid, groups);
}

void AuthorizedApi::RemoveAccessGroupsFromClient(Uid const& uid, std::vector<Uid> const& groups) {
  ClientMethod<&AuthorizedApi::RemoveAccessGroupsFromClient>(uid, groups);
}

void AuthorizedApi::RequestAllAccessedClients(std::vector<Uid> const& uids) {
  ClientMethod<&AuthorizedApi::RequestAllAccessedClients>(uids);
}

void AuthorizedApi::RequestAccessCheck(std::vector<AccessCheckPair> const& requests) {
  ClientMethod<&AuthorizedApi::RequestAccessCheck>(requests);
}

void AuthorizedApi::GetClientActivity(Uid const& uid, std::int64_t from_time, std::int64_t to_time, std::int32_t limit) {
  ClientMethod<&AuthorizedApi::GetClientActivity>(uid, from_time, to_time, limit);
}

void AuthorizedApi::SearchClientLogs(Uid const& uid, std::string const& query, std::int32_t limit) {
  ClientMethod<&AuthorizedApi::SearchClientLogs>(uid, query, limit);
}

void AuthorizedApi::GetClientConnections(Uid const& uid, std::int32_t limit) {
  ClientMethod<&AuthorizedApi::GetClientConnections>(uid, limit);
}

void AuthorizedApi::GetClientMessages(Uid const& uid, std::int64_t from_time, std::int64_t to_time, std::int32_t limit) {
  ClientMethod<&AuthorizedApi::GetClientMessages>(uid, from_time, to_time, limit);
}

void AuthorizedApi::SetNextReadDelay(std::int64_t delay_millis) {
  ClientMethod<&AuthorizedApi::SetNextReadDelay>(delay_millis);
}

void AuthorizedApi::GetUap(Uid const& uid) {
  ClientMethod<&AuthorizedApi::GetUap>(uid);
}

void AuthorizedApi::RequestWebRtcSession(Uid const& uid) {
  ClientMethod<&AuthorizedApi::RequestWebRtcSession>(uid);
}

void AuthorizedApi::SelfDestruct() {
  ClientMethod<&AuthorizedApi::SelfDestruct>();
}

void AuthorizedApi::GetServers() {
  ClientMethod<&AuthorizedApi::GetServers>();
}

void AuthorizedApi::OpenReceiveWindow(std::int64_t duration_ms) {
  ClientMethod<&AuthorizedApi::OpenReceiveWindow>(duration_ms);
}

void AuthorizedApi::SwitchVersion(std::int32_t version) {
  ClientMethod<&AuthorizedApi::SwitchVersion>(version);
}

void AuthorizedApi::SetReceiveWindow(std::int64_t starts_in_ms, std::int64_t duration_ms) {
  ClientMethod<&AuthorizedApi::SetReceiveWindow>(starts_in_ms, duration_ms);
}

void AuthorizedApi::ProbePacket(std::int32_t test_id, std::int32_t sequence, DataBuffer const& payload) {
  ClientMethod<&AuthorizedApi::ProbePacket>(test_id, sequence, payload);
}

void AuthorizedApi::RequestProbeReport(std::int32_t test_id, std::int32_t first_sequence, std::int32_t count) {
  ClientMethod<&AuthorizedApi::RequestProbeReport>(test_id, first_sequence, count);
}

void AuthorizedApi::GetAlias() {
  ClientMethod<&AuthorizedApi::GetAlias>();
}

void AuthorizedApi::SetAlias(Uid const& alias) {
  ClientMethod<&AuthorizedApi::SetAlias>(alias);
}

void AuthorizedApi::PublishWebRtcSession(WebRtcSession const& session) {
  ClientMethod<&AuthorizedApi::PublishWebRtcSession>(session);
}


void AuthorizedApi::Client(Uid const& uid, SubApi<ServerApiByUid> calls) {
  ServerApiByUid api;
  auto data = std::move(calls)(api, client_context());
  ClientMethod<&AuthorizedApi::Client>(uid, std::move(data));
}

void AuthorizedApi::RequestSignedUid(std::vector<Key> const& keys) {
  ClientMethod<&AuthorizedApi::RequestSignedUid>(keys);
}

void AuthorizedApi::Ping(std::uint64_t next_connect_ms_duration,
                         std::uint64_t rx_window_ms) {
  ClientMethod<&AuthorizedApi::Ping>(next_connect_ms_duration, rx_window_ms);
}

void AuthorizedApi::SendMessage(AeMessage const& message) {
  ClientMethod<&AuthorizedApi::SendMessage>(message);
}
void AuthorizedApi::SendMessages(std::vector<AeMessage> const& messages) {
  ClientMethod<&AuthorizedApi::SendMessages>(messages);
}

void AuthorizedApi::CheckAccessForSendMessage(Uid const& uid) {
  ClientMethod<&AuthorizedApi::CheckAccessForSendMessage>(uid);
}

void AuthorizedApi::ResolveServer(std::vector<ServerId> const& sids) {
  ClientMethod<&AuthorizedApi::ResolveServer>(sids);
}
void AuthorizedApi::ResolveClouds(std::vector<Uid> const& uids) {
  ClientMethod<&AuthorizedApi::ResolveClouds>(uids);
}

void AuthorizedApi::GetClientTiming(Uid const& uid) {
  ClientMethod<&AuthorizedApi::GetClientTiming>(uid);
}

void AuthorizedApi::SendTelemetry(Telemetric const& telemetric) {
  ClientMethod<&AuthorizedApi::SendTelemetry>(telemetric);
}

void AuthorizedApi::ReportAppliedConfigs(
    std::vector<AppliedConfig> const& configs) {
  ClientMethod<&AuthorizedApi::ReportAppliedConfigs>(configs);
}

void AuthorizedApi::SetSessionId(PackedSize session_id) {
  ClientMethod<&AuthorizedApi::SetSessionId>(session_id);
}

}  // namespace ae
