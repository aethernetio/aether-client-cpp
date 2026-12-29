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

#ifndef AETHER_WORK_CLOUD_API_WORK_REPLIES_H_
#define AETHER_WORK_CLOUD_API_WORK_REPLIES_H_

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "aether/types/data_buffer.h"
#include "aether/types/uid.h"
#include "aether/work_cloud_api/server_descriptor.h"

namespace ae {

enum class ClientActivityType : std::uint8_t {
  kConnect,
  kDisconnect,
  kMessageSend,
  kMessageReceive,
  kCommandExec,
  kApiCall
};
enum class ServerType : std::uint8_t { kRegistration, kWork };

struct ClientActivity {
  AE_REFLECT_MEMBERS(timestamp, type, client_uid, details, server_id)
  std::int64_t timestamp;
  ClientActivityType type;
  Uid client_uid;
  std::string details;
  std::optional<std::int16_t> server_id;
};

struct KeyValuePair {
  AE_REFLECT_MEMBERS(key, value)
  std::string key;
  std::string value;
};

struct ClientLogEntry {
  AE_REFLECT_MEMBERS(timestamp, level, message, context)
  std::int64_t timestamp;
  std::string level;
  std::string message;
  std::vector<KeyValuePair> context;
};

struct ClientConnectionInfo {
  AE_REFLECT_MEMBERS(connected_at, disconnected_at, server_id, context,
                     protocol)
  std::int64_t connected_at;
  std::optional<std::int64_t> disconnected_at;
  std::int16_t server_id;
  std::vector<KeyValuePair> context;
  std::string protocol;
};

struct MessageInfo {
  AE_REFLECT_MEMBERS(timestamp, from_uid, to_uid, size, message_id)
  std::int64_t timestamp;
  Uid from_uid;
  Uid to_uid;
  std::int32_t size;
  Uid message_id;
};

struct Uap {
  AE_REFLECT_MEMBERS(delta_ms, last_read_timestamp)
  std::int64_t delta_ms;
  std::int64_t last_read_timestamp;
};

struct IceCandidate {
  AE_REFLECT_MEMBERS(data)
  DataBuffer data;
};

struct WebRtcSession {
  AE_REFLECT_MEMBERS(sdp, candidates)
  DataBuffer sdp;
  std::vector<IceCandidate> candidates;
};

struct ProbeSample {
  AE_REFLECT_MEMBERS(sequence, received_at_ms)
  std::int32_t sequence;
  std::int64_t received_at_ms;
};

struct ProbeReport {
  AE_REFLECT_MEMBERS(test_id, first_sequence, count, samples)
  std::int32_t test_id;
  std::int32_t first_sequence;
  std::int32_t count;
  std::vector<ProbeSample> samples;
};

struct ServerDescriptorWithGeo {
  AE_REFLECT_MEMBERS(id, time, ip_address, latitude, longitude, type,
                     signing_keys)
  std::int16_t id;
  std::int32_t time;
  std::vector<IpAddressAndPort> ip_address;
  double latitude;
  double longitude;
  ServerType type;
  std::vector<SignedKey> signing_keys;
};

struct WorkAccessGroup {
  AE_REFLECT_MEMBERS(id, time, owner, data)
  Uid id;
  std::int32_t time;
  Uid owner;
  std::vector<Uid> data;
};

struct AccessCheckResult {
  AE_REFLECT_MEMBERS(source_uid, target_uid, has_access);
  Uid source_uid;
  Uid target_uid;
  bool has_access;
};

struct RoomInbox {
  Uid receiver;
  std::vector<Uid> senders;
  AE_REFLECT_MEMBERS(receiver, senders)
};

struct InboxRule {
  std::string scope;
  Uid source;
  bool allowed{};
  AE_REFLECT_MEMBERS(scope, source, allowed)
};

namespace work_reply {
struct RoomInboxResult {
  Uid request;
  std::string error;
};
struct Inbox {
  Uid request;
  Uid receiver;
  std::string error;
  Uid parent;
  std::int32_t depth;
  std::vector<InboxRule> rules;
};
struct ProbeReport {
  ae::ProbeReport report;
};
struct SendAddToAccessGroupResult {
  Uid group_id;
  Uid uid;
  bool ok;
};
struct SendRemoveFromAccessGroupResult {
  Uid group_id;
  Uid uid;
  bool ok;
};
struct SendAccessGroupsOfClient {
  Uid uid;
  std::vector<Uid> group_ids;
};
struct SendAccessGroup {
  WorkAccessGroup group;
};
struct SendClientActivity {
  Uid uid;
  std::vector<ClientActivity> activities;
};
struct SendClientLogs {
  Uid uid;
  std::vector<ClientLogEntry> logs;
};
struct SendClientConnections {
  Uid uid;
  std::vector<ClientConnectionInfo> connections;
};
struct SendClientMessages {
  Uid uid;
  std::vector<MessageInfo> messages;
};
struct SendUap {
  Uid uid;
  Uap uap;
};
struct SendWebRtcSession {
  Uid uid;
  WebRtcSession session;
};
struct SendServers {
  std::vector<ServerDescriptorWithGeo> servers;
};
struct SendSelfDestructAck {};
struct SendOpenReceiveWindowAck {};
struct SendAlias {
  Uid alias;
};
struct SendSetAliasAck {};
struct SendAccessedClients {
  Uid uid;
  std::vector<Uid> clients;
};
struct SendAccessCheckResult2 {
  Uid uid1;
  Uid uid2;
  bool ok;
};
struct SendAccessCheckAck {
  Uid uid;
};
struct SendNewAccessGroupId {
  Uid owner;
  Uid group_id;
};
struct ChangeParent {
  Uid uid;
};
struct ChangeAlias {
  Uid alias;
};
struct NewChildren {
  std::vector<Uid> uids;
};
struct SendAccessGroups {
  std::vector<WorkAccessGroup> groups;
};
struct SendAccessGroupForClient {
  Uid uid;
  std::vector<Uid> groups;
};
struct AddItemsToAccessGroup {
  Uid id;
  std::vector<Uid> groups;
};
struct RemoveItemsFromAccessGroup {
  Uid id;
  std::vector<Uid> groups;
};
struct AddAccessGroupsToClient {
  Uid uid;
  std::vector<Uid> groups;
};
struct RemoveAccessGroupsFromClient {
  Uid uid;
  std::vector<Uid> groups;
};
struct SendAllAccessedClients {
  Uid uid;
  std::vector<Uid> clients;
};
struct SendAccessCheckResults {
  std::vector<AccessCheckResult> results;
};
}  // namespace work_reply

using WorkReply = std::variant<
    work_reply::RoomInboxResult,
    work_reply::Inbox,
    work_reply::ChangeParent, work_reply::ChangeAlias, work_reply::NewChildren,
    work_reply::SendAccessGroups, work_reply::SendAccessGroupForClient,
    work_reply::AddItemsToAccessGroup, work_reply::RemoveItemsFromAccessGroup,
    work_reply::AddAccessGroupsToClient,
    work_reply::RemoveAccessGroupsFromClient,
    work_reply::SendAllAccessedClients, work_reply::SendAccessCheckResults,
    work_reply::ProbeReport, work_reply::SendAddToAccessGroupResult,
    work_reply::SendRemoveFromAccessGroupResult,
    work_reply::SendAccessGroupsOfClient, work_reply::SendAccessGroup,
    work_reply::SendClientActivity, work_reply::SendClientLogs,
    work_reply::SendClientConnections, work_reply::SendClientMessages,
    work_reply::SendUap, work_reply::SendWebRtcSession, work_reply::SendServers,
    work_reply::SendSelfDestructAck, work_reply::SendOpenReceiveWindowAck,
    work_reply::SendAlias, work_reply::SendSetAliasAck,
    work_reply::SendAccessedClients, work_reply::SendAccessCheckResult2,
    work_reply::SendAccessCheckAck, work_reply::SendNewAccessGroupId>;

}  // namespace ae

#endif  // AETHER_WORK_CLOUD_API_WORK_REPLIES_H_
