// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/config.h"
#if AE_SUPPORT_P2P
#  ifdef _WIN32
#    ifndef WIN32_LEAN_AND_MEAN
#      define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#      define NOMINMAX
#    endif
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <mswsock.h>
#    include <mstcpip.h>

#    include <iphlpapi.h>
#  else
#    include <arpa/inet.h>
#    include <fcntl.h>
#    include <ifaddrs.h>
#    include <net/if.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
#    include <unistd.h>
#    include <cerrno>
#  endif
#  include <algorithm>
#  include <cstdio>
#  include <cstdlib>
#  include <cstring>
#  include <stdexcept>
#  ifdef __ANDROID__
#    include <android/log.h>
#  endif
#  include "aether/peer/peer_native_socket.h"
#  include "aether/peer/peer_udp.h"
#  include "aether/peer/socket_ack_probe.h"
#  include "aether/transport/system_sockets/udp/udp_receive_buffer.h"
namespace ae {
namespace peer_native_socket_internal {
#  ifdef _WIN32
void Close(Socket socket) { closesocket(socket); }
void Initialize() {
  static auto const initialized = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  if (!initialized) {
    throw std::runtime_error("Peer Winsock startup failed");
  }
}
#  else
void Close(Socket socket) { close(socket); }
void Initialize() {}
#  endif
bool NonBlocking(Socket socket) {
#  ifdef _WIN32
  u_long enabled = 1;
  return ioctlsocket(socket, FIONBIO, &enabled) == 0;
#  else
  int flags = fcntl(socket, F_GETFL, 0);
  return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#  endif
}
bool PinInterface(Socket socket, std::uint32_t index,
                  [[maybe_unused]] bool udp) {
  if (!index) {
    return false;
  }
  [[maybe_unused]] auto set = [&](int level, int option, auto const& value) {
    return setsockopt(socket, level, option,
                      reinterpret_cast<char const*>(&value), sizeof value) == 0;
  };
#  if defined(_WIN32)
  // Winsock expects a network-order DWORD for its unicast egress selector.
  return set(IPPROTO_IP, IP_UNICAST_IF, htonl(index));
#  elif defined(__APPLE__) && defined(IP_BOUND_IF)
  return set(IPPROTO_IP, IP_BOUND_IF, index);
#  elif defined(__linux__)
#    ifdef SO_BINDTODEVICE
  char name[IF_NAMESIZE]{};
  if (if_indextoname(index, name)) {
    char bound[IF_NAMESIZE]{};
    socklen_t length = sizeof bound;
    // An accepted TCP socket may already inherit the device. Reapplying a
    // binding can require privileges even when the first binding did not.
    if ((getsockopt(socket, SOL_SOCKET, SO_BINDTODEVICE, bound, &length) == 0 &&
         std::strncmp(bound, name, sizeof bound) == 0) ||
        setsockopt(socket, SOL_SOCKET, SO_BINDTODEVICE, name,
                   static_cast<socklen_t>(std::strlen(name) + 1)) == 0) {
      return true;
    }
  }
#    endif
#    ifdef IP_UNICAST_IF
  // Linux unconnected UDP uses inet->uc_index. Native TCP route lookup uses
  // sk_bound_dev_if, so this option cannot stand in for a TCP device binding.
  return udp && set(IPPROTO_IP, IP_UNICAST_IF, htonl(index));
#    else
  return false;
#    endif
#  else
  return false;
#  endif
}
in_addr NativeAddress(Address const& address) {
  in_addr native{};
  auto const& ipv4 = std::get<IpV4Addr>(address);
  std::memcpy(&native, ipv4.ipv4_value, 4);
  return native;
}
Address FromNative(in_addr address) {
  IpV4Addr ipv4{};
  std::memcpy(ipv4.ipv4_value, &address, 4);
  return Address{ipv4};
}
sockaddr_in ToNative(AddressPort const& endpoint) {
  sockaddr_in result{};
  result.sin_family = AF_INET;
  result.sin_port = htons(endpoint.port);
  result.sin_addr = NativeAddress(endpoint.address);
  return result;
}
}  // namespace peer_native_socket_internal

struct PeerUdp::Impl {
  bool no_fragment{};
#  ifdef _WIN32
  LPFN_WSARECVMSG timed_read{};
#  endif
#  if AE_SUPPORT_LAN
  bool multicast{};
#  endif
  peer_native_socket_internal::Socket socket{
      peer_native_socket_internal::kInvalid};
  ~Impl() {
    if (socket != peer_native_socket_internal::kInvalid) {
      peer_native_socket_internal::Close(socket);
    }
  }
};
namespace peer_udp_internal {
void NormalizeInterfaces(std::vector<PeerInterface>& interfaces) {
  std::sort(interfaces.begin(), interfaces.end());
  interfaces.erase(std::unique(interfaces.begin(), interfaces.end()),
                   interfaces.end());
}
bool AddressOverlaps(std::vector<PeerInterface> const& interfaces,
                     Address const& address) {
  auto first =
      std::lower_bound(interfaces.begin(), interfaces.end(), address,
                       [](PeerInterface const& iface, Address const& key) {
                         return iface.address < key;
                       });
  return first != interfaces.end() && first->address == address &&
         ++first != interfaces.end() && first->address == address;
}
}  // namespace peer_udp_internal
std::vector<PeerInterface> PeerUdp::ActiveInterfaces() {
  peer_native_socket_internal::Initialize();
  std::vector<PeerInterface> addresses;
#  ifdef _WIN32
  ULONG length = 16384;
  std::vector<std::uint8_t> bytes(length);
  auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
  auto status = GetAdaptersAddresses(AF_INET, 0, nullptr, adapters, &length);
  if (status == ERROR_BUFFER_OVERFLOW) {
    bytes.resize(length);
    adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
    status = GetAdaptersAddresses(AF_INET, 0, nullptr, adapters, &length);
  }
  if (status == ERROR_NO_DATA) {
    return {};
  }
  if (status != NO_ERROR) {
    throw std::runtime_error("Cannot enumerate peer interfaces");
  }
  for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
    if (adapter->OperStatus != IfOperStatusUp) {
      continue;
    }
    for (auto* item = adapter->FirstUnicastAddress; item; item = item->Next) {
      if (item->Address.lpSockaddr &&
          item->Address.lpSockaddr->sa_family == AF_INET) {
        auto* native = reinterpret_cast<sockaddr_in*>(item->Address.lpSockaddr);
        if (adapter->IfIndex) {
          addresses.push_back(
              {peer_native_socket_internal::FromNative(native->sin_addr),
               adapter->IfIndex});
        }
      }
    }
  }
#  else
  ifaddrs* interfaces{};
  if (getifaddrs(&interfaces) != 0) {
    throw std::runtime_error("Cannot enumerate peer interfaces");
  }
  for (auto* item = interfaces; item; item = item->ifa_next) {
    if (item->ifa_addr && item->ifa_addr->sa_family == AF_INET &&
        (item->ifa_flags & IFF_UP) != 0) {
      auto* native = reinterpret_cast<sockaddr_in*>(item->ifa_addr);
      auto index = if_nametoindex(item->ifa_name);
      if (index) {
        addresses.push_back(
            {peer_native_socket_internal::FromNative(native->sin_addr), index});
      }
    }
  }
  freeifaddrs(interfaces);
#  endif
  peer_udp_internal::NormalizeInterfaces(addresses);
  return addresses;
}
std::vector<Address> PeerUdp::Interfaces() {
  std::vector<Address> addresses;
  for (auto const& iface : ActiveInterfaces()) {
    if (addresses.empty() || addresses.back() != iface.address) {
      addresses.push_back(iface.address);
    }
  }
  return addresses;
}
PeerUdp::PeerUdp(Address local, std::uint16_t port, bool discovery,
                 bool no_fragment, std::uint32_t interface_index,
                 bool require_pin)
    : impl_{std::make_unique<Impl>()},
      local_{std::move(local)},
      interface_index_{interface_index} {
#  if !AE_SUPPORT_LAN
  if (discovery) {
    throw std::invalid_argument("LAN is disabled in this build");
  }
#  endif

  peer_native_socket_internal::Initialize();
  if (local_.Index() != AddrVersion::kIpV4) {
    throw std::invalid_argument("Peer socket requires IPv4");
  }
  impl_->socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (impl_->socket == peer_native_socket_internal::kInvalid) {
    throw std::runtime_error("Cannot create peer UDP socket");
  }
  interface_pinned_ = peer_native_socket_internal::PinInterface(
      impl_->socket, interface_index, true);
  if (require_pin && !interface_pinned_) {
    throw std::runtime_error(
        "Cannot select UDP interface for an overlapping address");
  }
  auto set = [&](int level, int option, auto const& value) {
    return setsockopt(impl_->socket, level, option,
                      reinterpret_cast<char const*>(&value), sizeof value) == 0;
  };
#if defined(AE_PEER_UDP_DSCP)
  if (!discovery) {
    static_assert(AE_PEER_UDP_DSCP >= 0 && AE_PEER_UDP_DSCP < 64);
    static_cast<void>(set(IPPROTO_IP, IP_TOS, AE_PEER_UDP_DSCP << 2));
  }
#endif
  impl_->no_fragment = no_fragment;
  if (no_fragment) {
#  ifdef _WIN32
    bool const enabled = set(IPPROTO_IP, IP_DONTFRAGMENT, BOOL{TRUE});
#  elif defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
    bool const enabled = set(IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DO);
#  elif defined(IP_DONTFRAG)
    bool const enabled = set(IPPROTO_IP, IP_DONTFRAG, 1);
#  else
    bool const enabled = false;
#  endif
    if (!enabled) {
      throw std::runtime_error(
          "Cannot disable IPv4 fragmentation for peer UDP");
    }
  }
  int const receive_buffer =
      discovery ? 512 * 1024 : AE_UDP_SOCKET_RECEIVE_BUFFER_BYTES;
  [[maybe_unused]] auto const effective =
      udp_socket_internal::ConfigureReceiveBuffer(impl_->socket,
                                                  receive_buffer);
  int const send_buffer = std::max<int>(
      AE_SOCKET_SEND_BUFFER_BYTES, discovery ? 512 * 1024 : 8 * 1024 * 1024);
  if (!set(SOL_SOCKET, SO_SNDBUF, send_buffer) &&
      !set(SOL_SOCKET, SO_SNDBUF, AE_SOCKET_SEND_BUFFER_BYTES)) {
    throw std::runtime_error("Cannot set peer send buffer");
  }
#  if AE_SUPPORT_LAN
  int one = 1;
  if (discovery && !set(SOL_SOCKET, SO_REUSEADDR, one)) {
    throw std::runtime_error("Cannot share discovery socket");
  }
#  endif
  auto address = peer_native_socket_internal::ToNative({local_, port});
  if (bind(impl_->socket, reinterpret_cast<sockaddr*>(&address),
           sizeof address) != 0) {
    throw std::runtime_error("Cannot bind peer UDP socket");
  }
#  ifdef __ANDROID__
  constexpr bool trace_buffer = true;
#  elif defined(_WIN32)
  char trace[2]{};
  bool const trace_buffer = GetEnvironmentVariableA("AE_UDP_SOCKET_TRACE",
                                                    trace, sizeof trace) == 1 &&
                            trace[0] == '1';
#  else
  auto const* trace = std::getenv("AE_UDP_SOCKET_TRACE");
  bool const trace_buffer = trace && std::strcmp(trace, "1") == 0;
#  endif
  if (!discovery && trace_buffer) {
    char ip[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &address.sin_addr, ip, sizeof ip);
#  ifdef __ANDROID__
    __android_log_print(
        ANDROID_LOG_INFO, "AetherPeerUdp",
        "bind=%s:%u receive_buffer_target=%d receive_buffer_effective=%d", ip,
        static_cast<unsigned>(this->port()), receive_buffer, effective);
#  else
    std::fprintf(stderr,
                 "AetherPeerUdp bind=%s:%u receive_buffer_target=%d "
                 "receive_buffer_effective=%d\n",
                 ip, static_cast<unsigned>(this->port()), receive_buffer,
                 effective);
#  endif
  }
#  ifdef _WIN32
  if (socket_ack_probe::Selected(port)) {
    DWORD size = 0;
    GUID id = WSAID_WSARECVMSG;
    TIMESTAMPING_CONFIG config{TIMESTAMPING_FLAG_RX, 0};
    auto const status = WSAIoctl(impl_->socket, SIO_TIMESTAMPING, &config, sizeof config,
                                nullptr, 0, &size, nullptr, nullptr);
    bool const enabled = status == 0 &&
        WSAIoctl(impl_->socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id,
                 &impl_->timed_read, sizeof impl_->timed_read, &size, nullptr, nullptr) == 0;
    if (!enabled) impl_->timed_read = nullptr;
    std::fprintf(stderr, "SockAckTimestamp port=%u enabled=%d error=%d\n",
                 port, enabled, enabled ? 0 : WSAGetLastError());
  }
#  endif
  if (!peer_native_socket_internal::NonBlocking(impl_->socket)) {
    throw std::runtime_error("Cannot make peer socket nonblocking");
  }
#  if AE_SUPPORT_LAN
  unsigned char ttl = 1;
  unsigned char loop = 1;
  set(IPPROTO_IP, IP_MULTICAST_TTL, ttl);
  set(IPPROTO_IP, IP_MULTICAST_LOOP, loop);
  if (discovery) {
    bool joined = false;
    for (auto const& iface : ActiveInterfaces()) {
      auto group_addr = peer_native_socket_internal::ToNative(
          {Address{IpV4Addr{{239, 255, 46, 1}}}, 0});
#    ifdef _WIN32
      ip_mreq group{};
      group.imr_multiaddr = group_addr.sin_addr;
      group.imr_interface.s_addr = htonl(iface.index);
      joined |= set(IPPROTO_IP, IP_ADD_MEMBERSHIP, group);
#    elif defined(MCAST_JOIN_GROUP)
      group_req group{};
      group.gr_interface = iface.index;
#      ifdef __APPLE__
      group_addr.sin_len = sizeof group_addr;
#      endif
      std::memcpy(&group.gr_group, &group_addr, sizeof group_addr);
      joined |= set(IPPROTO_IP, MCAST_JOIN_GROUP, group);
#    else
      ip_mreqn group{};
      group.imr_multiaddr = group_addr.sin_addr;
      group.imr_ifindex = static_cast<int>(iface.index);
      joined |= set(IPPROTO_IP, IP_ADD_MEMBERSHIP, group);
#    endif
    }
    if (!joined) {
      throw std::runtime_error("Cannot join LAN discovery group");
    }
  } else {
    if (interface_index_) {
#    ifdef _WIN32
      auto iface = htonl(interface_index_);
#    else
      ip_mreqn iface{};
      iface.imr_ifindex = static_cast<int>(interface_index_);
      iface.imr_address = peer_native_socket_internal::NativeAddress(local_);
#    endif
      impl_->multicast = set(IPPROTO_IP, IP_MULTICAST_IF, iface);
    } else {
      auto iface = peer_native_socket_internal::NativeAddress(local_);
      impl_->multicast = set(IPPROTO_IP, IP_MULTICAST_IF, iface);
    }
  }
#  endif
}
PeerUdp::~PeerUdp() = default;
bool PeerAddressesCompatible(Address const& local, Address const& remote) {
  if (local.Index() != AddrVersion::kIpV4 ||
      remote.Index() != AddrVersion::kIpV4) {
    return false;
  }
  auto const a = std::get<IpV4Addr>(local).ipv4_value[0];
  auto const b = std::get<IpV4Addr>(remote).ipv4_value[0];
  return a != 0 && a < 224 && b != 0 && b < 224 && (a == 127) == (b == 127);
}
PeerSendResult PeerUdp::ClassifySendFailure(int error) {
#  ifdef _WIN32
  if (error == WSAEMSGSIZE) {
    return PeerSendResult::kTooLarge;
  }
  if (error == WSAEWOULDBLOCK || error == WSAENOBUFS || error == WSAEINTR) {
    return PeerSendResult::kBlocked;
  }
#  else
  if (error == EMSGSIZE) {
    return PeerSendResult::kTooLarge;
  }
  if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS ||
      error == EINTR) {
    return PeerSendResult::kBlocked;
  }
