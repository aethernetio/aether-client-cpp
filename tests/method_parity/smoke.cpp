#include <chrono>
#include <iostream>
#include <utility>
#ifdef __EMSCRIPTEN__
#  include <emscripten.h>
#  include "aether/ae_context.h"
#  include "aether/clock.h"
#  include "aether/transport/websocket/websocket.h"
#endif

#include "aether/api_protocol/api_protocol.h"
#include "aether/work_cloud_api/client_api/client_api_safe.h"
#include "aether/work_cloud_api/work_server_api/authorized_api.h"

namespace {
using namespace ae;  // NOLINT: standalone protocol fixture.

constexpr auto kTarget =
    Uid::FromString("12345678-1234-5678-9abc-0123456789ab");
constexpr auto kBeneficiary =
    Uid::FromString("12345678-1234-5678-9abc-0123456789ac");
constexpr std::int64_t kCredits = 0x0000000201020304LL;

#ifdef __EMSCRIPTEN__
struct TestEnvironment final : Env {
  void* find_component(EnvId id) noexcept override {
    if (id == EnvTypeId<TaskScheduler>::value) {
      return &scheduler;
    }
    if (id == EnvTypeId<EventSystem>::value) {
      return &events;
    }
    return nullptr;
  }
  TaskScheduler scheduler;
  EventSystem events;
};
#endif

bool Run() {
#ifdef __EMSCRIPTEN__
  TestEnvironment env;
  auto& scheduler = env.scheduler;
  auto& events = env.events;
#else
  TaskScheduler scheduler;
  EventSystem events;
#endif
  ProtocolContext protocol{scheduler, events};
  AuthorizedApi authorized;
  ApiContext call{authorized, protocol};
  call->Client(kTarget, [](ApiContext<ServerApiByUid>& by_uid) {
    by_uid->GetBalance();
    by_uid->GetBeneficiary();
  });
  auto request = std::move(call).Pack();
  DataBuffer expected{5};
  expected.insert(expected.end(), kTarget.value.begin(), kTarget.value.end());
  expected.insert(expected.end(), {2, 3, 8});
  if (request != expected) {
    return false;
  }

  ClientApiSafe client{events};
  int replies = 0;
  bool valid = true;
  Subscription observer = client.by_uid().reply_event().Subscribe(
      [&](Uid uid, ServerApiByUidClient::Reply const& reply) {
        valid &= uid == kTarget;
        if (auto const* balance =
                std::get_if<ServerApiByUidClient::Balance>(&reply)) {
          valid &= replies == 0 && balance->balance == kCredits;
        } else if (auto const* beneficiary =
                       std::get_if<ServerApiByUidClient::Beneficiary>(&reply)) {
          valid &= replies == 1 && beneficiary->uid == kBeneficiary;
        } else {
          valid = false;
        }
        ++replies;
      });
  auto parse = [&](DataBuffer const& data) {
    auto parser = ApiParser{protocol, data};
    valid &= parser.Parse(client);
  };
#ifdef __EMSCRIPTEN__
  WebSocketTransport transport{
      env, Endpoint{{NamedAddr{"127.0.0.1"}, 18764}, Protocol::kWebSocket}};
  Subscription incoming = transport.out_data_event().Subscribe(parse);
  bool sent = false;
  auto deadline = Now() + std::chrono::seconds{10};
  while (Now() < deadline && valid && replies < 2) {
    scheduler.Update();
    if (!sent && transport.stream_info().is_writable) {
      transport.Write(std::move(request));
      sent = true;
    }
    emscripten_sleep(5);
  }
#else
  DataBuffer response{22};
  response.insert(response.end(), kTarget.value.begin(), kTarget.value.end());
  response.insert(response.end(), {26, 48, 4, 3, 2, 1, 2, 0, 0, 0, 53});
  response.insert(response.end(), kBeneficiary.value.begin(),
                  kBeneficiary.value.end());
  parse(response);
  response.pop_back();
  auto truncated = ApiParser{protocol, response};
  valid &= !truncated.Parse(client);
#endif
  bool access_observed = false;
  Subscription access =
      client.work_reply_event().Subscribe([&](WorkReply const& reply) {
        auto const* groups =
            std::get_if<work_reply::SendAccessGroupForClient>(&reply);
        if (!groups) return;
        access_observed = groups->uid == kTarget &&
                          groups->groups == std::vector<Uid>{kBeneficiary};
      });
  DataBuffer access_packet{13};
  access_packet.insert(access_packet.end(), kTarget.value.begin(),
                       kTarget.value.end());
  access_packet.push_back(1);
  access_packet.insert(access_packet.end(), kBeneficiary.value.begin(),
                       kBeneficiary.value.end());
  parse(access_packet);
  ApiContext inbox_call{authorized, protocol};
  inbox_call->Inbox(kTarget, kBeneficiary, "allow", "uid", kTarget, -1);
  DataBuffer inbox_request{73};
  auto add_uid = [](DataBuffer& data, Uid const& uid) {
    data.insert(data.end(), uid.value.begin(), uid.value.end());
  };
  add_uid(inbox_request, kTarget);
  add_uid(inbox_request, kBeneficiary);
  inbox_request.insert(inbox_request.end(), {5, 'a', 'l', 'l', 'o', 'w', 3, 'u', 'i', 'd'});
  add_uid(inbox_request, kTarget);
  inbox_request.insert(inbox_request.end(), {255, 255, 255, 255});
  valid &= std::move(inbox_call).Pack() == inbox_request;
  bool inbox_observed = false;
  Subscription inbox = client.work_reply_event().Subscribe([&](WorkReply const& reply) {
    auto const* result = std::get_if<work_reply::Inbox>(&reply);
    if (!result) return;
    inbox_observed = result->request == kTarget && result->receiver == kBeneficiary &&
                     result->error.empty() && result->parent == kTarget && result->depth == 1 &&
                     result->rules.size() == 1 && result->rules.front().scope == "uid" &&
                     result->rules.front().source == kTarget && result->rules.front().allowed;
  });
  DataBuffer inbox_response{85};
  add_uid(inbox_response, kTarget);
  add_uid(inbox_response, kBeneficiary);
  inbox_response.push_back(0);
  add_uid(inbox_response, kTarget);
  inbox_response.insert(inbox_response.end(), {1, 0, 0, 0, 1, 3, 'u', 'i', 'd'});
  add_uid(inbox_response, kTarget);
  inbox_response.push_back(1);
  parse(inbox_response);
  ApiContext room_call{authorized, protocol};
  room_call->SetRoomInbox(kTarget, {{kTarget, {kBeneficiary}}, {kBeneficiary, {kTarget}}});
  DataBuffer room_request{74};
  add_uid(room_request, kTarget);
  room_request.push_back(2);
  add_uid(room_request, kTarget);
  room_request.push_back(1);
  add_uid(room_request, kBeneficiary);
  add_uid(room_request, kBeneficiary);
  room_request.push_back(1);
  add_uid(room_request, kTarget);
  valid &= std::move(room_call).Pack() == room_request;
  bool room_observed = false;
  Subscription room = client.work_reply_event().Subscribe([&](WorkReply const& reply) {
    auto const* result = std::get_if<work_reply::RoomInboxResult>(&reply);
    room_observed = result && result->request == kTarget && result->error.empty();
  });
  DataBuffer room_response{86};
  add_uid(room_response, kTarget);
  room_response.push_back(0);
  parse(room_response);
  return valid && replies == 2 && access_observed && inbox_observed && room_observed;
}
}  // namespace

int main() {
  auto const success = Run();
  std::cout << (success ? "PASS" : "FAIL") << " synthetic per-UID API\n";
  return success ? 0 : 1;
}
