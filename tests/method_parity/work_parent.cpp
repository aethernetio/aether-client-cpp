#include <algorithm>
#include <iostream>
#include <map>
#include <optional>

#include "aether-objects/domain_storage/ram_domain_storage.h"
#include "aether-objects/obj/domain.h"
#include "aether/access_points/filter_endpoints.h"
#include "aether/aether.h"
#include "aether/adapter_registry.h"
#include "aether/client.h"
#include "aether/connection_manager/work_parent_check.h"
#include "aether/crypto/key_gen.h"
#include "aether/env.h"
#include "aether/server.h"
#include "aether/transport/websocket/websocket.h"

namespace {
using namespace ae;
using Works = std::map<ServerId, Endpoint>;
constexpr Uid kParent{{1}};
constexpr Uid kSubject{{2}};
constexpr Uid kOther{{3}};

// The real SDK WSS stream and connection stack use isolated, in-memory I/O.
class TestBackend final : public IWebSocketBackend {
 public:
  explicit TestBackend(unsigned& writes) : writes_{writes} {}
  Update Poll() override { return {State::kOpen, {}}; }
  bool Send(DataBuffer const& data) override {
    ++writes_;
    return !data.empty();
  }
  std::size_t BufferedAmount() const override { return 0; }

 private:
  unsigned& writes_;
};

class TestChannel final : public Channel {
  AE_OBJECT(TestChannel, Channel, 0)
  TestChannel() = default;

 public:
  TestChannel(ObjProp prop, Endpoint endpoint, unsigned* writes)
      : Channel{prop}, endpoint_{std::move(endpoint)}, writes_{writes} {
    transport_properties_.max_packet_size = 1024;
    transport_properties_.rec_packet_size = 512;
    transport_properties_.connection_type = ConnectionType::kConnectionFull;
    transport_properties_.reliability = Reliability::kReliable;
  }
  AE_OBJECT_REFLECT()
  std::optional<Endpoint> endpoint() const override { return endpoint_; }
  TransportBuildSender TransportBuilder() override {
    return ex::just(std::unique_ptr<ByteIStream>{
        std::make_unique<WebSocketTransport>(
            AeContext{*this}, std::make_unique<TestBackend>(*writes_))});
  }

 private:
  Endpoint endpoint_{};
  unsigned* writes_{};
};

struct Fixture {
  AeEnv context;
  RamDomainStorage storage;
  Domain domain{storage, &context};
  Aether::ptr sdk{Aether::ptr::Create(CreateWith{domain})};
  Client::ptr client;
  Works trusted;
  std::map<ServerId, unsigned> writes;
  std::map<ServerId, std::weak_ptr<ClientServerConnection>> verified;
  TimePoint now{Now()};

  Fixture() {
    context.SetAether(sdk);
    sdk->adapter_registry = AdapterRegistry::ptr::Create(CreateWith{domain});
    sdk->client_prefab = Client::ptr::Create(CreateWith{domain}, sdk);
    sdk->client_prefab.Save();
    ClientConfig config{};
    config.uid = kSubject;
    config.parent_uid = kParent;
    config.ephemeral_uid = kOther;
    if (!CryptoSyncKeygen(config.master_key)) return;
    for (ServerId id : {20, 21, 24}) {
      Endpoint endpoint{{NamedAddr{"work" + std::to_string(id) + ".test"}, 9023},
                        Protocol::kWebSocketSecure};
      trusted.emplace(id, endpoint);
      config.cloud.push_back({id, {endpoint}});
    }
    sdk->CreateClient(config, "gateway");
    client = sdk->SelectExistingClient("gateway", kSubject, kParent);
    for (auto const& [id, endpoint] : trusted) {
      sdk->GetServer(id).Load()->channels = {
          TestChannel::ptr::Create(CreateWith{domain}, endpoint, &writes[id])};
    }
  }

  void Tick() {
    for (int i = 0; i < 10; ++i) {
      now += std::chrono::milliseconds{1};
      context.scheduler().Update(now);
    }
  }