#  endif
  return PeerSendResult::kError;
}
bool PeerUdp::Send(AddressPort const& remote, DataBuffer const& data) {
  return TrySend(remote, data) == PeerSendResult::kSent;
}
PeerSendResult PeerUdp::TrySend(AddressPort const& remote,
                                DataBuffer const& data) {
  if (remote.address.Index() != AddrVersion::kIpV4 || remote.port == 0) {
    return PeerSendResult::kError;
  }
  if (data.size() > (impl_->no_fragment ? kPeerWireBudget : 65507)) {
    return PeerSendResult::kTooLarge;
  }
  auto address = peer_native_socket_internal::ToNative(remote);
  bool const trace = socket_ack_probe::Selected(remote.port);
  auto const started = trace ? socket_ack_probe::Tick() : 0;
  auto sent =
      sendto(impl_->socket, reinterpret_cast<char const*>(data.data()),
             static_cast<peer_native_socket_internal::SocketSize>(data.size()),
             0, reinterpret_cast<sockaddr*>(&address), sizeof address);
  if (sent < 0) {
#  ifdef _WIN32
    return ClassifySendFailure(WSAGetLastError());
#  else
    return ClassifySendFailure(errno);
#  endif
  }
  if (trace && static_cast<std::size_t>(sent) == data.size()) {
    auto const finished = socket_ack_probe::Tick();
    socket_ack_probe::Trace('S', socket_ack_probe::Key(data.data(), data.size()),
                            finished, started, data.size(), remote.port);
  }
  return static_cast<std::size_t>(sent) == data.size() ? PeerSendResult::kSent
                                                       : PeerSendResult::kError;
}
#  if AE_SUPPORT_LAN
bool PeerUdp::Announce(std::uint16_t port, DataBuffer const& data) {
  return impl_->multicast &&
         Send({Address{IpV4Addr{{239, 255, 46, 1}}}, port}, data);
}
#  endif
std::optional<PeerDatagram> PeerUdp::Receive() {
  std::array<char, 65536> bytes{};
  sockaddr_in source{};
#  ifdef _WIN32
  int length = sizeof source;
#  else
  socklen_t length = sizeof source;
#  endif
  std::int64_t received{};
  std::uint64_t kernel_at{};
  std::uint64_t returned_at{};
#  ifdef _WIN32
  if (impl_->timed_read) {
    alignas(WSACMSGHDR) char control[128]{};
    WSABUF payload{static_cast<ULONG>(bytes.size()), bytes.data()};
    WSAMSG message{reinterpret_cast<sockaddr*>(&source), sizeof source, &payload, 1,
                   {sizeof control, control}, 0};
    DWORD length_read{};
    received = impl_->timed_read(impl_->socket, &message, &length_read, nullptr, nullptr) == 0
        ? static_cast<std::int64_t>(length_read) : -1;
    if (received > 0) {
      returned_at = socket_ack_probe::Tick();
      for (auto* header = WSA_CMSG_FIRSTHDR(&message); header; header = WSA_CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SO_TIMESTAMP ||
            header->cmsg_len < WSA_CMSG_LEN(sizeof(std::uint64_t))) continue;
        std::uint64_t ticks{};
        std::memcpy(&ticks, WSA_CMSG_DATA(header), sizeof ticks);
        LARGE_INTEGER frequency{};
        if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0) {
          auto const scale = static_cast<std::uint64_t>(frequency.QuadPart);
          kernel_at = (ticks / scale) * 1000000 + (ticks % scale) * 1000000 / scale;
        }
        break;
      }
    }
  } else
