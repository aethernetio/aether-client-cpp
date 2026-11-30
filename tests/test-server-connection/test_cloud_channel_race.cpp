// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.

#include <cstdint>
#include <list>
#include <memory>
#include <utility>
#include <vector>

#include <unity.h>

#include "aether-objects/domain_storage/ram_domain_storage.h"
#include "aether/adapter_registry.h"
#include "aether/ae_context.h"
#include "aether/channels/channel.h"
#include "aether/server.h"
#include "aether/server_connections/server_connection.h"

namespace ae::test_cloud_channel_race {
class MockTransport;

struct SocketState {
  explicit SocketState(AeContext context)
      : context{context}, connected{context} {}
  AeContext context;
  Event<void()> connected;
  bool delayed{};
  int builds{};
  int closed{};
  MockTransport* socket{};
  std::vector<DataBuffer> writes;
};

class PendingWrite final : public WriteAction {
 public:
  using WriteAction::WriteAction;
  void Complete() { SetStatus(Status::kSuccess); }
};

class MockTransport final : public ByteIStream {
 public:
  explicit MockTransport(SocketState& state)
      : state_{&state}, updates_{state.context}, reads_{state.context} {
    state_->socket = this;
  }
  ~MockTransport() override {
    ++state_->closed;
    state_->socket = nullptr;
  }
  WriteAction& Write(DataBuffer&& data) override {
    state_->writes.push_back(std::move(data));
    return writes.emplace_back(state_->context);
  }
  StreamUpdateEvent const& stream_update_event() override { return updates_; }
  OutDataEvent const& out_data_event() override { return reads_; }
  StreamInfo stream_info() const override { return info_; }
  void Restream() override {
    info_.link_state = LinkState::kLinkError;
    info_.is_writable = false;
    updates_.Emit();
  }
  void Receive(DataBuffer const& data) { reads_.Emit(data); }
  std::list<PendingWrite> writes;

 private:
  SocketState* state_;
  StreamUpdateEvent updates_;
  OutDataEvent reads_;
  StreamInfo info_{512, 1024, true, LinkState::kLinked, true};
};

class RaceChannel final : public Channel {
  AE_OBJECT(RaceChannel, Channel, 0)

 protected:
  RaceChannel() = default;

 public:
  RaceChannel(ObjProp prop, SocketState& state, Protocol protocol)
      : Channel{prop}, state_{&state}, protocol_{protocol} {
    transport_properties_ = {1024, 512, ConnectionType::kConnectionFull,
                             protocol == Protocol::kTcp
                                 ? Reliability::kReliable
                                 : Reliability::kUnreliable};
  }
  AE_OBJECT_REFLECT()
  TransportBuildSender TransportBuilder() override {
    ++state_->builds;
    return ex::create<ex::set_value_t(std::unique_ptr<ByteIStream>),
                      ex::set_error_t(int)>(
        [state = state_, sub = Subscription{}](auto& op) mutable noexcept {
          auto ready = [state, &op]() noexcept {
            ex::set_value(std::move(op.receiver),
                          std::unique_ptr<ByteIStream>{
                              std::make_unique<MockTransport>(*state)});
          };
          if (state->delayed) {
            sub = state->connected.Subscribe(std::move(ready));
          } else {
            ready();
          }
        });
  }
  std::optional<Endpoint> endpoint() const override {
    return Endpoint{IpV4Addr{{127, 0, 0, 1}}, 9000, protocol_};
  }
  Duration ResponseTimeout() const override { return 250ms; }
  Duration TransportBuildTimeout() const override {
    return protocol_ == Protocol::kWebSocket ? Duration{1s} : Duration{5s};
  }

 private:
  SocketState* state_{};
  Protocol protocol_{};
};

class TestProbe final : public ServerUdpProbe {
 public:
  DataBuffer Request(Stage stage) override {
    if (stage == Stage::kReachability) {
      return {10};
    }
    ++challenge;
    return {11, challenge};
  }
  bool Response(Stage stage, DataBuffer const& packet) override {
    if (stage == Stage::kReachability) {
      return packet == DataBuffer{20};
    }
    return packet == DataBuffer{21, challenge};
  }
  DataBuffer Rebind() override { return {12}; }
  std::uint8_t challenge{};
};

struct Fixture {
  AeEnv env;
  AeContext context{env};
  RamDomainStorage storage;
  Domain domain{storage, &env};
  AdapterRegistry::ptr registry{
      AdapterRegistry::ptr::Create(CreateWith{domain})};
  Server::ptr server{Server::ptr::Create(CreateWith{domain}, ServerId{1},
                                         std::vector<Endpoint>{}, registry)};
  SocketState tcp{context};
  SocketState udp{context};
  SocketState websocket{context};
  TestProbe probe;
  std::unique_ptr<ServerConnection> connection;

