// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/config.h"
#if AE_SUPPORT_P2P && AE_SUPPORT_TCP
#  include "aether/peer/peer_native_socket.h"
#  ifndef _WIN32
#    include <netinet/tcp.h>
#    include <poll.h>
#    include <cerrno>
#  endif
#  include <array>
#  include <utility>
#  include "aether/peer/peer_tcp.h"
#  include "aether/vector_buffer.h"

namespace ae {
namespace peer_tcp_internal {
namespace net = peer_native_socket_internal;
bool PendingError() {
#  ifdef _WIN32
  auto const error = WSAGetLastError();
  return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS ||
         error == WSAEALREADY || error == WSAEINTR || error == WSAENOBUFS;
#  else
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS ||
         errno == EALREADY || errno == EINTR || errno == ENOBUFS;
#  endif
}
// A nonblocking connect reports SO_ERROR only after the socket signals.
int ConnectReady(net::Socket socket) {
#  ifdef _WIN32
  fd_set writable, errors;
  FD_ZERO(&writable);
  FD_ZERO(&errors);
  FD_SET(socket, &writable);
  FD_SET(socket, &errors);
  timeval timeout{};
  return select(0, nullptr, &writable, &errors, &timeout);
#  else
  pollfd fd{socket, POLLOUT, 0};
  return poll(&fd, 1, 0);
#  endif
}
}  // namespace peer_tcp_internal

struct PeerTcp::Impl {
  using Socket = peer_native_socket_internal::Socket;
  using AddrLength = peer_native_socket_internal::AddrLength;
  enum class State { kConnecting, kOpen, kListening, kFailed };
  explicit Impl(Socket handle) : socket{handle} {}
  ~Impl() {
    if (socket != peer_native_socket_internal::kInvalid) {
      peer_native_socket_internal::Close(socket);
    }
  }
  static std::unique_ptr<Impl> Open(AddressPort const& bind_address,
                                    bool listener, std::uint32_t index,
                                    bool require_pin) {
    namespace net = peer_native_socket_internal;
    if (bind_address.address.Index() != AddrVersion::kIpV4) {
      return {};
    }
    net::Initialize();
    auto impl =
        std::make_unique<Impl>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (impl->socket == net::kInvalid || !impl->Configure()) {
      return {};
    }
    impl->interface_index = index;
    impl->pinned = net::PinInterface(impl->socket, index, false);
    impl->require_pin = require_pin;
    if (require_pin && !impl->pinned) {
      return {};
    }
    if (listener) {
      int const one = 1;
#  ifdef _WIN32
      constexpr int reuse = SO_EXCLUSIVEADDRUSE;
#  else
      constexpr int reuse = SO_REUSEADDR;
#  endif
      if (setsockopt(impl->socket, SOL_SOCKET, reuse,
                     reinterpret_cast<char const*>(&one), sizeof one) != 0) {
        return {};
      }
    }
    auto local = net::ToNative(bind_address);
    if (bind(impl->socket, reinterpret_cast<sockaddr*>(&local), sizeof local) !=
        0) {
      return {};
    }
    AddrLength len = sizeof local;
    if (getsockname(impl->socket, reinterpret_cast<sockaddr*>(&local), &len) !=
        0) {
      return {};
    }
    impl->local = {net::FromNative(local.sin_addr), ntohs(local.sin_port)};
    return impl;
  }
  bool Configure() const {
    int const one = 1;
#  if defined(SO_NOSIGPIPE)
    if (setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE,
                   reinterpret_cast<char const*>(&one), sizeof one) != 0) {
      return false;
    }
#  endif
    return peer_native_socket_internal::NonBlocking(socket) &&
           setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
                      reinterpret_cast<char const*>(&one), sizeof one) == 0;
  }
  // Input is bounded before allocating a record, including unauthenticated
  // handshakes. PacketSize is the same prefix used by the SDK TCP transport.
  std::optional<DataBuffer> Pop() {
    if (input.empty()) {
      return {};
    }
    VectorBuffer<PacketSize> buffer{input};
    std::size_t length{};
    if (!buffer.Read(seri::SizeReadTag{length})) {
      if (input.size() >= PacketSize::kMaxWireBytes) {
        state = State::kFailed;
      }
      return {};
    }
    if (length == 0 || length > kPeerWireBudget) {
      state = State::kFailed;
      return {};
    }
    if (input.size() - buffer.read_offset < length) {
      return {};
    }
    auto first =
        input.begin() + static_cast<std::ptrdiff_t>(buffer.read_offset);
    auto end = first + static_cast<std::ptrdiff_t>(length);
    DataBuffer result(first, end);
    input.erase(input.begin(), end);
    return result;
  }
  Socket socket;
  State state{State::kOpen};
  AddressPort local{}, remote{};
  std::uint32_t interface_index{};
  bool pinned{}, require_pin{};
  DataBuffer input, output;
  std::size_t sent{};
  bool retire_requested{}, write_closed{}, read_closed{};
};

