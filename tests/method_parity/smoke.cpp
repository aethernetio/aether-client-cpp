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
        access_observed = groups && groups->uid == kTarget &&
                          groups->groups == std::vector<Uid>{kBeneficiary};
      });
  DataBuffer access_packet{13};
  access_packet.insert(access_packet.end(), kTarget.value.begin(),
                       kTarget.value.end());
  access_packet.push_back(1);
  access_packet.insert(access_packet.end(), kBeneficiary.value.begin(),
                       kBeneficiary.value.end());
  parse(access_packet);
  return valid && replies == 2 && access_observed;
}
}  // namespace

int main() {
  auto const success = Run();
  std::cout << (success ? "PASS" : "FAIL") << " synthetic per-UID API\n";
  return success ? 0 : 1;
}
