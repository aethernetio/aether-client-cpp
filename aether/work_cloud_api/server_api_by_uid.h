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

#ifndef AETHER_WORK_CLOUD_API_SERVER_API_BY_UID_H_
#define AETHER_WORK_CLOUD_API_SERVER_API_BY_UID_H_

#include <cstdint>
#include <variant>
#include <vector>

#include "aether/api_protocol/api_protocol.h"
#include "aether/events/events.h"
#include "aether/types/server_id.h"
#include "aether/types/uid.h"
#include "aether/work_cloud_api/cloud_configs.h"

namespace ae {

class ServerApiByUid : public DeclareApi<ServerApiByUid> {
 public:
  void GetBalance();
  void SetParent(Uid const& uid);
  void Block();
  void GetPosition();
  void GetParent();
  void GetBeneficiary();
  void SetBeneficiary(Uid const& uid);
  void GetBlockTime();
  void Unblock();
  void CreateTime();
  void OnlineTime();
  void AddAccessGroup(Uid const& group_id);
  void RemoveAccessGroup(Uid const& group_id);
  void SetMsgQueueLimit(std::int32_t limit);
  void SetMsgTimeLimit(std::int32_t seconds);
  void AddServersToCloud(std::vector<ServerId> const& sids);
  void RemoveServersFromCloud(std::vector<ServerId> const& sids);

  API_LIST(METHOD(3, GetBalance), METHOD(4, SetParent), METHOD(5, Block),
           METHOD(6, GetPosition), METHOD(7, GetParent),
           METHOD(8, GetBeneficiary), METHOD(9, SetBeneficiary),
           METHOD(10, GetBlockTime), METHOD(11, Unblock),
           METHOD(12, CreateTime), METHOD(13, OnlineTime),
           METHOD(14, AddAccessGroup), METHOD(15, RemoveAccessGroup),
           METHOD(16, SetMsgQueueLimit), METHOD(17, SetMsgTimeLimit),
           METHOD(18, AddServersToCloud), METHOD(19, RemoveServersFromCloud))
};

class ServerApiByUidClient : public DeclareApi<ServerApiByUidClient> {
 public:
  // Dates are milliseconds since the Unix epoch.
  struct Balance {
    std::int64_t balance;
  };
  struct SetParentAck {};
  struct BlockAck {};
  struct CloudPosition {
    CloudConfig config;
  };
  struct Parent {
    Uid uid;
  };
  struct Beneficiary {
    Uid uid;
  };
  struct SetBeneficiaryAck {};
  struct BlockTime {
    std::int64_t time;
  };
  struct UnblockAck {};
  struct CreateTime {
    std::int64_t time;
  };
  struct OnlineTime {
    std::int64_t time;
  };
  struct AddAccessGroupResult {
    Uid group_id;
    bool ok;
  };
  struct RemoveAccessGroupResult {
    Uid group_id;
    bool ok;
  };
  struct SetMsgQueueLimitAck {};
  struct SetMsgTimeLimitAck {};
  struct AddServersToCloudAck {};
  struct RemoveServersFromCloudAck {};

  using Reply = std::variant<
      Balance, SetParentAck, BlockAck, CloudPosition, Parent, Beneficiary,
      SetBeneficiaryAck, BlockTime, UnblockAck, CreateTime, OnlineTime,
      AddAccessGroupResult, RemoveAccessGroupResult, SetMsgQueueLimitAck,
      SetMsgTimeLimitAck, AddServersToCloudAck, RemoveServersFromCloudAck>;

  explicit ServerApiByUidClient(EventSystem& events) : reply_event_{events} {}

  auto const& reply_event() const { return reply_event_; }

  bool Parse(Uid const& uid, ProtocolContext& context, DataBuffer const& data);

  void SendBalance(std::int64_t balance);
  void SendSetParentAck();
  void SendBlockAck();
  void SendCloudPosition(CloudConfig const& config);
  void SendParent(Uid const& uid);
  void SendBeneficiary(Uid const& uid);
  void SendSetBeneficiaryAck();
  void SendBlockTime(std::int64_t time);
  void SendUnblockAck();
  void SendCreateTime(std::int64_t time);
  void SendOnlineTime(std::int64_t time);
  void SendAddAccessGroupResult(Uid const& group_id, bool ok);
  void SendRemoveAccessGroupResult(Uid const& group_id, bool ok);
  void SendSetMsgQueueLimitAck();
  void SendSetMsgTimeLimitAck();
  void SendAddServersToCloudAck();
  void SendRemoveServersFromCloudAck();

  API_LIST(METHOD(48, SendBalance), METHOD(49, SendSetParentAck),
           METHOD(50, SendBlockAck), METHOD(51, SendCloudPosition),
           METHOD(52, SendParent), METHOD(53, SendBeneficiary),
           METHOD(54, SendSetBeneficiaryAck), METHOD(55, SendBlockTime),
           METHOD(56, SendUnblockAck), METHOD(57, SendCreateTime),
           METHOD(58, SendOnlineTime), METHOD(59, SendAddAccessGroupResult),
           METHOD(60, SendRemoveAccessGroupResult),
           METHOD(61, SendSetMsgQueueLimitAck),
           METHOD(62, SendSetMsgTimeLimitAck),
           METHOD(63, SendAddServersToCloudAck),
           METHOD(64, SendRemoveServersFromCloudAck))

 private:
  Uid target_uid_{};
  Event<void(Uid, Reply const&)> reply_event_;
};

}  // namespace ae

#endif  // AETHER_WORK_CLOUD_API_SERVER_API_BY_UID_H_
