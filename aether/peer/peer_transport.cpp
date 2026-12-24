// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/peer/peer_transport.h"
#include "aether/errors.h"
#if AE_SUPPORT_P2P
#  include <algorithm>
#  include <array>
#  include <bit>
#  include <chrono>
#  include <limits>
#  include <map>
#  include <span>
#  include <stdexcept>
#  include <string>
#  include <tuple>
#  include "aether/ae_actions/ping.h"
#  include "aether/clock.h"
#  include "aether/peer/peer_path_matrix.h"
#  include "aether/peer/peer_protocol.h"
#  include "aether/peer/peer_tcp.h"
#  include "aether/peer/peer_udp.h"
#  include "aether/tasks/manual_task_scheduler.h"
#  include "aether/tele.h"
#  include "aether/types/statistic_counter.h"
namespace ae {
namespace peer_transport_internal {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
struct Advertisement {
  AE_REFLECT_MEMBERS(port, services)
  std::uint16_t port{};
  std::vector<PeerService> services;
};
bool SameEndpoint(AddressPort const& a, AddressPort const& b) {
  return a.address == b.address && a.port == b.port;
}
double Score(PeerPath const& path) {
  if (!path.statistics.rtt_us) {
    return 1e15;
  }
  // Start with RTT. Once there is a useful sample, penalize actual probe loss.
  auto const loss =
      path.statistics.loss_samples >= 8
          ? static_cast<double>(path.statistics.recent_loss_per_mille) / 1000.0
          : 0.0;
  return static_cast<double>(*path.statistics.rtt_us) /
         std::max(0.05, 1.0 - loss);
}
int Priority(PeerRoute route) {
  if (route == PeerRoute::kLan) {
    return 3;
  }
  if (route == PeerRoute::kDirectIp) {
    return 2;
  }
  return route == PeerRoute::kHolePunch ? 1 : 0;
}
}  // namespace peer_transport_internal

struct PeerTransport::Impl : std::enable_shared_from_this<PeerTransport::Impl> {
  using Clock = peer_transport_internal::Clock;
  using Time = peer_transport_internal::Time;
  static constexpr std::size_t kMaxPaths = 64;
  struct Path {
    explicit Path(AeContext context) : acknowledgements{context} {}
    std::size_t socket{};
    AddressPort endpoint{};
    PeerRoute route{};
    bool outgoing{};
    std::optional<Uid> expected;
    Uid discovery_instance{};
#  if AE_SUPPORT_TCP
    std::unique_ptr<PeerTcp> tcp;
    Time udp_proven{};
    bool consent_sent{}, remote_consent{};
#  endif
    Uid punch_peer{};
    std::unique_ptr<PeerHandshake> session;
    PeerPath view;
    Time created{Clock::now()};
    Time received{created};
    Time sent{};
    Uid schedule_id{RandomPeerToken()};
    TimePoint next_ping{};
    Event<void(std::uint64_t)> acknowledgements;
#  if AE_ENABLE_PING
    std::unique_ptr<Ping> ping;
    Subscription ping_result;
    ClientConnectivityPolicy::SuspendBlocker ping_blocker;
    StatisticsCounter<Duration, AE_STATISTICS_RESPONSE_WINDOW_SIZE> rtts;
    Duration selected_rtt{};
    bool probe_timed_out{};
    bool probe_blocked{};
#  endif
    unsigned attempts{};
    std::uint16_t loss_window{};
    DataBuffer flight;
    std::vector<AddressPort> targets;
    bool published{};
    bool hard_failed{};
    bool punch_started{true}, punch_initiator{};
    std::vector<PeerService> services;
  };
  Impl(AeContext ctx, PeerIdentity& id, PeerSettings const& conf, Key root_key,
       Ptr<ClientConnectivityPolicy> const& policy)
      : context{ctx},
        identity{id},
        settings{conf},
        root{std::move(root_key)},
        connectivity_owner{policy},
        connectivity{*connectivity_owner},
        registry{context},
        messages{context},
        path_messages{context},
        rendezvous_datagrams{context} {
    if (settings.app_id.empty() || settings.services.size() > 32 ||
        settings.direct_peers.size() > 32 || settings.discovery_port == 0) {
      Raise<std::invalid_argument>("Invalid peer configuration");
    }
#  if !AE_SUPPORT_DIRECT_IP
    if (!settings.direct_peers.empty()) {
      Raise<std::invalid_argument>("Direct IP is disabled in this build");
    }
#  endif
#  if !AE_SUPPORT_HOLE_PUNCH
    if (settings.rendezvous) {
      Raise<std::invalid_argument>("Hole punching is disabled in this build");
    }
#  endif

#  if AE_SUPPORT_HOLE_PUNCH
    if (settings.rendezvous &&
        (settings.rendezvous->uid.empty() ||
         (!settings.rendezvous->DiscoverEndpoint() &&
          !ValidRendezvousEndpoint(settings.rendezvous->endpoint)) ||
         (!settings.rendezvous->standard &&
          !settings.rendezvous->dual_socket))) {
      Raise<std::invalid_argument>("Invalid rendezvous configuration");
    }
#  endif

    for (auto const& peer : settings.direct_peers) {
      if (peer.uid.empty() || peer.endpoint.port == 0 ||
          peer.endpoint.address.Index() != AddrVersion::kIpV4) {
        Raise<std::invalid_argument>(
            "Direct peer requires a UID and an IPv4 endpoint");
      }
    }
    if (identity.certified) {
      auto const probe = PeerEncode(std::string{"aether-peer-local-pair-v1"});
      if (!VerifyPeerCertificate(identity.certificate, root) ||
          !VerifyPeerBytes(identity.certificate.public_key,
                           SignPeerBytes(identity.private_key, probe), probe)) {
        Raise<std::invalid_argument>("Invalid local peer identity");
      }
    }
#  if !AE_SUPPORT_LAN
    if (settings.discovery) {
      Raise<std::invalid_argument>("LAN is disabled in this build");
    }
#  endif
    RefreshInterfaces();
  }
  ~Impl() {
    tick.Reset();
    for (auto const& path : paths) {
      connectivity.RemovePeerServiceTime(path->schedule_id);
      connectivity.RemovePeerRxWindow(path->schedule_id);
    }
  }
  void AddSocket(PeerInterface const& iface, std::uint16_t port, PunchLane lane,
                 bool require_pin) {
    auto const& address = iface.address;
    // Distinct remote adapters may have identical addresses. Allocate a
    // distinct advertised endpoint even on kernels allowing a shared tuple.
    if (port &&
        std::any_of(sockets.begin(), sockets.end(), [&](auto const& socket) {
          return socket && socket->local() == address && socket->port() == port;
        })) {
      port = 0;
    }
    auto open_udp = [&] {
      return std::make_unique<PeerUdp>(address, port, false, true, iface.index,
                                       require_pin);
    };
    auto socket = open_udp();
#  if AE_SUPPORT_TCP && (AE_SUPPORT_DIRECT_IP || AE_SUPPORT_LAN)
    std::unique_ptr<PeerTcp> listener;
    if (lane == PunchLane::kStandard) {
      // An ephemeral UDP port can already belong to an unrelated TCP listener.
      auto listen = [&] {
        return PeerTcp::Listen({address, socket->port()}, iface.index,
                               require_pin);
      };
      listener = listen();
      for (unsigned i = 1; !listener && port == 0 && i < 4; ++i) {
        socket = open_udp();
        listener = listen();
      }
    }
#  endif
    auto free = std::find(sockets.begin(), sockets.end(), nullptr);
    auto index = static_cast<std::size_t>(free - sockets.begin());
    if (free == sockets.end()) {
      sockets.emplace_back(std::move(socket));
      socket_ids.push_back(RandomPeerToken());
      socket_lanes.push_back(lane);
      required_pins.push_back(require_pin);
#  if AE_SUPPORT_TCP
      listeners.emplace_back();
#  endif
    } else {
      *free = std::move(socket);
      socket_ids[index] = RandomPeerToken();
      socket_lanes[index] = lane;
      required_pins[index] = require_pin;
    }
#  if AE_SUPPORT_TCP && (AE_SUPPORT_DIRECT_IP || AE_SUPPORT_LAN)
    listeners[index] = std::move(listener);
#  endif
  }
  bool AddInterface(PeerInterface const& iface, bool require_pin) {
    bool added = false;
    auto ensure = [&](std::uint16_t port, PunchLane lane) {
      for (std::size_t i = 0; i < sockets.size(); ++i) {
        if (sockets[i] && sockets[i]->local() == iface.address &&
            sockets[i]->interface_index() == iface.index &&
            socket_lanes[i] == lane) {
          return;
        }
      }
#if AE_EXCEPTIONS_ENABLED
      try {
#endif
        AddSocket(iface, port, lane, require_pin);
        added = true;
#if AE_EXCEPTIONS_ENABLED
      } catch (std::runtime_error const&) {
        // Interface removal or a bind conflict affects only this lane.
      }
#endif
    };
    ensure(settings.listen_port, PunchLane::kStandard);
#  if AE_SUPPORT_HOLE_PUNCH
    if (settings.rendezvous && settings.rendezvous->dual_socket) {
      ensure(0, PunchLane::kFirst);
      ensure(0, PunchLane::kSecond);
    }
#  endif
    return added;
  }
  void Stop() {
    stopped = true;
    tick.Reset();
  }
  bool poll_busy{};