PeerTcp::PeerTcp(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
PeerTcp::~PeerTcp() = default;
std::size_t PeerTcp::FramedSize(std::size_t size) {
  std::uint8_t prefix[PacketSize::kMaxWireBytes];
  return size + PacketSize{size}.Serialize(prefix);
}
std::unique_ptr<PeerTcp> PeerTcp::Listen(AddressPort const& local,
                                         std::uint32_t interface_index,
                                         bool require_pin) {
  auto impl = Impl::Open(local, true, interface_index, require_pin);
  if (!impl || listen(impl->socket, 16) != 0) {
    return {};
  }
  impl->state = Impl::State::kListening;
  return std::unique_ptr<PeerTcp>{new PeerTcp{std::move(impl)}};
}
std::unique_ptr<PeerTcp> PeerTcp::Dial(Address const& local,
                                       AddressPort const& remote,
                                       std::uint32_t interface_index,
                                       bool require_pin) {
  if (!remote.port || !PeerAddressesCompatible(local, remote.address)) {
    return {};
  }
  auto impl = Impl::Open({local, 0}, false, interface_index, require_pin);
  if (!impl) {
    return {};
  }
  auto dest = peer_native_socket_internal::ToNative(remote);
  if (connect(impl->socket, reinterpret_cast<sockaddr*>(&dest), sizeof dest) !=
      0) {
    if (!peer_tcp_internal::PendingError()) {
      return {};
    }
    impl->state = Impl::State::kConnecting;
  }
  impl->remote = remote;
  return std::unique_ptr<PeerTcp>{new PeerTcp{std::move(impl)}};
}
std::unique_ptr<PeerTcp> PeerTcp::Accept() {
  if (impl_->state != Impl::State::kListening) {
    return {};
  }
  sockaddr_in remote{};
  Impl::AddrLength len = sizeof remote;
  auto socket =
      accept(impl_->socket, reinterpret_cast<sockaddr*>(&remote), &len);
  if (socket == peer_native_socket_internal::kInvalid) {
    return {};
  }
  auto impl = std::make_unique<Impl>(socket);
  if (!impl->Configure()) {
    return {};
  }
  impl->interface_index = impl_->interface_index;
  impl->require_pin = impl_->require_pin;
  impl->pinned = peer_native_socket_internal::PinInterface(
      socket, impl->interface_index, false);
  if (impl->require_pin && !impl->pinned) {
    return {};
  }
  impl->local = impl_->local;
  impl->remote = {peer_native_socket_internal::FromNative(remote.sin_addr),
                  ntohs(remote.sin_port)};
  return std::unique_ptr<PeerTcp>{new PeerTcp{std::move(impl)}};
}
void PeerTcp::Progress() {
  if (impl_->state == Impl::State::kConnecting) {
    auto const ready = peer_tcp_internal::ConnectReady(impl_->socket);
    if (ready == 0 || (ready < 0 && peer_tcp_internal::PendingError())) {
      return;
    }
    int error = 0;
    Impl::AddrLength len = sizeof error;
    if (ready < 0 ||
        getsockopt(impl_->socket, SOL_SOCKET, SO_ERROR,
                   reinterpret_cast<char*>(&error), &len) != 0 ||
        error != 0) {
      impl_->state = Impl::State::kFailed;
      return;
    }
    impl_->state = Impl::State::kOpen;
  }
  if (impl_->state != Impl::State::kOpen) {
    return;
  }
  if (impl_->output.empty()) {
    if (impl_->retire_requested && !impl_->write_closed) {
#  ifdef _WIN32
      constexpr int how = SD_SEND;
#  else
      constexpr int how = SHUT_WR;
#  endif
      if (shutdown(impl_->socket, how) != 0) {
        impl_->state = Impl::State::kFailed;
      }
      impl_->write_closed = true;
    }
    return;
  }
#  ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_NOSIGNAL;
#  else
  constexpr int flags = 0;
#  endif
  auto sent =
      send(impl_->socket,
           reinterpret_cast<char const*>(impl_->output.data() + impl_->sent),
           static_cast<peer_native_socket_internal::SocketSize>(
               impl_->output.size() - impl_->sent),
           flags);
  if (sent <= 0) {
    if (sent == 0 || !peer_tcp_internal::PendingError()) {
      impl_->state = Impl::State::kFailed;
    }
    return;
  }
  impl_->sent += static_cast<std::size_t>(sent);
  if (impl_->sent == impl_->output.size()) {
    impl_->output.clear();
    impl_->sent = 0;
  }
}
PeerSendResult PeerTcp::TrySend(DataBuffer const& data) {
  if (data.empty() || data.size() > kPeerWireBudget) {
    return PeerSendResult::kTooLarge;
  }
  Progress();
  if (failed() || retiring() || impl_->state == Impl::State::kListening) {
    return PeerSendResult::kError;
  }
  if (pending_write()) {
    return PeerSendResult::kBlocked;
  }
  auto buffer = VectorBuffer<PacketSize>{impl_->output};
  buffer.Write(seri::SizeWriteTag{data.size()});
  buffer.Write(seri::DataWriteTag{data.data(), data.size()});
  Progress();
  return failed() ? PeerSendResult::kError : PeerSendResult::kSent;
}
std::optional<DataBuffer> PeerTcp::Receive() {
  Progress();
  if (impl_->state != Impl::State::kOpen || impl_->read_closed) {
    return {};
  }
  if (auto frame = impl_->Pop(); frame || failed()) {
    return frame;
  }
  std::array<char, 4096> bytes;
  auto count = recv(
      impl_->socket, bytes.data(),
      static_cast<peer_native_socket_internal::SocketSize>(bytes.size()), 0);
  if (count <= 0) {
    if (count == 0) {
      impl_->read_closed = true;
      Retire();
    } else if (!peer_tcp_internal::PendingError()) {
      impl_->state = Impl::State::kFailed;
    }
    return {};
  }
  auto first = reinterpret_cast<std::uint8_t const*>(bytes.data());
  impl_->input.insert(impl_->input.end(), first, first + count);
  return impl_->Pop();
}
void PeerTcp::Retire() {
  impl_->retire_requested = true;
  Progress();
}
bool PeerTcp::interface_pinned() const { return impl_->pinned; }
bool PeerTcp::retiring() const { return impl_->retire_requested; }
bool PeerTcp::failed() const {
  return impl_->state == Impl::State::kFailed ||
         (impl_->write_closed && impl_->read_closed);
}
bool PeerTcp::pending_write() const { return !impl_->output.empty(); }
AddressPort const& PeerTcp::local() const { return impl_->local; }
AddressPort const& PeerTcp::remote() const { return impl_->remote; }
}  // namespace ae
#endif  // AE_SUPPORT_P2P && AE_SUPPORT_TCP
