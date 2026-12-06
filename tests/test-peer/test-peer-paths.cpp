// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/config.h"
#if AE_SUPPORT_P2P
#  include <algorithm>
#  include <chrono>
#  include <set>
#  include <stdexcept>
#  include <thread>
#  include "aether/aether.h"
#  include "aether/peer/peer_native_socket.h"
#  include "aether/peer/peer_path_matrix.h"
#  include "aether/peer/peer_tcp.h"
#  include "aether/peer/peer_transport.h"
#  include "aether/vector_buffer.h"
#  include "tests/test-peer/peer_fixture.h"
#endif
#include <unity.h>

#if AE_SUPPORT_P2P
namespace ae::test_peer_paths {
Address Loopback() { return Address{IpV4Addr{{127, 0, 0, 1}}}; }
void test_EveryCompatibleAdapterPairGetsATurn() {
  auto local_a = Address{IpV4Addr{{192, 168, 1, 10}}};
  auto local_b = Address{IpV4Addr{{10, 7, 1, 2}}};
  TEST_ASSERT_TRUE(PeerAddressesCompatible(local_a, local_b));
  TEST_ASSERT_TRUE(PeerAddressesCompatible(Loopback(), Loopback()));
  TEST_ASSERT_FALSE(PeerAddressesCompatible(local_a, Loopback()));
  TEST_ASSERT_FALSE(PeerAddressesCompatible(Loopback(), local_b));
  TEST_ASSERT_FALSE(PeerAddressesCompatible(local_a, Address{IpV6Addr{}}));
  TEST_ASSERT_FALSE(
      PeerAddressesCompatible(local_a, Address{IpV4Addr{{239, 1, 1, 9}}}));
  std::vector<PeerInterface> aliases{
      {local_a, 14}, {local_a, 7}, {local_a, 14}, {local_b, 8}};
  peer_udp_internal::NormalizeInterfaces(aliases);
  TEST_ASSERT_EQUAL_UINT(3, aliases.size());
  TEST_ASSERT_TRUE(peer_udp_internal::AddressOverlaps(aliases, local_a));
  TEST_ASSERT_FALSE(peer_udp_internal::AddressOverlaps(aliases, local_b));
  std::set<std::pair<std::uint32_t, std::size_t>> bound_pairs;
  std::size_t start{};
  peer_path_matrix_internal::VisitBatch(
      aliases.size(), 2, start, 6, [&](std::size_t from, std::size_t remote) {
        if (aliases[from].address == local_a) {
          bound_pairs.emplace(aliases[from].index, remote);
        }
        return true;
      });
  TEST_ASSERT_TRUE(
      (bound_pairs == std::set<std::pair<std::uint32_t, std::size_t>>{
                          {7, 0}, {7, 1}, {14, 0}, {14, 1}}));
  std::set<std::pair<std::size_t, std::size_t>> seen;
  std::size_t cursor{}, accepted{};
  auto collect = [&](std::size_t first, std::size_t second) {
    if (first == 2 && second == 0) {
      return false;
    }
    seen.emplace(first, second);
    ++accepted;
    return true;
  };
  peer_path_matrix_internal::VisitBatch(4, 6, cursor, 10, collect);
  TEST_ASSERT_EQUAL_UINT(10, seen.size());
  auto const first_offer = seen;
  peer_path_matrix_internal::VisitBatch(4, 6, cursor, 10, collect);
  TEST_ASSERT_EQUAL_UINT(20, seen.size());
  peer_path_matrix_internal::VisitBatch(4, 6, cursor, 10, collect);
  TEST_ASSERT_EQUAL_UINT(23, seen.size());
  TEST_ASSERT_EQUAL_UINT(30, accepted);
  TEST_ASSERT_FALSE(first_offer.contains({3, 2}));
  TEST_ASSERT_TRUE(seen.contains({3, 2}));
}
#  if AE_SUPPORT_TCP
void test_TcpAuthenticatesTheDiscoveryScope() {
  test_peer::Authority ca;
  auto a = ca.Issue();
  auto b = ca.Issue();
  PeerHeader header;
  header.app = RandomPeerToken();
  header.token = RandomPeerToken();
  PeerHandshake caller{a,    ca.root.public_key, header,
                       true, b.certificate.uid,  Uid{}};
  PeerHandshake listener{b,  ca.root.public_key, header, false,
                         {}, RandomPeerToken()};
  auto reply = listener.Receive(caller.Start());
  TEST_ASSERT_TRUE(reply.has_value());
  auto finish = caller.Receive(*reply);
  TEST_ASSERT_TRUE(finish.has_value());
  TEST_ASSERT_FALSE(listener.Receive(*finish).has_value());
  TEST_ASSERT_TRUE(listener.failed());
}
void test_TcpPreservesFramingAndRejectsOversizeBeforeAllocation() {
  namespace net = peer_native_socket_internal;
  auto listener = PeerTcp::Listen({Loopback(), 0});
  TEST_ASSERT_TRUE(listener != nullptr);
  struct NativeSocket {
    ~NativeSocket() { net::Close(handle); }
    net::Socket handle{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
  } raw;
  TEST_ASSERT_TRUE(raw.handle != net::kInvalid);
  auto dest = net::ToNative(listener->local());
  TEST_ASSERT_TRUE(connect(raw.handle, reinterpret_cast<sockaddr*>(&dest),
                           sizeof dest) == 0);
  auto rx = listener->Accept();
  TEST_ASSERT_TRUE(rx != nullptr);
  DataBuffer body(750, 0x41);
  DataBuffer frame;
  VectorBuffer<PacketSize> prefix{frame};
  prefix.Write(seri::SizeWriteTag{body.size()});
  auto header_bytes = frame.size();
  frame.insert(frame.end(), body.begin(), body.end());
  auto write = [&](std::size_t pos, std::size_t count) {
    return send(raw.handle, reinterpret_cast<char const*>(frame.data() + pos),
                static_cast<net::SocketSize>(count), 0) ==
           static_cast<decltype(send(raw.handle, nullptr, 0, 0))>(count);
  };
  TEST_ASSERT_TRUE(header_bytes > 1);
  TEST_ASSERT_TRUE(write(0, 1));
  TEST_ASSERT_FALSE(rx->Receive().has_value());
  TEST_ASSERT_TRUE(write(1, header_bytes));
  TEST_ASSERT_FALSE(rx->Receive().has_value());
  auto remaining = frame.size() - header_bytes - 1;
  TEST_ASSERT_TRUE(write(header_bytes + 1, remaining));
  TEST_ASSERT_TRUE(write(0, frame.size()));
  std::vector<DataBuffer> received;
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (received.size() < 2 && std::chrono::steady_clock::now() < until) {
    if (auto next = rx->Receive()) {
      received.push_back(std::move(*next));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  TEST_ASSERT_EQUAL_UINT(2, received.size());
  TEST_ASSERT_TRUE(received[0] == body && received[1] == body);
  frame.clear();
  prefix.Write(seri::SizeWriteTag{kPeerWireBudget + 1});
  TEST_ASSERT_TRUE(write(0, frame.size()));
  while (!rx->failed() && std::chrono::steady_clock::now() < until) {
    rx->Receive();
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  TEST_ASSERT_TRUE(rx->failed());
}
#  endif
#  if AE_SUPPORT_TCP && AE_SUPPORT_DIRECT_IP && AE_SUPPORT_HOLE_PUNCH && \
      AE_ENABLE_PING
PunchSocket StandardLoopback(PeerTransport const& transport) {
  for (auto const& socket : transport.punch_sockets()) {
    if (socket.lane == PunchLane::kStandard &&
        socket.local.address == Loopback()) {
      return socket;
    }
  }
  throw std::runtime_error("Loopback unavailable");
}

// The explicit endpoint accepts TCP only. The separately registered UDP path
// has an independent gate so a successful TCP dial cannot prove UDP health.
class TcpProxy {
 public:
  explicit TcpProxy(AddressPort receiver) : receiver_{receiver} {}
  AddressPort endpoint() const { return listener_->local(); }
  void Pump() {
    while (auto left = listener_->Accept()) {
      auto right = PeerTcp::Dial(Loopback(), receiver_);
      if (right) {
        links_.push_back({std::move(left), std::move(right)});
      }
    }
    std::erase_if(links_, [](auto& link) {
      for (unsigned d = 0; d < 2; ++d) {
        auto& from = link[d];
        auto& to = link[1 - d];
        to->Progress();
        while (!to->pending_write()) {
          auto frame = from->Receive();
          if (!frame) {
            break;
          }
          if (to->TrySend(*frame) != PeerSendResult::kSent) {
            return true;
          }
        }
        if (from->retiring()) {
          to->Retire();
        }
      }
      return link[0]->failed() && link[1]->failed();
    });
  }

 private:
  AddressPort receiver_;
  std::unique_ptr<PeerTcp> listener_{PeerTcp::Listen({Loopback(), 0})};
  std::vector<std::array<std::unique_ptr<PeerTcp>, 2>> links_;
};

void test_TcpWinsThenConfirmedUdpRetiresItAndTcpRecovers() {
  test_peer::Authority ca;
  auto a = ca.Issue();
  auto b = ca.Issue();
  test_peer::Context env;
  PeerSettings settings;
  settings.app_id = RandomPeerToken();
  settings.discovery = false;
  PeerTransport left{AeContext{env}, a, settings, ca.root.public_key,
                     env.policy.Load()};
  PeerTransport right{AeContext{env}, b, settings, ca.root.public_key,
                      env.policy.Load()};
  auto l = StandardLoopback(left), r = StandardLoopback(right);
  auto const peer = b.certificate.uid;
  TcpProxy tcp{r.local};
  PeerUdp udp{Loopback(), 0};
  auto const relay = AddressPort{Loopback(), udp.port()};
  bool forward_udp = true;
  auto pump = [&] {
    tcp.Pump();
    while (auto packet = udp.Receive()) {
      if (forward_udp && packet->source.port == l.local.port) {
        udp.Send(r.local, packet->data);
      } else if (forward_udp && packet->source.port == r.local.port) {
        udp.Send(l.local, packet->data);
      }
    }
    env.scheduler.Update();
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  };
  auto wait = [&](auto predicate,
                  std::chrono::milliseconds timeout = std::chrono::seconds{4}) {
    auto until = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < until) {
      pump();
      if (predicate()) {
        return true;
      }
    }
    return false;
  };
  std::vector<std::pair<Protocol, DataBuffer>> delivery;
  Subscription received = right.path_message_event().Subscribe(
      [&](Uid const& id, DataBuffer const& data, PeerPath const& path) {
        if (id == a.certificate.uid && path.authenticated) {
          delivery.emplace_back(path.protocol, data);
        }
      });
  left.Connect({peer, tcp.endpoint()});
  TEST_ASSERT_TRUE(wait([&] { return left.BestPath(peer).has_value(); }));
  auto initial = *left.BestPath(peer);
  TEST_ASSERT_TRUE(initial.protocol == Protocol::kTcp &&
                   initial.authenticated && initial.local == Loopback() &&
                   initial.local_port != 0 &&
                   initial.local_interface_index == l.local_interface_index &&
                   l.local_interface_index != 0);
  TEST_ASSERT_FALSE(
      left.Send(peer, {0}, true, true, nullptr, true, nullptr, true));
  TEST_ASSERT_FALSE(left.SendOnPath(RandomPeerToken(), initial.session, {0}));
  TEST_ASSERT_TRUE(left.SendOnPath(peer, initial.session, {1}));
  TEST_ASSERT_TRUE(wait([&] { return delivery.size() == 1; }));

  // The other end has an active explicit-IP-only stream. The new UDP route
  // uses rendezvous, so bilateral retirement must wait for that stream.
  right.SetTcpRoutePolicies(a.certificate.uid,
                            1U << PeerRouteMask(false, true, false));
  auto token = RandomPeerToken();
  PunchPlan outgoing{settings.app_id,
                     {},
                     RandomPeerToken(),
                     peer,
                     {{l.id, PunchLane::kStandard, token, {}, relay, true}}};
  PunchPlan incoming{settings.app_id,
                     {},
                     outgoing.attempt,
                     a.certificate.uid,
                     {{r.id, PunchLane::kStandard, token, {}, relay, false}}};
  TEST_ASSERT_TRUE(right.PreparePunch(incoming));
  TEST_ASSERT_TRUE(left.BeginPunch(outgoing));
  TEST_ASSERT_TRUE(right.BeginPunch(incoming));
  TEST_ASSERT_TRUE(wait([&] {
    auto lp = left.BestPath(peer);
    auto rp = right.BestPath(a.certificate.uid);
    return lp && rp && lp->protocol == Protocol::kUdp &&
           rp->protocol == Protocol::kUdp;
  }));
  TEST_ASSERT_TRUE(
      left.Send(peer, {2}, true, true, nullptr, true, nullptr, true));
  TEST_ASSERT_TRUE(wait([&] { return delivery.size() == 2; }));
  wait([] { return false; }, std::chrono::milliseconds{850});
  TEST_ASSERT_TRUE(left.BestPath(peer, false, true, false).has_value());
  right.SetTcpRoutePolicies(a.certificate.uid, 0);
  TEST_ASSERT_TRUE(wait([&] {
    return !left.BestPath(peer, false, true, false) &&
           !right.BestPath(a.certificate.uid, false, true, false);
  }));
  TEST_ASSERT_FALSE(left.SendOnPath(peer, initial.session, {3}));
  // Rediscover the same UDP pair through an explicit endpoint. Its normal
  // route priority takes effect while a punch-only stream retains its session.
  auto punched = left.BestPath(peer);
  TEST_ASSERT_TRUE(punched && punched->route == PeerRoute::kHolePunch);
  left.Connect({peer, relay});
  TEST_ASSERT_TRUE(wait([&] {
    auto direct = left.BestPath(peer, false, true, false);
    return direct && direct->protocol == Protocol::kUdp &&
           direct->route == PeerRoute::kDirectIp &&
           direct->session != punched->session;
  }));
  PeerPath sent;
  TEST_ASSERT_TRUE(left.Send(peer, {4}, true, true, nullptr, true, &sent));
  TEST_ASSERT_TRUE(sent.route == PeerRoute::kDirectIp);
  auto punch_only = left.BestPath(peer, false, false, true);
  TEST_ASSERT_TRUE(punch_only && punch_only->session == punched->session);
  TEST_ASSERT_TRUE(wait([&] { return delivery.size() == 3; }));
  forward_udp = false;
  TEST_ASSERT_TRUE(wait(
      [&] {
        auto recovered = left.BestPath(peer);
        return recovered && recovered->protocol == Protocol::kTcp &&
               recovered->session != initial.session;
      },
      std::chrono::seconds{6}));
  TEST_ASSERT_TRUE(left.Send(peer, {3}));
  TEST_ASSERT_TRUE(wait([&] { return delivery.size() == 4; }));
  TEST_ASSERT_TRUE((delivery == std::vector<std::pair<Protocol, DataBuffer>>{
                                    {Protocol::kTcp, {1}},
                                    {Protocol::kUdp, {2}},
                                    {Protocol::kUdp, {4}},
                                    {Protocol::kTcp, {3}}}));
}
#  endif
}  // namespace ae::test_peer_paths
#endif

extern "C" void setUp() {}
extern "C" void tearDown() {}
int main() {
  UNITY_BEGIN();
#if AE_SUPPORT_P2P
  using namespace ae::test_peer_paths;  // NOLINT: Unity suite dispatch.
  RUN_TEST(test_EveryCompatibleAdapterPairGetsATurn);
#  if AE_SUPPORT_TCP
  RUN_TEST(test_TcpAuthenticatesTheDiscoveryScope);
  RUN_TEST(test_TcpPreservesFramingAndRejectsOversizeBeforeAllocation);
#  endif
#  if AE_SUPPORT_TCP && AE_SUPPORT_DIRECT_IP && AE_SUPPORT_HOLE_PUNCH && \
      AE_ENABLE_PING
  RUN_TEST(test_TcpWinsThenConfirmedUdpRetiresItAndTcpRecovers);
#  endif
#endif
  return UNITY_END();
}