  bool Reply(ServerId id, Uid subject, Uid parent) {
    auto conn = client->server_connection_manager().FindInCache(id);
    if (!conn || writes.at(id) != 1) return false;
    verified[id] = conn;
    ProtocolContext protocol{context.scheduler(), context.event_system()};
    DataBuffer data{52};
    data.insert(data.end(), parent.value.begin(), parent.value.end());
    return conn->client_safe_api().by_uid().Parse(subject, protocol, data);
  }
};

bool Check(Works const& trusted, Fixture& fixture, bool expected,
           ServerId bad_id = 0, bool wrong_subject = false) {
  WorkParentCheck check{fixture.context, fixture.client, kSubject, kParent,
                        trusted, std::chrono::milliseconds{50}};
  std::optional<bool> result;
  Subscription sub = check.result_event().Subscribe([&](bool ok) { result = ok; });
  fixture.Tick();
  if (result) {
    return !expected && !*result &&
           std::all_of(fixture.writes.begin(), fixture.writes.end(),
                       [](auto const& item) { return item.second == 0; });
  }
  for (ServerId id : {24, 20, 21}) {
    if (id == bad_id && !wrong_subject) {
      if (!fixture.Reply(id, kSubject, kOther)) return false;
    } else if (!fixture.Reply(id, id == bad_id ? kOther : kSubject, kParent)) {
      return false;
    }
    fixture.Tick();
    if (result) {
      using Stage = WorkParentCheck::Stage;
      auto const& diagnostic = check.diagnostics().at(id);
      auto const stage = expected ? Stage::kConfirmed :
          (wrong_subject ? Stage::kWrongSubject : Stage::kWrongParent);
      return *result == expected && (id == bad_id || id == 21) &&
             !check.timed_out() && diagnostic.stage == stage;
    }
  }
  return false;
}
}  // namespace

int main() {
  auto good = std::make_unique<Fixture>();
#if defined(AE_WSS_ONLY) && AE_WSS_ONLY
  auto endpoint = good->trusted.at(20);
  auto enabled = [](Endpoint const& address) {
    return FilterProtocol<Protocol::kTcp, Protocol::kUdp, Protocol::kWebSocket,
                          Protocol::kWebSocketSecure>(address);
  };
  if (!enabled(endpoint)) return 9;
  for (auto protocol : {Protocol::kTcp, Protocol::kUdp, Protocol::kWebSocket}) {
    endpoint.protocol = protocol;
    if (enabled(endpoint)) return 10;
  }
  std::cout << "PASS WSS-only routing\n";
#endif
  if (!good->client || !Check(good->trusted, *good, true)) return 1;
  auto& cloud = good->client->cloud_connection();
  if (cloud.selected_servers().size() != 3 || good->client->IsAetherOnline()) {
    return 12;
  }
  for (auto* server : cloud.selected_servers()) {
    auto* connection = server->client_connection();
    if (!connection || !connection->stream_info().is_writable ||
        connection != good->verified.at(server->server_id()).lock().get()) {
      return 13;
    }
  }
  std::cout << "PASS verified connections reused, awaiting PingAck\n";
  std::cout << "PASS 24,20,21: three separate GetParent responses\n";
  for (ServerId id : {20, 21, 24}) {
    auto parent = std::make_unique<Fixture>();
    auto subject = std::make_unique<Fixture>();
    if (!Check(parent->trusted, *parent, false, id) ||
        !Check(subject->trusted, *subject, false, id, true)) return 2;
  }
  std::cout << "PASS wrong parent and subject on each WORK\n";
  auto invalid = std::make_unique<Fixture>();
  auto trusted = invalid->trusted;
  trusted.erase(20);
  if (!Check(trusted, *invalid, false)) return 3;
  trusted = invalid->trusted;
  trusted.at(21) = trusted.at(24);
  if (!Check(trusted, *invalid, false)) return 4;
  trusted = invalid->trusted;
  trusted.at(20).port++;
  if (!Check(trusted, *invalid, false)) return 5;
  trusted = invalid->trusted;
  trusted.at(24).protocol = Protocol::kWebSocket;
  if (!Check(trusted, *invalid, false)) return 6;
  std::cout << "PASS incomplete, duplicate, wrong port and insecure maps\n";
  auto timeout = std::make_unique<Fixture>();
  WorkParentCheck check{timeout->context, timeout->client, kSubject, kParent,
                        timeout->trusted, std::chrono::milliseconds{50}};
  std::optional<bool> result;
  Subscription sub = check.result_event().Subscribe([&](bool ok) { result = ok; });
  timeout->Tick();
  if (!timeout->Reply(20, kSubject, kParent) ||
      !timeout->Reply(21, kSubject, kParent)) return 7;
  for (int i = 0; i < 10; ++i) timeout->Tick();
  if (result != false || !check.timed_out()) return 8;
  auto const& diagnostics = check.diagnostics();
  using Stage = WorkParentCheck::Stage;
  if (diagnostics.at(20).stage != Stage::kConfirmed ||
      diagnostics.at(21).stage != Stage::kConfirmed ||
      diagnostics.at(24).stage != Stage::kAwaitingParent ||
      diagnostics.at(24).received_packets != 0 ||
      std::string_view{WorkParentCheck::StageName(diagnostics.at(24).stage)} !=
          "AWAITING_PARENT") return 11;
  std::cout << "PASS missing WORK 24 times out\n";
}