#  endif
  {
    received = recvfrom(
        impl_->socket, bytes.data(),
        static_cast<peer_native_socket_internal::SocketSize>(bytes.size()), 0,
        reinterpret_cast<sockaddr*>(&source), &length);
    if (received > 0) returned_at = socket_ack_probe::Tick();
  }
  if (received <= 0) {
    return {};
  }
  socket_ack_probe::rx_key = 0;
  auto const remote_port = ntohs(source.sin_port);
  if (socket_ack_probe::Selected(remote_port)) {
    socket_ack_probe::rx_key = socket_ack_probe::Key(bytes.data(), static_cast<std::size_t>(received));
    socket_ack_probe::Trace('R', socket_ack_probe::rx_key, returned_at, kernel_at, static_cast<std::size_t>(received), remote_port);
  }
  PeerDatagram packet;
  packet.source = {peer_native_socket_internal::FromNative(source.sin_addr),
                   ntohs(source.sin_port)};
  auto* first = reinterpret_cast<std::uint8_t*>(bytes.data());
  packet.data.assign(first, first + received);
  return packet;
}
std::uint16_t PeerUdp::port() const {
  sockaddr_in address{};
#  ifdef _WIN32
  int length = sizeof address;
#  else
  socklen_t length = sizeof address;
#  endif
  if (getsockname(impl_->socket, reinterpret_cast<sockaddr*>(&address),
                  &length) != 0) {
    throw std::runtime_error("Cannot query peer UDP port");
  }
  return ntohs(address.sin_port);
}
}  // namespace ae
#endif