  void Schedule() {
    std::weak_ptr<Impl> weak = shared_from_this();
    auto posted = context.scheduler().DelayedTask(
        tick,
        [weak] {
          if (auto self = weak.lock(); self && !self->stopped) {
            self->Poll();
            if (!self->stopped) {
              self->Schedule();
            }
          }
        },
        poll_busy ? std::chrono::milliseconds{1}
                  : std::chrono::milliseconds{10});
    if (!posted) {
      AETHER_TELED_ERROR("Peer poll task allocation failed");
      assert(false && "Peer poll task allocation failed");
    }
  }
  struct Target {
    AddressPort endpoint;
    std::optional<Uid> expected;
    PeerRoute route;
    Uid discovery_instance;
    bool tcp;
    std::uint32_t advertised_index{};
  };
  bool CanRetireTcp(Uid const& uid, PeerRoute tcp_route) const {
    auto mask = [](PeerRoute route) {
      return PeerRouteMask(route == PeerRoute::kLan,
                           route == PeerRoute::kDirectIp,
                           route == PeerRoute::kHolePunch);
    };
    unsigned udp_routes = 0;
    for (auto const& path : paths) {
      if (path->view.uid == uid && path->view.protocol == Protocol::kUdp &&
          Connected(*path)) {
        udp_routes |= mask(path->route);
      }
    }
    if (!udp_routes) {
      return false;
    }
    auto const it = tcp_policies.find(uid);
    if (it == tcp_policies.end()) {
      return true;
    }
    for (unsigned allowed = 1; allowed < 8; ++allowed) {
      if ((it->second & (1U << allowed)) && (allowed & mask(tcp_route)) &&
          !(allowed & udp_routes)) {
        return false;
      }
    }
    return true;
  }
  bool StartDial(std::size_t index, Target const& target, Protocol protocol) {
    auto const& endpoint = target.endpoint;
    if (!sockets[index] || socket_lanes[index] != PunchLane::kStandard ||
        !PeerAddressesCompatible(sockets[index]->local(), endpoint.address)) {
      return false;
    }
    auto known = known_instances.find(target.discovery_instance);
    auto uid = target.expected;
    if (!uid && known != known_instances.end()) {
      uid = known->second;
    }
    if (protocol == Protocol::kTcp &&
        (!target.tcp || (uid && CanRetireTcp(*uid, target.route)))) {
      return false;
    }
    bool const exists =
        std::any_of(paths.begin(), paths.end(), [&](auto const& p) {
          return p->socket == index && p->route == target.route &&
                 p->view.protocol == protocol &&
                 (!target.expected ||
                  (p->outgoing && p->expected == target.expected) ||
                  (p->view.authenticated && p->view.uid == *target.expected)) &&
                 peer_transport_internal::SameEndpoint(p->endpoint, endpoint);
        });
    if (exists) {
      return false;
    }
    auto path = std::make_unique<Path>(context);
    path->socket = index;
    path->endpoint = endpoint;
    path->route = target.route;
    path->expected = target.expected;
    path->discovery_instance = target.discovery_instance;
    path->outgoing = true;
    path->view.protocol = protocol;
    path->view.local = sockets[index]->local();
    path->view.local_port = sockets[index]->port();
    path->view.local_interface_index = sockets[index]->interface_index();
    path->view.interface_pinned = sockets[index]->interface_pinned();
    path->view.remote = endpoint;
    path->view.advertised_remote_interface_index = target.advertised_index;
    path->view.route = target.route;
#  if AE_SUPPORT_TCP
    if (protocol == Protocol::kTcp) {
      path->tcp =
          PeerTcp::Dial(path->view.local, endpoint,
                        path->view.local_interface_index, required_pins[index]);
      if (!path->tcp) {
        return false;
      }
      path->view.local_port = path->tcp->local().port;
      path->view.interface_pinned = path->tcp->interface_pinned();
    }
#  endif
    PeerHeader header;
    header.app = settings.app_id;
    header.token = RandomPeerToken();
    auto scope = protocol == Protocol::kTcp
                     ? std::optional{target.discovery_instance}
                     : std::nullopt;
    path->session = std::make_unique<PeerHandshake>(
        identity, root, header, true, target.expected, scope);
    auto hello = path->session->Start();
    if (protocol == Protocol::kTcp) {
      // The LAN nonce is observed on multicast. An active TCP connection
      // alone cannot establish a LAN discovery route or publish identity.
      hello.method = PeerMethod::kTcpHello;
      hello.body = PeerEncode(target.discovery_instance, hello.body);
    }
    SendFlight(*path, hello);
    paths.emplace_back(std::move(path));
    return true;
  }
  void DialCandidates() {
    if (!identity.certified || sockets.empty()) {
      return;
    }
    std::vector<Target> targets;
#  if AE_SUPPORT_DIRECT_IP
    for (auto const& peer : settings.direct_peers) {
      targets.push_back(
          {peer.endpoint, peer.uid, PeerRoute::kDirectIp, {}, true});
    }
#  endif
#  if AE_SUPPORT_LAN
    for (auto const& candidate : registry.candidates_) {
      targets.push_back({candidate.endpoint,
                         {},
                         PeerRoute::kLan,
                         candidate.token,
                         candidate.tcp_listener,
                         candidate.advertised_interface_index});
    }
#  endif
    if (targets.empty()) {
      return;
    }
    constexpr std::size_t carriers = AE_SUPPORT_TCP ? 2 : 1;
    auto const combinations = targets.size() * sockets.size() * carriers;
    // Reserve capacity for inbound sessions and rendezvous. When the native
    // socket budget is full, resume at the next combination on the next round.
    auto pending = std::count_if(paths.begin(), paths.end(), [](auto const& p) {
      return p->outgoing && !p->session->ready();
    });
    for (std::size_t walked = 0;
         walked < combinations && pending < 24 && paths.size() < kMaxPaths;
         ++walked) {
      auto const slot = dial_cursor % combinations;
      dial_cursor = (slot + 1) % combinations;
      auto const pair = slot / carriers;
      // Interleave destinations and local addresses before revisiting a pair.
      auto const [target, local] = peer_path_matrix_internal::PairAt(
          targets.size(), sockets.size(), pair);
      auto const carrier =
          slot % carriers == 0 ? Protocol::kUdp : Protocol::kTcp;
      if (StartDial(local, targets[target], carrier)) {
        ++pending;
      }
    }
  }
  PeerSendResult TryWire(Path& path, DataBuffer const& wire) {
#  if AE_SUPPORT_TCP
    if (path.tcp) {
      auto result = path.tcp->TrySend(wire);
      if (result == PeerSendResult::kSent) {
        path.view.statistics.wire_sent_bytes +=
            PeerTcp::FramedSize(wire.size());
      }
      poll_busy |= path.tcp->pending_write();
      return result;
    }
#  endif
    auto result = sockets[path.socket]->TrySend(path.endpoint, wire);
    if (result == PeerSendResult::kSent) {
      path.view.statistics.wire_sent_bytes += wire.size();
    }
    return result;
  }
  PeerSendResult TrySendPacket(Path& path, PeerPacket const& packet) {
#  if AE_SUPPORT_TCP
    if (path.tcp && !path.flight.empty()) {
      RetryFlight(path);
      if (!path.flight.empty()) {
        return PeerSendResult::kBlocked;
      }
    }
#  endif
    return TryWire(path, PeerRootApi::Pack(packet));
  }
  bool SendPacket(Path& path, PeerPacket const& packet) {
    return TrySendPacket(path, packet) == PeerSendResult::kSent;
  }
  void SendFlight(Path& path, PeerPacket const& packet) {
    path.flight = PeerRootApi::Pack(packet);
    RetryFlight(path);
    path.sent = Clock::now();
    ++path.attempts;
  }
  void RetryFlight(Path& path) {
    if (path.targets.empty()) {
      [[maybe_unused]] auto result = TryWire(path, path.flight);
#  if AE_SUPPORT_TCP
      if (path.tcp && result == PeerSendResult::kSent) {
        path.flight.clear();
      }
#  endif
    } else {
      for (auto const& target : path.targets) {
        if (sockets[path.socket]->Send(target, path.flight)) {
          path.view.statistics.wire_sent_bytes += path.flight.size();
        }
      }
    }
  }
  bool PreparePunch(PunchPlan const& plan) {
#  if AE_SUPPORT_HOLE_PUNCH

    if (!identity.certified || plan.app != settings.app_id ||
        plan.peer.empty() || plan.peer == identity.certificate.uid ||
        plan.pairs.empty() || plan.pairs.size() > 32) {
      return false;
    }
    bool usable = false;
    for (auto const& pair : plan.pairs) {
      auto socket =
          std::find(socket_ids.begin(), socket_ids.end(), pair.socket);
      if (socket == socket_ids.end() || pair.token.empty() ||
          !ValidRendezvousEndpoint(pair.external)) {
        return false;
      }
      auto index = static_cast<std::size_t>(socket - socket_ids.begin());
      if (!sockets[index] || socket_lanes[index] != pair.lane) {
        return false;
      }
      auto const& local = sockets[index]->local();
      bool external_ok = PeerAddressesCompatible(local, pair.external.address);
      bool local_ok = ValidRendezvousEndpoint(pair.local) &&
                      PeerAddressesCompatible(local, pair.local.address);
      if (!external_ok && !local_ok) {
        continue;
      }
      usable = true;
      if (std::any_of(paths.begin(), paths.end(), [&](auto const& path) {
            return path->socket == index &&
                   path->session->header().token == pair.token;
          })) {
        continue;
      }
      if (!MakePunchRoom(plan.peer)) {
        return false;
      }
      auto path = std::make_unique<Path>(context);
      path->socket = index;
      path->endpoint = external_ok ? pair.external : pair.local;
      path->route = PeerRoute::kHolePunch;
      path->punch_peer = plan.peer;
      path->punch_started = false;
      path->punch_initiator = pair.initiator;
      path->view.local = sockets[index]->local();
      path->view.local_port = sockets[index]->port();
      path->view.local_interface_index = sockets[index]->interface_index();
      path->view.interface_pinned = sockets[index]->interface_pinned();
      path->view.remote = path->endpoint;
      path->view.route = path->route;
      path->view.punch_lane = pair.lane;
      if (external_ok) {
        path->targets.push_back(pair.external);
      }
      if (local_ok &&
          !peer_transport_internal::SameEndpoint(pair.local, pair.external)) {
        path->targets.push_back(pair.local);
      }
      PeerHeader header;
      header.app = settings.app_id;
      header.token = pair.token;
      path->session = std::make_unique<PeerHandshake>(
          identity, root, header, pair.initiator, plan.peer);
      paths.push_back(std::move(path));
    }
    return usable;

#  else
    static_cast<void>(plan);
    return false;
#  endif
  }
  bool BeginPunch(PunchPlan const& plan) {
#  if AE_SUPPORT_HOLE_PUNCH

    if (!PreparePunch(plan)) {
      return false;
    }
    for (auto& path : paths) {
      if (path->punch_started || path->punch_peer != plan.peer) {
        continue;
      }
      auto matches = std::any_of(
          plan.pairs.begin(), plan.pairs.end(), [&](auto const& pair) {
            return pair.token == path->session->header().token &&
                   pair.socket == socket_ids[path->socket];
          });
      if (!matches) {
        continue;
      }
      path->punch_started = true;
      path->created = Clock::now();
      auto packet =
          path->punch_initiator
              ? path->session->Start()
              : PeerPacket{PeerMethod::kPunch, path->session->header(), {}};
      SendFlight(*path, packet);
    }
    return true;

#  else
    static_cast<void>(plan);
    return false;
#  endif
  }
  bool MakePunchRoom(Uid const& peer) {
#  if AE_SUPPORT_HOLE_PUNCH

    if (paths.size() < kMaxPaths &&
        std::count_if(paths.begin(), paths.end(), [](auto const& path) {
          return path->route == PeerRoute::kHolePunch;
        }) < 32) {
      return true;
    }
    // Closed peers can still have fresh rendezvous registrations. Their
    // unanswered attempts must not monopolize the handshake budget. Preserve
    // authenticated sessions and give each new attempt two seconds to finish.
    auto oldest = paths.end();
    for (auto it = paths.begin(); it != paths.end(); ++it) {
      auto const& path = **it;
      if (path.route == PeerRoute::kHolePunch && path.punch_peer != peer &&
          (!path.session->ready() ||
           !path.view.receive_presence.IsOnline(
               Now(), connectivity.offline_detection_timeout())) &&
          Clock::now() - path.created > std::chrono::seconds{2} &&
          (oldest == paths.end() || path.created < (*oldest)->created)) {
        oldest = it;
      }
    }
    if (oldest == paths.end()) {
      return false;
    }
    Archive(**oldest);
    paths.erase(oldest);
    return true;

#  else
    static_cast<void>(peer);
    return false;
#  endif
  }
  struct UdpPreference {
    Uid selected{};
    Uid challenger{};
    std::uint64_t challenger_probes{};
  };
  struct Candidate {
    Path* path;
    int priority;

