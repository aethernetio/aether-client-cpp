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

#ifndef AETHER_WORK_CLOUD_API_WORK_SERVER_API_AUTHORIZED_API_H_
#define AETHER_WORK_CLOUD_API_WORK_SERVER_API_AUTHORIZED_API_H_

#include <string>
#include <vector>

#include "aether/api_protocol/api_protocol.h"
#include "aether/types/packed_size.h"
#include "aether/types/server_id.h"
#include "aether/types/uid.h"

#include "aether/crypto/key.h"
#include "aether/work_cloud_api/ae_message.h"
#include "aether/work_cloud_api/client_timing.h"
#include "aether/work_cloud_api/cloud_configs.h"
#include "aether/work_cloud_api/telemetric.h"
#include "aether/work_cloud_api/server_api_by_uid.h"
#include "aether/work_cloud_api/work_replies.h"

namespace ae {

class AuthorizedApi : public DeclareApi<AuthorizedApi> {
 public:
  AuthorizedApi() = default;

  void Ping(std::uint64_t next_connect_ms_duration, std::uint64_t rx_window_ms);

  // ADSL intpack, shared with methods 72/73; never fixed-width uint64.
  void SetSessionId(PackedSize session_id);

  void SendMessage(AeMessage const& message);
  void SendMessages(std::vector<AeMessage> const& messages);
  void CheckAccessForSendMessage(Uid const& uid);
  void ResolveServer(std::vector<ServerId> const& sids);
  void ResolveClouds(std::vector<Uid> const& uids);

  // Push protocol: response is ClientApiSafe::SendClientTiming (41), keyed by
  // UID.
  void GetClientTiming(Uid const& uid);

  void SendTelemetry(Telemetric const& telemetric);

  void ReportAppliedConfigs(std::vector<AppliedConfig> const& configs);
  void RequestSignedUid(std::vector<Key> const& keys);

  // Sub-API replies arrive through ClientApiSafe::by_uid().
  void Client(Uid const& uid, SubApi<ServerApiByUid> calls);
  struct AccessCheckPair {
    Uid source_uid;
    Uid target_uid;
    AE_REFLECT_MEMBERS(source_uid, target_uid)
  };
  void BackId(std::int16_t id);
  void SendMulticast(std::vector<Uid> const& uids, DataBuffer const& data);
  void SendMessageWithResult(AeMessage const& msg);
  void CreateAccessGroup(Uid const& owner, std::vector<Uid> const& uids);
  void AddToAccessGroup(Uid const& group_id, Uid const& uid);
  void RemoveFromAccessGroup(Uid const& group_id, Uid const& uid);
  void GetAccessGroups(Uid const& uid);
  void GetAccessGroup(Uid const& group_id);
  void GetAllAccessedClients(Uid const& uid);
  void CheckAccessForSendMessage2(Uid const& uid1, Uid const& uid2);
  void RequestAccessGroupsForClients(std::vector<Uid> const& uids);
  void RequestAccessGroupsItems(std::vector<Uid> const& ids);
  void SendAccessGroupForClient(Uid const& uid, std::vector<Uid> const& groups);
  void AddItemsToAccessGroup(Uid const& id, std::vector<Uid> const& groups);
  void RemoveItemsFromAccessGroup(Uid const& id, std::vector<Uid> const& groups);
  void AddAccessGroupsToClient(Uid const& uid, std::vector<Uid> const& groups);
  void RemoveAccessGroupsFromClient(Uid const& uid, std::vector<Uid> const& groups);
  void RequestAllAccessedClients(std::vector<Uid> const& uids);
  void RequestAccessCheck(std::vector<AccessCheckPair> const& requests);
  void GetClientActivity(Uid const& uid, std::int64_t from_time, std::int64_t to_time, std::int32_t limit);
  void SearchClientLogs(Uid const& uid, std::string const& query, std::int32_t limit);
  void GetClientConnections(Uid const& uid, std::int32_t limit);
  void GetClientMessages(Uid const& uid, std::int64_t from_time, std::int64_t to_time, std::int32_t limit);
  void SetNextReadDelay(std::int64_t delay_millis);
  void GetUap(Uid const& uid);
  void RequestWebRtcSession(Uid const& uid);
  void SelfDestruct();
  void GetServers();
  void OpenReceiveWindow(std::int64_t duration_ms);
  void SwitchVersion(std::int32_t version);
  void SetReceiveWindow(std::int64_t starts_in_ms, std::int64_t duration_ms);
  void ProbePacket(std::int32_t test_id, std::int32_t sequence, DataBuffer const& payload);
  void RequestProbeReport(std::int32_t test_id, std::int32_t first_sequence, std::int32_t count);
  void GetAlias();
  void Inbox(Uid const& request, Uid const& receiver, std::string const& action,
             std::string const& scope, Uid const& source, std::int32_t depth);
  void SetRoomInbox(Uid const& request, std::vector<RoomInbox> const& receivers);
  void SetAlias(Uid const& alias);

  void PublishWebRtcSession(WebRtcSession const& session);

  API_LIST(METHOD(74, SetRoomInbox), METHOD(73, Inbox), METHOD(5, Client), METHOD(41, PublishWebRtcSession),
           METHOD(3, BackId),
           METHOD(37, SendMulticast),
           METHOD(39, SendMessageWithResult),
           METHOD(8, CreateAccessGroup),
           METHOD(9, AddToAccessGroup),
           METHOD(10, RemoveFromAccessGroup),
           METHOD(14, GetAccessGroups),
           METHOD(15, GetAccessGroup),
           METHOD(16, GetAllAccessedClients),
           METHOD(17, CheckAccessForSendMessage2),
           METHOD(19, RequestAccessGroupsForClients),
           METHOD(20, RequestAccessGroupsItems),
           METHOD(22, SendAccessGroupForClient),
           METHOD(23, AddItemsToAccessGroup),
           METHOD(24, RemoveItemsFromAccessGroup),
           METHOD(25, AddAccessGroupsToClient),
           METHOD(26, RemoveAccessGroupsFromClient),
           METHOD(27, RequestAllAccessedClients),
           METHOD(28, RequestAccessCheck),
           METHOD(29, GetClientActivity),
           METHOD(30, SearchClientLogs),
           METHOD(31, GetClientConnections),
           METHOD(32, GetClientMessages),
           METHOD(33, SetNextReadDelay),
           METHOD(34, GetUap),
           METHOD(40, RequestWebRtcSession),
           METHOD(42, SelfDestruct),
           METHOD(43, GetServers),
           METHOD(36, OpenReceiveWindow),
           METHOD(44, SwitchVersion),
           METHOD(45, SetReceiveWindow),
           METHOD(46, ProbePacket),
           METHOD(47, RequestProbeReport),
           METHOD(48, GetAlias),
           METHOD(49, SetAlias),
           METHOD(4, Ping), METHOD(6, SendMessage), METHOD(7, SendMessages),
           METHOD(11, CheckAccessForSendMessage), METHOD(12, ResolveServer),
           METHOD(13, ResolveClouds), METHOD(18, SendTelemetry),

           METHOD(35, GetClientTiming), METHOD(38, ReportAppliedConfigs),
           METHOD(50, RequestSignedUid), METHOD(51, SetSessionId))
};
}  // namespace ae

#endif  // AETHER_WORK_CLOUD_API_WORK_SERVER_API_AUTHORIZED_API_H_