  void Start(bool add_tcp = true, bool add_udp = true,
             bool add_websocket = false) {
    if (add_websocket) {
      server->channels.push_back(RaceChannel::ptr::Create(
          CreateWith{domain}, websocket, Protocol::kWebSocket));
    }
    if (add_tcp) {
      server->channels.push_back(
          RaceChannel::ptr::Create(CreateWith{domain}, tcp, Protocol::kTcp));
    }
    if (add_udp) {
      server->channels.push_back(
          RaceChannel::ptr::Create(CreateWith{domain}, udp, Protocol::kUdp));
    }
    connection =
        std::make_unique<ServerConnection>(context, server.Load(), &probe);
  }
  void Pump() { env.scheduler().Update(); }
  void ConfirmUdp() {
    udp.socket->Receive({20});
    udp.socket->Receive({21, probe.challenge});
  }
  bool On(Protocol protocol) const {
    auto channel = connection->current_channel();
    return channel && channel->endpoint()->protocol == protocol;
  }
};

void test_TcpStartsImmediatelyAndDrainsAcceptedWriteOnUdpUpgrade() {
  Fixture f;
  f.Start();
  TEST_ASSERT_EQUAL(1, f.udp.builds);
  TEST_ASSERT_EQUAL(1, f.tcp.builds);
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  unsigned changes = 0;
  Subscription change =
      f.connection->channel_changed_event().Subscribe([&]() { ++changes; });
  int sent = 0;
  auto& write = f.connection->Write({99});
  Subscription result = write.status_event().Subscribe([&](auto status) {
    if (status == WriteAction::Status::kSuccess) {
      ++sent;
    }
  });
  TEST_ASSERT_TRUE(f.tcp.writes == std::vector<DataBuffer>{{99}});
  f.udp.socket->Receive({21, 0});  // No path evidence.
  f.udp.socket->Receive({20});     // Reachability alone is insufficient.
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  f.tcp.socket->Receive({21, f.probe.challenge});  // Wrong physical socket.
  f.udp.socket->Receive({21, 0});                  // Wrong challenge.
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  f.udp.socket->Receive({21, f.probe.challenge});
  TEST_ASSERT_TRUE(f.On(Protocol::kUdp));
  f.connection->Write({100});
  TEST_ASSERT_TRUE(f.udp.writes.back() == DataBuffer{100});
  f.Pump();
  TEST_ASSERT_EQUAL(0, f.tcp.closed);
  TEST_ASSERT_EQUAL_UINT(1, changes);
  f.tcp.socket->writes.front().Complete();
  f.Pump();
  TEST_ASSERT_EQUAL(1, sent);
  TEST_ASSERT_EQUAL(1, f.tcp.closed);
  TEST_ASSERT_EQUAL_UINT(1, f.tcp.writes.size());
}

void test_UdpWinsBeforeTcpConnectAndFallbackReopensTcp() {
  Fixture f;
  f.tcp.delayed = true;
  f.Start();
  TEST_ASSERT_FALSE(f.connection->stream_info().is_writable);
  f.ConfirmUdp();
  TEST_ASSERT_TRUE(f.On(Protocol::kUdp));
  f.Pump();
  f.tcp.connected.Emit();  // Late completion cannot replace a proven UDP link.
  f.Pump();
  TEST_ASSERT_TRUE(f.On(Protocol::kUdp));
  TEST_ASSERT_EQUAL(1, f.tcp.closed);
  f.tcp.delayed = false;
  f.udp.socket->Restream();
  f.Pump();
  TEST_ASSERT_EQUAL(1, f.udp.closed);
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  TEST_ASSERT_EQUAL(2, f.tcp.builds);
}

void test_BlackholedUdpRetriesWithoutInterruptingHealthyTcp() {
  Fixture f;
  f.Start();
  auto* tcp = f.tcp.socket;
  f.env.scheduler().Update(Now() + 1s);  // No UDP response.
  f.Pump();
  f.Pump();
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  TEST_ASSERT_EQUAL(1, f.udp.closed);
  TEST_ASSERT_EQUAL(1, f.udp.builds);
  f.env.scheduler().Update(Now() + 6s);
  TEST_ASSERT_EQUAL(2, f.udp.builds);
  TEST_ASSERT_EQUAL_PTR(tcp, f.tcp.socket);
  f.ConfirmUdp();
  f.Pump();
  TEST_ASSERT_TRUE(f.On(Protocol::kUdp));
  TEST_ASSERT_EQUAL(1, f.tcp.closed);
}

void test_ExplicitSingleProtocolKeepsItsOnlyTransport() {
  Fixture only_tcp;
  only_tcp.Start(true, false);
  TEST_ASSERT_TRUE(only_tcp.On(Protocol::kTcp));
  TEST_ASSERT_EQUAL(0, only_tcp.udp.builds);
  Fixture only_udp;
  only_udp.Start(false, true);
  TEST_ASSERT_TRUE(only_udp.On(Protocol::kUdp));
  TEST_ASSERT_EQUAL(0, only_udp.tcp.builds);
  TEST_ASSERT_TRUE(only_udp.udp.writes.empty());
}

void test_RaceStartsRealTcpAlongsideUdpBeforeOtherCarriers() {
  Fixture f;
  f.Start(true, true, true);
  TEST_ASSERT_TRUE(f.On(Protocol::kTcp));
  TEST_ASSERT_EQUAL(1, f.udp.builds);
  TEST_ASSERT_EQUAL(1, f.tcp.builds);
  TEST_ASSERT_EQUAL(0, f.websocket.builds);
  f.tcp.socket->Restream();
  f.Pump();
  TEST_ASSERT_TRUE(f.On(Protocol::kWebSocket));
  TEST_ASSERT_EQUAL(1, f.websocket.builds);
  TEST_ASSERT_EQUAL(1, f.udp.builds);
}
}  // namespace ae::test_cloud_channel_race

int test_cloud_channel_race() {
  using namespace ae::test_cloud_channel_race;  // NOLINT: Unity test dispatch.
  UNITY_BEGIN();
  RUN_TEST(test_TcpStartsImmediatelyAndDrainsAcceptedWriteOnUdpUpgrade);
  RUN_TEST(test_UdpWinsBeforeTcpConnectAndFallbackReopensTcp);
  RUN_TEST(test_BlackholedUdpRetriesWithoutInterruptingHealthyTcp);
  RUN_TEST(test_ExplicitSingleProtocolKeepsItsOnlyTransport);
  RUN_TEST(test_RaceStartsRealTcpAlongsideUdpBeforeOtherCarriers);
  return UNITY_END();
}