    auto Rank() const {
      return std::tuple{path->view.protocol == Protocol::kUdp, priority,
                        -peer_transport_internal::Score(path->view)};
    }

    bool SharesUdpPair(Path const& other) const {
      return path->view.protocol == Protocol::kUdp &&
             path->socket == other.socket &&
             peer_transport_internal::SameEndpoint(path->endpoint,
                                                   other.endpoint);
    }

    void Merge(Candidate const& other, Uid const& selected) {
      auto const& session = other.path->view.session;
      auto const& previous = path->view.session;
      if (other.priority > priority ||
          (other.priority == priority && previous != selected &&
           (session == selected || session < previous))) {
        *this = other;
      }
    }
  };

  static Path* PreferUdp(UdpPreference& preference, Candidate const& best,
                         Candidate const* current) {
    if (current != nullptr && current != &best &&
        current->priority == best.priority) {
      // Require a meaningful advantage across two actual probe samples.
      // Repeated reads and writes cannot advance this decision.
      constexpr double kChallengerScoreRatio = 0.9;
      double const score = peer_transport_internal::Score(best.path->view);
      if (score >= kChallengerScoreRatio *
                       peer_transport_internal::Score(current->path->view)) {
        preference.challenger = {};
        return current->path;
      }
      auto const probes = best.path->view.statistics.probes_received;
      if (preference.challenger != best.path->view.session) {
        preference.challenger = best.path->view.session;
        preference.challenger_probes = probes;
        return current->path;
      }
      if (probes == preference.challenger_probes) {
        return current->path;
      }
    }
    preference = {best.path->view.session};
    return best.path;
  }

