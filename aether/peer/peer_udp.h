// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_PEER_PEER_UDP_H_
#define AETHER_PEER_PEER_UDP_H_
#include <memory>
#include <optional>
#include <tuple>
#include <vector>
#include "aether/peer/peer_types.h"
#if AE_SUPPORT_P2P
namespace ae {
struct PeerDatagram {
  AddressPort source;
  DataBuffer data;
};
struct PeerInterface {
  Address address;
  std::uint32_t index{};
  bool operator==(PeerInterface const&) const = default;
  bool operator<(PeerInterface const& other) const {
    return std::tie(address, index) < std::tie(other.address, other.index);
  }
};
namespace peer_udp_internal {
void NormalizeInterfaces(std::vector<PeerInterface>& interfaces);
bool AddressOverlaps(std::vector<PeerInterface> const& interfaces,
                     Address const& address);
}  // namespace peer_udp_internal
enum class PeerSendResult { kSent, kBlocked, kError, kTooLarge };
inline constexpr std::size_t kPeerWireBudget = 1400;
// Native peer sockets currently support unicast IPv4. Loopback is host-local.
bool PeerAddressesCompatible(Address const& local, Address const& remote);
class PeerUdp {
 public:
  static std::vector<Address> Interfaces();
  static std::vector<PeerInterface> ActiveInterfaces();
  PeerUdp(Address local, std::uint16_t port, bool discovery = false,
          bool no_fragment = false, std::uint32_t interface_index = 0,
          bool require_pin = false);
  ~PeerUdp();
  PeerUdp(PeerUdp const&) = delete;
  PeerUdp& operator=(PeerUdp const&) = delete;
  bool Send(AddressPort const& remote, DataBuffer const& data);
  PeerSendResult TrySend(AddressPort const& remote, DataBuffer const& data);
#  if AE_SUPPORT_LAN
  bool Announce(std::uint16_t port, DataBuffer const& data);
#  endif
  std::optional<PeerDatagram> Receive();
  Address const& local() const { return local_; }
  std::uint32_t interface_index() const { return interface_index_; }
  bool interface_pinned() const { return interface_pinned_; }
  std::uint16_t port() const;

 private:
  friend struct PeerUdpTestHelper;
  static PeerSendResult ClassifySendFailure(int error);
  struct Impl;
  std::unique_ptr<Impl> impl_;
  Address local_;
  std::uint32_t interface_index_{};
  bool interface_pinned_{};
};
}  // namespace ae
#endif
#endif