  Path* Best(Uid const& uid, bool lan = true, bool direct_ip = true,
             bool hole_punching = true, std::span<Path* const> excluded = {},
             bool udp_only = false) {
    auto const key =
        std::pair{uid, PeerRouteMask(lan, direct_ip, hole_punching)};
    auto const preference = udp_preferences.find(key);
    auto const selected = preference == udp_preferences.end()
                              ? Uid{}
                              : preference->second.selected;
    std::array<Candidate, kMaxPaths> candidates;
    auto end = candidates.begin();
    for (auto const& p : paths) {
      if ((udp_only && p->view.protocol != Protocol::kUdp) || !Connected(*p) ||
          p->view.uid != uid) {
        continue;
      }
      if ((p->route == PeerRoute::kLan && (!AE_SUPPORT_LAN || !lan)) ||
          (p->route == PeerRoute::kDirectIp &&
           (!AE_SUPPORT_DIRECT_IP || !direct_ip)) ||
          (p->route == PeerRoute::kHolePunch &&
           (!AE_SUPPORT_HOLE_PUNCH || !hole_punching))) {
        continue;
      }
      // Keep a usable session on each socket pair before comparing different
      // paths. A reciprocal dial arriving later must not reset delivery proof.
      Candidate const next{p.get(),
                           peer_transport_internal::Priority(p->route)};
      if (p->view.protocol == Protocol::kUdp) {
        auto duplicate = std::find_if(
            candidates.begin(), end,
            [&](auto const& candidate) { return candidate.SharesUdpPair(*p); });
        if (duplicate != end) {
          duplicate->Merge(next, selected);
          continue;
        }
      }
      *end++ = next;
    }
    Candidate const* best{};
    Candidate const* current{};
    for (auto const& candidate : std::span{candidates.begin(), end}) {
      auto* path = candidate.path;
      // A blocked UDP socket stays blocked for its other session as well.
      if (std::find(excluded.begin(), excluded.end(), path) != excluded.end()) {
        continue;
      }
      if (path->view.session == selected) {
        current = &candidate;
      }
      if (best == nullptr || candidate.Rank() > best->Rank()) {
        best = &candidate;
      }
    }
    if (best == nullptr) {
      return nullptr;
    }
    if (best->path->view.protocol != Protocol::kUdp || !excluded.empty()) {
      return best->path;
    }
    auto& state = preference == udp_preferences.end() ? udp_preferences[key]
                                                      : preference->second;
    return PreferUdp(state, *best, current);
  }
  void ProbeOutcome(Path& path, bool lost) {
    path.loss_window =
        static_cast<std::uint16_t>((path.loss_window << 1) | (lost ? 1 : 0));
    auto& stat = path.view.statistics;
    stat.loss_samples = std::min<std::uint8_t>(
        16, static_cast<std::uint8_t>(stat.loss_samples + 1));
    stat.recent_loss_per_mille = static_cast<std::uint16_t>(
        std::popcount(path.loss_window) * 1000 / stat.loss_samples);
  }
  void Archive(Path const& path) {
    connectivity.RemovePeerServiceTime(path.schedule_id);
    connectivity.RemovePeerRxWindow(path.schedule_id);
    if (path.view.uid.empty()) {
      return;
    }
    auto pref = udp_preferences.lower_bound({path.view.uid, 0});
    while (pref != udp_preferences.end() &&
           pref->first.first == path.view.uid) {
      if (pref->second.selected == path.view.session) {
        pref = udp_preferences.erase(pref);
      } else {
        ++pref;
      }
    }
    if (retired.size() >= 128) {
      retired.erase(retired.begin());
    }
    auto view = path.view;
    view.connected = false;
    retired.push_back(std::move(view));
  }
  void Publish(bool notify = true) {
    std::map<Uid, PeerInfo> peers;
    for (auto const& path : retired) {
      auto& peer = peers[path.uid];
      peer.uid = path.uid;
      peer.paths.push_back(path);
    }
    for (auto const& p : paths) {
      p->view.connected = Connected(*p);
      if (p->view.uid.empty()) {
        continue;
      }
      auto& peer = peers[p->view.uid];
      peer.uid = p->view.uid;
      peer.paths.push_back(p->view);
      peer.services = p->services;
    }
    registry.clients_.clear();
    for (auto& [uid, peer] : peers) {
      registry.clients_.push_back(std::move(peer));
    }
    if (notify) {
      registry.changed_.Emit();
    }
  }
  bool Connected(Path const& path) const {
#  if AE_SUPPORT_TCP
    if (path.tcp && (path.tcp->failed() || path.tcp->retiring())) {
      return false;
    }
#  endif
    return path.session->ready() && !path.hard_failed &&
           (!AE_ENABLE_PING ||
            path.view.receive_presence.IsOnline(
                Now(), connectivity.offline_detection_timeout()));
  }
  void RefreshInterfaces() {
    std::vector<PeerInterface> available;
#if AE_EXCEPTIONS_ENABLED
    try {
#endif
      available = PeerUdp::ActiveInterfaces();
#if AE_EXCEPTIONS_ENABLED
    } catch (std::runtime_error const&) {
      return;
    }
#endif
    bool changed = false;
    for (std::size_t index = 0; index < sockets.size(); ++index) {
      auto const& socket = sockets[index];
      if (!socket) {
        continue;
      }
      auto iface = PeerInterface{socket->local(), socket->interface_index()};
      bool strict =
          peer_udp_internal::AddressOverlaps(available, iface.address);
      if (std::binary_search(available.begin(), available.end(), iface) &&
          (!strict || required_pins[index])) {
        required_pins[index] = strict;
        continue;
      }
      std::erase_if(paths, [&](auto const& path) {
        if (path->socket != index) {
          return false;
        }
        Archive(*path);
        return true;
      });
      sockets[index].reset();
#  if AE_SUPPORT_TCP
      listeners[index].reset();
      std::erase_if(incoming_tcp, [index](auto const& accepted) {
        return accepted.socket == index;
      });
#  endif
      changed = true;
    }
    for (auto const& iface : available) {
      changed |= AddInterface(
          iface, peer_udp_internal::AddressOverlaps(available, iface.address));
    }
#  if AE_SUPPORT_TCP && (AE_SUPPORT_DIRECT_IP || AE_SUPPORT_LAN)
    for (std::size_t i = 0; i < sockets.size(); ++i) {
      if (sockets[i] && socket_lanes[i] == PunchLane::kStandard &&
          !listeners[i]) {
        listeners[i] =
            PeerTcp::Listen({sockets[i]->local(), sockets[i]->port()},
                            sockets[i]->interface_index(), required_pins[i]);
      }
    }
#  endif
#  if AE_SUPPORT_LAN
    if (settings.discovery && (changed || !discovery)) {
      discovery.reset();
#if AE_EXCEPTIONS_ENABLED
      try {
#endif
        discovery = std::make_unique<PeerUdp>(Address{IpV4Addr {
                                                {0, 0, 0, 0}
                                              }},
                                              settings.discovery_port, true);
#if AE_EXCEPTIONS_ENABLED
      } catch (std::runtime_error const&) {
        // Rejoin memberships on the next interface scan.
      }
#endif
    }
#  endif
    if (changed) {
      dial_due = true;
      Publish();
    }
  }
  void Announce() {
#  if AE_SUPPORT_LAN

    for (std::size_t index = 0; index < sockets.size(); ++index) {
      auto const& socket = sockets[index];
      if (!socket || socket_lanes[index] != PunchLane::kStandard) {
        continue;
      }
      PeerHeader header;
      header.app = settings.app_id;
      header.token = instance;
      peer_transport_internal::Advertisement advertisement{socket->port(),
                                                           settings.services};
      socket->Announce(settings.discovery_port,
                       PeerRootApi::Pack({PeerMethod::kDiscover, header,
                                          PeerEncode(advertisement)}));
      bool tcp = false;
#    if AE_SUPPORT_TCP
      tcp = listeners[index] != nullptr;
#    endif
      socket->Announce(
          settings.discovery_port,
          PeerRootApi::Pack(
              {PeerMethod::kDiscoverInterface, header,
               PeerEncode(advertisement, socket->interface_index(), tcp)}));
    }

#  else

#  endif
  }
  void OnDiscovery(PeerDatagram const& datagram) {
#  if AE_SUPPORT_LAN

    auto packet = PeerRootApi::Parse(datagram.data);
    if (!packet ||
        (packet->method != PeerMethod::kDiscover &&
         packet->method != PeerMethod::kDiscoverInterface) ||
        packet->header.app != settings.app_id ||
        packet->header.token == instance) {
      return;
    }
    peer_transport_internal::Advertisement advertisement;
    std::uint32_t remote_index{};
    bool tcp{};
    bool const indexed = packet->method == PeerMethod::kDiscoverInterface;
    bool valid =
        indexed ? PeerDecode(packet->body, advertisement, remote_index, tcp) &&
                      remote_index
                : PeerDecode(packet->body, advertisement);
    if (!valid || advertisement.port == 0 ||
        advertisement.services.size() > 32) {
      return;
    }
    AddressPort endpoint{datagram.source.address, advertisement.port};
    auto found = std::find_if(registry.candidates_.begin(),
                              registry.candidates_.end(), [&](auto const& c) {
                                return c.token == packet->header.token &&
                                       peer_transport_internal::SameEndpoint(
                                           c.endpoint, endpoint);
                              });
    if (found == registry.candidates_.end()) {
      if (registry.candidates_.size() >= 128) {
        return;
      }
      registry.candidates_.push_back({packet->header.token, endpoint,
                                      advertisement.services, tcp,
                                      remote_index});
      dial_due = true;
      registry.changed_.Emit();
      if (stopped) {
        return;
      }
    } else if (indexed && (found->tcp_listener != tcp ||
                           found->advertised_interface_index != remote_index)) {
      found->tcp_listener = tcp;
      found->advertised_interface_index = remote_index;
      dial_due = true;
      registry.changed_.Emit();
      if (stopped) {
        return;
      }
    }
    candidate_seen[std::tuple{packet->header.token, endpoint.address,
                              endpoint.port}] = Clock::now();

#  else
    static_cast<void>(datagram);
#  endif
  }
  // TCP's byte stream must be tied to exactly one handshake. An accepted
  // socket has no identity until the same certificate exchange as UDP succeeds.
#  if AE_SUPPORT_TCP
  struct IncomingTcp {
    std::size_t socket;
    std::unique_ptr<PeerTcp> stream;
    Time created{Clock::now()};
  };
  void PollTcp() {
    for (std::size_t i = 0; i < listeners.size(); ++i) {
      while (listeners[i] && incoming_tcp.size() < 16 &&
             incoming_tcp.size() + paths.size() < kMaxPaths) {
        auto stream = listeners[i]->Accept();
        if (!stream) {
          break;
        }
        incoming_tcp.push_back({i, std::move(stream)});
      }
    }
    for (auto it = incoming_tcp.begin(); it != incoming_tcp.end();) {
      auto wire = it->stream->Receive();
      if (!wire) {
        if (it->stream->failed() ||
            Clock::now() - it->created > std::chrono::seconds{5}) {
          it = incoming_tcp.erase(it);
        } else {
          ++it;
        }
        continue;
      }
      auto index = it->socket;
      auto stream = std::move(it->stream);
      it = incoming_tcp.erase(it);
      auto packet = PeerRootApi::Parse(*wire);
      Uid discovery_instance;
      DataBuffer hello;
      if (!identity.certified || !packet ||
          packet->header.app != settings.app_id ||
          packet->method != PeerMethod::kTcpHello ||
          !PeerDecode(packet->body, discovery_instance, hello) ||
          paths.size() >= kMaxPaths) {
        continue;
      }
      auto const lan = !discovery_instance.empty();
      if ((lan && (!AE_SUPPORT_LAN || !settings.discovery ||
                   discovery_instance != instance)) ||
          (!lan && !AE_SUPPORT_DIRECT_IP)) {
        continue;
      }
      auto incoming = std::make_unique<Path>(context);
      incoming->socket = index;
      incoming->endpoint = stream->remote();
      incoming->route = lan ? PeerRoute::kLan : PeerRoute::kDirectIp;
      incoming->view.local = stream->local().address;
      incoming->view.local_port = stream->local().port;
      incoming->view.local_interface_index = sockets[index]->interface_index();
      incoming->view.interface_pinned = stream->interface_pinned();
      incoming->view.remote = stream->remote();
      incoming->view.protocol = Protocol::kTcp;
      incoming->view.route = incoming->route;
      incoming->tcp = std::move(stream);
      incoming->session =
          std::make_unique<PeerHandshake>(identity, root, packet->header, false,
                                          std::nullopt, discovery_instance);
      auto* path = incoming.get();
      paths.push_back(std::move(incoming));
      packet->method = PeerMethod::kHello;
      packet->body = std::move(hello);
      OnPacket(*path, path->endpoint, *packet,
               PeerTcp::FramedSize(wire->size()));
      if (stopped) {
        return;
      }
    }
    // Callbacks may add paths. The pointees remain stable until the cleanup
    // phase at the end of Poll; don't retain an iterator across dispatch.
    for (std::size_t pos = 0; pos < paths.size(); ++pos) {
      auto* path = paths[pos].get();
      if (!path->tcp) {
        continue;
      }
      if (!path->flight.empty()) {
        RetryFlight(*path);
      }
      for (unsigned n = 0; n < 256; ++n) {
        auto frame = path->tcp->Receive();
        if (!frame) {
          break;
        }
        auto packet = PeerRootApi::Parse(*frame);
        if (!packet || packet->header.token != path->session->header().token ||
            packet->header.app != settings.app_id ||
            packet->method == PeerMethod::kTcpHello ||
            packet->method == PeerMethod::kDiscover ||
            packet->method == PeerMethod::kDiscoverInterface ||
            packet->method == PeerMethod::kPunch) {
          path->hard_failed = true;
          break;
        }
        OnPacket(*path, path->endpoint, *packet,
                 PeerTcp::FramedSize(frame->size()));
        if (stopped) {
          return;
        }
      }
    }
  }
#  endif
  void OnDatagram(std::size_t index, PeerDatagram const& datagram) {
#  if AE_SUPPORT_HOLE_PUNCH
    if (IsRendezvousDatagram(datagram.data)) {
      rendezvous_datagrams.Emit(socket_ids[index], datagram);
      return;
    }
#  endif
    auto packet = PeerRootApi::Parse(datagram.data);
    if (!packet || packet->header.app != settings.app_id ||
        packet->method == PeerMethod::kDiscover ||
        packet->method == PeerMethod::kDiscoverInterface ||
        packet->method == PeerMethod::kTcpHello || !identity.certified) {
      return;
    }
    Path* path{};
    for (auto const& item : paths) {
      if (item->socket == index && item->view.protocol == Protocol::kUdp &&
          item->session->header().token == packet->header.token &&
          ((!item->session->ready() && item->route == PeerRoute::kHolePunch) ||
           peer_transport_internal::SameEndpoint(item->endpoint,
                                                 datagram.source))) {
        path = item.get();
        break;
      }
    }
    if (!path) {
      if (packet->method != PeerMethod::kHello || paths.size() >= kMaxPaths ||
          socket_lanes[index] != PunchLane::kStandard) {
        return;
      }
      auto incoming = std::make_unique<Path>(context);
      incoming->socket = index;
      incoming->endpoint = datagram.source;
      incoming->route = PeerRoute::kDirectIp;
      for (auto const& candidate : registry.candidates_) {
        if (peer_transport_internal::SameEndpoint(candidate.endpoint,
                                                  datagram.source)) {
          incoming->route = PeerRoute::kLan;
          break;
        }
      }
#  if !AE_SUPPORT_DIRECT_IP
      if (incoming->route == PeerRoute::kDirectIp) {
        return;
      }
#  endif
      incoming->session = std::make_unique<PeerHandshake>(
          identity, root, packet->header, false);
      incoming->view.local = sockets[index]->local();
      incoming->view.local_port = sockets[index]->port();
      incoming->view.local_interface_index = sockets[index]->interface_index();
      incoming->view.interface_pinned = sockets[index]->interface_pinned();
      incoming->view.remote = datagram.source;
      incoming->view.route = incoming->route;
      path = incoming.get();
      paths.emplace_back(std::move(incoming));
    }
    OnPacket(*path, datagram.source, *packet, datagram.data.size());
  }
  void OnPacket(Path& selected, AddressPort const& source,
                PeerPacket const& packet, std::size_t bytes) {
    auto* path = &selected;
    path->view.statistics.wire_received_bytes += bytes;
    if (!path->session->ready()) {
      if (!path->punch_started && packet.method != PeerMethod::kPunch) {
        if (path->punch_initiator || packet.method != PeerMethod::kHello) {
          return;
        }
        path->punch_started = true;
        path->created = Clock::now();
      }
      if (path->route == PeerRoute::kHolePunch &&
          packet.method == PeerMethod::kPunch) {
        if (path->targets.size() < 4 &&
            std::none_of(path->targets.begin(), path->targets.end(),
                         [&](auto const& target) {
                           return peer_transport_internal::SameEndpoint(target,
                                                                        source);
                         })) {
          path->targets.push_back(source);
        }
        return;
      }
      auto response = path->session->Receive(packet);
      if (response || path->session->ready()) {
        path->endpoint = source;
        path->view.remote = source;
        path->targets.clear();
      }
      if (response) {
        SendFlight(*path, *response);
      }
      if (path->session->ready()) {
        path->view.uid = path->session->remote_uid();
        path->view.session = path->session->header().token;
        if (!path->discovery_instance.empty()) {
          if (known_instances.size() >= 128 &&
              !known_instances.contains(path->discovery_instance)) {
            known_instances.erase(known_instances.begin());
          }
          known_instances[path->discovery_instance] = path->view.uid;
        }
        path->view.authenticated = true;
#  if AE_SUPPORT_LAN && AE_SUPPORT_DIRECT_IP
        // A reciprocal UDP hello can precede the multicast advertisement.
        // Reconcile both handshake orders once the same peer has proven the
        // LAN route. Preserve explicitly dialed direct connections.
        if (settings.discovery && path->view.protocol == Protocol::kUdp) {
          for (auto& other : paths) {
            if (!other->view.authenticated || other->socket != path->socket ||
                other->view.uid != path->view.uid ||
                other->view.protocol != Protocol::kUdp ||
                !peer_transport_internal::SameEndpoint(other->endpoint,
                                                      path->endpoint)) {
              continue;
            }
            auto& incoming = path->route == PeerRoute::kLan ? *other : *path;
            auto const& lan = path->route == PeerRoute::kLan ? *path : *other;
            if (!incoming.outgoing && incoming.route == PeerRoute::kDirectIp &&
                lan.route == PeerRoute::kLan && !lan.discovery_instance.empty()) {
              incoming.route = PeerRoute::kLan;
              incoming.view.route = PeerRoute::kLan;
            }
          }
        }
#  endif
        path->view.connected = !AE_ENABLE_PING;
        path->received = Clock::now();
        path->published = true;
        path->services = {};
        Publish();
      }
      return;
    }
    auto message = path->session->Unprotect(packet);
    if (!message) {
      // An exact replay of the final handshake flight only resends its cached
      // confirmation; it never re-enters identity or application processing.
      auto response = path->session->Receive(packet);
      if (response) {
        SendPacket(*path, *response);
      }
      return;
    }
    path->received = Clock::now();
    if (message->method == PeerSessionMethod::kPing) {
      std::uint64_t probe{};
      RxTimingConf timing;
      std::vector<PeerService> services;
      if (!PeerDecode(message->body, probe, timing, services) ||
          services.size() > 32) {
        return;
      }
      path->services = std::move(services);
      auto pong =
          path->session->Protect(PeerSessionMethod::kPong, message->body);
      if (pong) {
        SendPacket(*path, *pong);
      }
    } else if (message->method == PeerSessionMethod::kPong) {
      std::uint64_t number{};
      RxTimingConf timing;
      std::vector<PeerService> echoed_services;
      if (PeerDecode(message->body, number, timing, echoed_services)) {
#  if AE_ENABLE_PING
        if (path->ping && timing.interval == path->ping->interval() &&
            timing.rx_window == path->ping->rx_window()) {
          path->acknowledgements.Emit(number);
        }
#  endif
      }
    } else if (message->method == PeerSessionMethod::kPreferUdp) {
#  if AE_SUPPORT_TCP
      bool consent{};
      if (path->tcp && PeerDecode(message->body, consent)) {
        path->remote_consent = consent;
      }
#  endif
    } else if (message->method == PeerSessionMethod::kData) {
      ++path->view.statistics.received_messages;
      path->view.statistics.received_bytes += message->body.size();
      poll_busy = true;
      auto uid = path->view.uid;
      auto view = path->view;
      path_messages.Emit(uid, message->body, view);
      if (!stopped) {
        messages.Emit(uid, message->body, view.route);
      }
    }
  }
#  if AE_ENABLE_PING
  void OnProbe(Path& path, Ping::PingResult const& result) {
    path.ping_blocker.Reset();
    if (auto* error = std::get_if<Error<int>>(&result)) {
      if (path.probe_blocked) {
        // A full local write queue never put this probe on the path.
        path.next_ping = Now() + std::chrono::milliseconds{10};
        connectivity.ReportPeerServiceTime(path.schedule_id, path.next_ping);
        return;
      }
      ++path.view.statistics.probes_lost;
      path.probe_timed_out = true;
      ProbeOutcome(path, true);
      if (path.ping->interval() == Duration{}) {
        path.next_ping = Now() + path.selected_rtt + kLocalPresenceGuard;
      }
      if (error->error != 2) {
        path.hard_failed = true;
        path.view.connected = false;
      }
      Publish();
      return;
    }
    auto measured = std::holds_alternative<Ok<Duration>>(result)
                        ? std::get<Ok<Duration>>(result).value
                        : std::get<Ping::LateDuration>(result).duration;
    auto sample = measured.count();
    auto& stat = path.view.statistics;
    if (stat.rtt_us) {
      auto delta =
          sample > *stat.rtt_us ? sample - *stat.rtt_us : *stat.rtt_us - sample;
      stat.jitter_us = (stat.jitter_us * 3 + delta) / 4;
      stat.rtt_us = (*stat.rtt_us * 3 + sample) / 4;
    } else {
      stat.rtt_us = sample;
    }
    path.rtts.Add(measured);
    path.hard_failed = false;
    ++stat.probes_received;
    if (std::holds_alternative<Ok<Duration>>(result)) {
      ProbeOutcome(path, false);
    } else if (!path.probe_timed_out) {
      ++stat.probes_lost;
      ProbeOutcome(path, true);
    }
    path.view.receive_presence.ConfirmPong(
        path.ping->send_time(), path.ping->pong_time(), path.ping->interval(),
        path.ping->rx_window(), path.selected_rtt);
    path.view.connected = path.view.receive_presence.IsOnline(
        Now(), connectivity.offline_detection_timeout());
    if (path.ping->interval() == Duration{}) {
      path.next_ping = TimePoint::max();
      connectivity.ReportPeerServiceTime(path.schedule_id, path.next_ping);
    }
    Publish();
  }
  void UpdateProbe(Path& path) {
    auto now = Now();
    auto& presence = path.view.receive_presence;
    auto conf = connectivity.PeerRxTiming(path.view.uid);
    bool changed = conf.interval != presence.desired.interval ||
                   conf.rx_window != presence.desired.rx_window;
    presence.desired = conf;
    presence.config_change_pending |= changed;
    path.view.connected = Connected(path);
    auto policy = keep_backups.find(path.view.uid);
    auto* best = Best(path.view.uid);
    bool measuring_alternative = !path.view.statistics.probes_received;
#    if AE_SUPPORT_TCP
    if (best && best->view.protocol != path.view.protocol) {
      // Measure UDP while TCP serves data. Keep a reciprocal TCP session
      // serviceable until both peers' live route constraints permit retirement.
      measuring_alternative |= path.view.protocol == Protocol::kUdp ||
                               !path.consent_sent || !path.remote_consent;
    }
#    endif
    if (policy != keep_backups.end() && !policy->second && best &&
        best != &path && !measuring_alternative) {
      connectivity.RemovePeerServiceTime(path.schedule_id);
      return;
    }
    // Desired changes wait for the in-flight request, exactly like ServerPing.
    if (path.ping && path.ping->IsPending()) {
      return;
    }
    if (changed || (presence.config_change_pending && path.ping &&
                    (path.ping->interval() != conf.interval ||
                     path.ping->rx_window() != conf.rx_window))) {
      path.next_ping = now;
    }
    if (now < path.next_ping) {
      return;
    }
    path.ping_result.Reset();
    path.ping.reset();
    path.probe_timed_out = false;
    path.probe_blocked = false;
    path.selected_rtt =
        path.rtts.empty()
            ? std::chrono::duration_cast<Duration>(Clock::now() - path.created)
            : path.rtts.PercentileValue(presence.rtt_reliability_percentile);
    auto timeout = SaturatingAdd(path.selected_rtt, kLocalPresenceGuard);
    path.ping = std::make_unique<Ping>(
        context, path.acknowledgements,
        [this, &path](std::uint64_t number, Duration interval,
                      Duration window) {
          auto packet = path.session->Protect(
              PeerSessionMethod::kPing,
              PeerEncode(number, RxTimingConf{interval, window},
                         settings.services));
          auto outcome =
              packet ? TrySendPacket(path, *packet) : PeerSendResult::kError;
          if (outcome != PeerSendResult::kSent) {
            path.probe_blocked = outcome == PeerSendResult::kBlocked;
            return false;
          }
          ++path.view.statistics.probes_sent;
          return true;
        },
        conf.interval, conf.rx_window, timeout, true);
    auto weak = weak_from_this();
    path.ping_result = path.ping->result_event().Subscribe(
        [weak, &path](Ping::PingResult const& result) {
          if (auto self = weak.lock(); self && !self->stopped) {
            self->OnProbe(path, result);
          }
        });
    path.ping_blocker = connectivity.AcquireSuspendBlock();
    connectivity.OpenPeerRxWindow(path.schedule_id, now + conf.rx_window);
    path.next_ping =
        conf.interval > Duration{} ? now + conf.interval : TimePoint::max();
    connectivity.ReportPeerServiceTime(path.schedule_id, path.next_ping);
    path.ping->Start(now);
  }
#  endif
  void Poll() {
    poll_busy = false;
    auto const now = Clock::now();
    if (now - interface_scan > std::chrono::seconds{10}) {
      interface_scan = now;
      RefreshInterfaces();
      if (stopped) {
        return;
      }
    }

#  if AE_SUPPORT_LAN
    if (discovery) {
      for (unsigned i = 0; i < 64; ++i) {
        auto data = discovery->Receive();
        if (!data) {
          break;
        }
        OnDiscovery(*data);
        if (stopped) {
          return;
        }
      }
      if (now - announcement > std::chrono::seconds{2}) {
        announcement = now;
        Announce();
      }
    }
#  endif

    if (dial_due || now - direct_attempt > std::chrono::seconds{2}) {
      dial_due = false;
      direct_attempt = now;
      DialCandidates();
    }
#  if AE_SUPPORT_TCP
    PollTcp();
    if (stopped) {
      return;
    }
#  endif
    for (std::size_t index = 0; index < sockets.size(); ++index) {
      if (!sockets[index]) {
        continue;
      }
      for (unsigned i = 0; i < 256; ++i) {
        auto data = sockets[index]->Receive();
        if (!data) {
          break;
        }
        OnDatagram(index, *data);
        if (stopped) {
          return;
        }
      }
    }
    bool changed = false;
    auto expired =
        std::erase_if(registry.candidates_, [&](auto const& candidate) {
          auto found = candidate_seen.find(
              std::tuple{candidate.token, candidate.endpoint.address,
                         candidate.endpoint.port});
          return found == candidate_seen.end() ||
                 now - found->second > std::chrono::seconds{8};
        });
    std::erase_if(candidate_seen, [&](auto const& item) {
      return now - item.second > std::chrono::seconds{8};
    });
    changed |= expired != 0;
    for (auto& path : paths) {
#  if AE_SUPPORT_TCP
      if (path->tcp) {
        if (path->tcp->failed() || path->tcp->retiring() || path->hard_failed) {
          continue;
        }
        bool consent = path->view.authenticated &&
                       CanRetireTcp(path->view.uid, path->route);
        if (consent != path->consent_sent) {
          auto message = path->session->Protect(PeerSessionMethod::kPreferUdp,
                                                PeerEncode(consent));
          if (message && SendPacket(*path, *message)) {
            path->consent_sent = consent;
          }
        }
        if (consent && path->consent_sent && path->remote_consent) {
          if (path->udp_proven == Time{}) {
            path->udp_proven = now;
          }
          // Keep a brief overlap for return receipts. FIN follows every
          // complete accepted frame, including the unwritten tail of a partial
          // send.
          if (now - path->udp_proven >= std::chrono::milliseconds{500}) {
            path->tcp->Retire();
            changed = true;
            continue;
          }
        } else {
          path->udp_proven = {};
        }
      }
#  endif
      if (!path->session->ready()) {
        if (!path->punch_started) {
          continue;
        }
        if (path->view.protocol == Protocol::kUdp &&
            now - path->sent > std::chrono::milliseconds{250} &&
            !path->flight.empty() && path->attempts < 20) {
          RetryFlight(*path);
          path->sent = now;
          ++path->attempts;
        }
        continue;
      }
#  if AE_ENABLE_PING
      auto was_connected = path->view.connected;
      UpdateProbe(*path);
      changed |= was_connected != path->view.connected;
#  endif
    }
    auto removed = std::erase_if(paths, [&](auto const& path) {
#  if AE_SUPPORT_TCP
      if (path->tcp && path->tcp->retiring() && path->tcp->pending_write() &&
          !path->tcp->failed() && !path->hard_failed) {
        return false;
      }
#  endif
      bool remove =
#  if AE_SUPPORT_TCP
          (path->tcp && (path->tcp->failed() || path->hard_failed ||
                         (path->tcp->retiring() && path->udp_proven != Time{} &&
                          now - path->udp_proven > std::chrono::seconds{6}))) ||
#  endif
          path->session->failed() ||
          (!path->session->ready() &&
           now - path->created > (path->punch_started
                                      ? std::chrono::seconds{5}
                                      : std::chrono::seconds{10})) ||
          (path->session->ready() && !path->view.connected &&
           now - path->received >
               SaturatingAdd(
                   PresenceHardWait(
                       Duration{}, path->view.receive_presence.desired.interval,
                       path->view.receive_presence.desired.rx_window),
                   connectivity.offline_detection_timeout()));
      if (remove) {
        Archive(*path);
      }
      return remove;
    });
    if (changed || removed != 0) {
      Publish();
    }
  }
  PeerSendResult SendData(Path& path, DataBuffer const& data) {
    auto packet = path.session->Protect(PeerSessionMethod::kData, data);
    auto outcome =
        packet ? TrySendPacket(path, *packet) : PeerSendResult::kError;
    if (outcome == PeerSendResult::kSent) {
      ++path.view.statistics.sent_messages;
      path.view.statistics.sent_bytes += data.size();
    } else if (outcome == PeerSendResult::kError) {
      path.hard_failed = true;
      path.view.connected = false;
      Publish();
    }
    return outcome;
  }
  AeContext context;
  PeerIdentity& identity;
  PeerSettings settings;
  Key root;
  Ptr<ClientConnectivityPolicy> connectivity_owner;
  ClientConnectivityPolicy& connectivity;
  Uid instance{RandomPeerToken()};
  PeerRegistry registry;
  Event<void(Uid const&, DataBuffer const&, PeerRoute)> messages;
  Event<void(Uid const&, DataBuffer const&, PeerPath const&)> path_messages;
  Event<void(Uid const&, PeerDatagram const&)> rendezvous_datagrams;
  std::vector<std::unique_ptr<PeerUdp>> sockets;
  std::vector<Uid> socket_ids;
  std::vector<PunchLane> socket_lanes;
  std::vector<bool> required_pins;
  std::unique_ptr<PeerUdp> discovery;
#  if AE_SUPPORT_TCP
  std::vector<std::unique_ptr<PeerTcp>> listeners;
  std::vector<IncomingTcp> incoming_tcp;
#  endif
  std::vector<std::unique_ptr<Path>> paths;
  std::map<std::pair<Uid, std::uint8_t>, UdpPreference> udp_preferences;
  std::vector<PeerPath> retired;
  std::map<Uid, bool> keep_backups;
  std::map<Uid, std::uint8_t> tcp_policies;
  std::map<Uid, Uid> known_instances;
  std::map<std::tuple<Uid, Address, std::uint16_t>, Time> candidate_seen;
  Time announcement{};
  Time direct_attempt{};
  std::size_t dial_cursor{};
  bool dial_due{true};
  Time interface_scan{Clock::now()};
  TaskSubscription tick;
  bool stopped{};
};

PeerTransport::PeerTransport(AeContext context, PeerIdentity& identity,
                             PeerSettings const& settings, Key root,
                             Ptr<ClientConnectivityPolicy> const& connectivity)
    : impl_{std::make_unique<Impl>(context, identity, settings, std::move(root),
                                   connectivity)} {
  impl_->Schedule();
}
PeerTransport::~PeerTransport() { impl_->Stop(); }
void PeerTransport::SetKeepBackupChannels(Uid const& peer, bool enabled) {
  if (enabled) {
    impl_->keep_backups.erase(peer);
  } else {
    impl_->keep_backups[peer] = false;
  }
}
void PeerTransport::SetTcpRoutePolicies(Uid const& peer,
                                        std::uint8_t policies) {
  if (policies) {
    impl_->tcp_policies[peer] = policies;
  } else {
    impl_->tcp_policies.erase(peer);
  }
  impl_->dial_due = true;
}
void PeerTransport::Connect(DirectPeer const& peer) {
#  if AE_SUPPORT_DIRECT_IP

  if (peer.uid.empty() || peer.endpoint.port == 0 ||
      peer.endpoint.address.Index() != AddrVersion::kIpV4) {
    Raise<std::invalid_argument>(
        "Direct peer requires a UID and an IPv4 endpoint");
  }
  auto& peers = impl_->settings.direct_peers;
  auto known = std::find_if(peers.begin(), peers.end(), [&](auto const& p) {
    return p.uid == peer.uid &&
           peer_transport_internal::SameEndpoint(p.endpoint, peer.endpoint);
  });
  if (known == peers.end()) {
    peers.push_back(peer);
  }
  // Keep a manual connection request across link loss and interface changes.
  impl_->dial_due = true;

#  else
  static_cast<void>(peer);
  Raise<std::logic_error>("Direct IP is disabled in this build");
#  endif
}
bool PeerTransport::Send(Uid const& uid, DataBuffer const& data, bool lan,
                         bool direct_ip, PeerRoute* selected_route,
                         bool hole_punching, PeerPath* sent_path, bool udp_only,
                         PeerSendResult* result) {
  auto impl = impl_;
  if (result) {
    *result = PeerSendResult::kError;
  }
  std::array<Impl::Path*, Impl::kMaxPaths> attempted{};
  std::size_t attempted_count{};
  // Backpressure tries another ready path without changing presence.
  // A failed immediate send tries the next already authenticated path.
  for (std::size_t i = 0; i < impl->paths.size() && !impl->stopped; ++i) {
    auto* path = impl->Best(
        uid, lan, direct_ip, hole_punching,
        std::span<Impl::Path* const>{attempted.data(), attempted_count},
        udp_only);
    if (!path) {
      return false;
    }
    if (attempted_count == attempted.size()) {
      return false;
    }
    attempted[attempted_count++] = path;
    auto const outcome = impl->SendData(*path, data);
    if (outcome == PeerSendResult::kSent) {
      if (result) {
        *result = outcome;
      }
      if (selected_route) {
        *selected_route = path->route;
      }
      if (sent_path) {
        *sent_path = path->view;
      }
      return true;
    }
    if (result && (outcome == PeerSendResult::kBlocked ||
                   (outcome == PeerSendResult::kTooLarge &&
                    *result != PeerSendResult::kBlocked))) {
      *result = outcome;
    }
  }
  return false;
}
bool PeerTransport::SendOnPath(Uid const& uid, Uid const& session,
                               DataBuffer const& data) {
  auto impl = impl_;
  for (auto const& path : impl->paths) {
    // A freshly authenticated ingress can carry its receipt before our first
    // scheduled Pong. The session identity and cipher still have to match.
#  if AE_SUPPORT_TCP
    if (path->tcp && path->tcp->retiring()) {
      continue;
    }
#  endif
    if (path->view.authenticated && !path->hard_failed &&
        path->view.uid == uid && path->view.session == session) {
      return impl->SendData(*path, data) == PeerSendResult::kSent;
    }
  }
  return false;
}
std::optional<PeerPath> PeerTransport::BestPath(Uid const& uid, bool lan,
                                                bool direct_ip,
                                                bool hole_punching) const {
  auto* path = impl_->Best(uid, lan, direct_ip, hole_punching);
  return path ? std::optional<PeerPath>{path->view} : std::nullopt;
}
PeerRegistry const& PeerTransport::registry() const {
  impl_->Publish(false);
  return impl_->registry;
}
Event<void(Uid const&, DataBuffer const&, PeerRoute)> const&
PeerTransport::message_event() const {
  return impl_->messages;
}
Event<void(Uid const&, DataBuffer const&, PeerPath const&)> const&
PeerTransport::path_message_event() const {
  return impl_->path_messages;
}
Event<void()> const& PeerTransport::changed_event() const {
  return impl_->registry.changed_event();
}
std::vector<AddressPort> PeerTransport::listen_endpoints() const {
  std::vector<AddressPort> result;
  for (auto const& listener : listen_interfaces()) {
    result.push_back(listener.endpoint);
  }
  return result;
}
std::vector<PeerListenEndpoint> PeerTransport::listen_interfaces() const {
  std::vector<PeerListenEndpoint> result;
  for (std::size_t i = 0; i < impl_->sockets.size(); ++i) {
    auto const& socket = impl_->sockets[i];
    if (!socket || impl_->socket_lanes[i] != PunchLane::kStandard) {
      continue;
    }
    PeerListenEndpoint endpoint{{socket->local(), socket->port()},
                                socket->interface_index(),
                                socket->interface_pinned()};
#  if AE_SUPPORT_TCP
    if (impl_->listeners[i]) {
      endpoint.tcp_listener = true;
      endpoint.tcp_interface_pinned = impl_->listeners[i]->interface_pinned();
    }
#  endif
    result.push_back(std::move(endpoint));
  }
  return result;
}
std::vector<PunchSocket> PeerTransport::punch_sockets() const {
#  if AE_SUPPORT_HOLE_PUNCH

  std::vector<PunchSocket> result;
  for (std::size_t i = 0; i < impl_->sockets.size(); ++i) {
    if (impl_->sockets[i]) {
      result.push_back({impl_->socket_ids[i],
                        impl_->socket_lanes[i],
                        {impl_->sockets[i]->local(), impl_->sockets[i]->port()},
                        impl_->sockets[i]->interface_index()});
    }
  }
  return result;

#  else
  return {};
#  endif
}
bool PeerTransport::SendRendezvous(Uid const& socket,
                                   AddressPort const& endpoint,
                                   DataBuffer const& data) {
#  if AE_SUPPORT_HOLE_PUNCH

  auto found =
      std::find(impl_->socket_ids.begin(), impl_->socket_ids.end(), socket);
  if (found == impl_->socket_ids.end()) {
    return false;
  }
  auto index = static_cast<std::size_t>(found - impl_->socket_ids.begin());
  return impl_->sockets[index] && impl_->sockets[index]->Send(endpoint, data);

#  else
  static_cast<void>(socket);
  static_cast<void>(endpoint);
  static_cast<void>(data);
  return false;
#  endif
}
Event<void(Uid const&, PeerDatagram const&)> const&
PeerTransport::rendezvous_datagram_event() const {
  return impl_->rendezvous_datagrams;
}
bool PeerTransport::PreparePunch(PunchPlan const& plan) {
  return impl_->PreparePunch(plan);
}
bool PeerTransport::BeginPunch(PunchPlan const& plan) {
  return impl_->BeginPunch(plan);
}
bool PeerTransport::NeedsHolePunch(Uid const& uid) const {
#  if AE_SUPPORT_HOLE_PUNCH

  if (!impl_->identity.certified) {
    return false;
  }
  auto policy = impl_->keep_backups.find(uid);
  auto* best = impl_->Best(uid);
  return !impl_->Best(uid, false, false, true) &&
         (policy == impl_->keep_backups.end() || policy->second || !best ||
          best->view.protocol == Protocol::kTcp);

#  else
  static_cast<void>(uid);
  return false;
#  endif
}
OnlineType PeerTransport::OnlineTypes(Uid const* uid) const noexcept {
  auto result = OnlineType::kNone;
  for (auto const& path : impl_->paths) {
    auto const& view = path->view;
    if ((uid != nullptr && view.uid != *uid) || !view.authenticated ||
        !impl_->Connected(*path) ||
        !view.receive_presence.IsOnline(
            Now(), impl_->connectivity.offline_detection_timeout())) {
      continue;
    }
    auto type = view.route == PeerRoute::kLan ? OnlineType::kLan
                : view.route == PeerRoute::kDirectIp
                    ? OnlineType::kDirectIp
                    : OnlineType::kHolePunching;
    result = result | type;
  }
  return result;
}
RxTimingConf PeerTransport::RxTiming(Uid peer) const {
  return impl_->connectivity.PeerRxTiming(peer);
}
PeerPresenceState PeerTransport::PresenceState(Uid uid) const noexcept {
  if (OnlineTypes(&uid) != OnlineType::kNone) {
    return PeerPresenceState::kOnline;
  }
  auto known = [&](PeerPath const& path) {
    return path.uid == uid && path.authenticated &&
           path.statistics.probes_received != 0;
  };
  if (std::any_of(impl_->paths.begin(), impl_->paths.end(),
                  [&](auto const& path) { return known(path->view); }) ||
      std::any_of(impl_->retired.begin(), impl_->retired.end(), known)) {
    return PeerPresenceState::kOffline;
  }
  return PeerPresenceState::kUnknown;
}
Duration PeerTransport::OfflineDetectionTimeout() const {
  return impl_->connectivity.offline_detection_timeout();
}
}  // namespace ae
#endif
