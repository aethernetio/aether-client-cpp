/*
 * Copyright 2025 Aethernet Inc.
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

#include "aether/transport/system_sockets/sockets/win_udp_socket.h"
#if AE_SUPPORT_UDP && defined WIN_SOCKET_ENABLED

#  include <winsock2.h>
#  include <ws2def.h>
#  include <ws2ipdef.h>
#  include <ws2tcpip.h>
#  include <algorithm>
#  include <cstdio>
#  include "aether/transport/system_sockets/udp/udp_send_experiment.h"
#  if AE_BENCH_TCP_PROXY
#    include <cstdlib>
#    include <cstring>
#  endif

#  include "aether-miscpp/misc/defer.h"
#  include "aether/transport/system_sockets/sockets/get_sock_addr.h"
#  include "aether/transport/system_sockets/udp/udp_receive_buffer.h"

#  include "aether/tele.h"

namespace ae {

// Keep accepting complete datagrams from older cloud servers during rollout.
static constexpr std::size_t kWinUdpRecvDatagramBufferBytes = 65536;

WinUdpSocket::WinUdpSocket(Ptr<IPoller> const& poller)
    : WinSocket{*poller, kWinUdpRecvDatagramBufferBytes} {
  bool created = false;

  // ::socket() sets WSA_FLAG_OVERLAPPED by default that allows us to use iocp
  auto sock = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (sock == INVALID_SOCKET) {
    AETHER_TELED_ERROR("Got socket creation error {}", WSAGetLastError());
    return;
  }
  // close socket on error
  ae_defer[&] {
    if (!created) {
      ::closesocket(sock);
    }
  };

  DWORD const dont_fragment = TRUE;
  if (::setsockopt(sock, IPPROTO_IP, IP_DONTFRAGMENT,
                   reinterpret_cast<char const*>(&dont_fragment),
                   sizeof(dont_fragment)) == SOCKET_ERROR) {
    AETHER_TELED_ERROR("Cannot disable UDP fragmentation {}", WSAGetLastError());
    return;
  }

  [[maybe_unused]] auto const effective =
      udp_socket_internal::ConfigureReceiveBuffer(
          sock, AE_UDP_SOCKET_RECEIVE_BUFFER_BYTES);
  AETHER_TELED_DEBUG("UDP receive buffer requested {} effective {}",
                     AE_UDP_SOCKET_RECEIVE_BUFFER_BYTES, effective);
  int send_buffer = AE_SOCKET_SEND_BUFFER_BYTES;
  if (::setsockopt(sock, SOL_SOCKET, SO_SNDBUF,
                   reinterpret_cast<char const*>(&send_buffer),
                   sizeof(send_buffer)) == SOCKET_ERROR) {
    AETHER_TELED_ERROR("Cannot set UDP send buffer {}", WSAGetLastError());
    return;
  }
  // make socket non-blocking
  u_long nonblocking = 1;
  if (auto res = ::ioctlsocket(sock, static_cast<long>(FIONBIO), &nonblocking);
      res == SOCKET_ERROR) {
    AETHER_TELED_ERROR("Socket make non-blocking error {}", WSAGetLastError());
    return;
  }

  // Dedicated completion events also permit draining cancellation during
  // shutdown.
  concurrent_limit_ = udp_send_experiment::ActiveLimit();
  recv_overlapped_.hEvent = WSACreateEvent();
  if (recv_overlapped_.hEvent == WSA_INVALID_EVENT) return;
  for (std::size_t i = 0; i < concurrent_limit_; ++i) {
    concurrent_sends_[i].overlapped.hEvent = WSACreateEvent();
    if (concurrent_sends_[i].overlapped.hEvent == WSA_INVALID_EVENT) return;
  }
  created = true;
  socket_ = sock;
}

WinUdpSocket::~WinUdpSocket() {
  Disconnect();
  if (recv_overlapped_.hEvent != nullptr &&
      recv_overlapped_.hEvent != WSA_INVALID_EVENT) {
    WSACloseEvent(recv_overlapped_.hEvent);
    recv_overlapped_.hEvent = nullptr;
  }
  for (auto& slot : concurrent_sends_) {
    if (slot.overlapped.hEvent != nullptr &&
        slot.overlapped.hEvent != WSA_INVALID_EVENT) {
      WSACloseEvent(slot.overlapped.hEvent);
    }
  }
}

std::optional<std::size_t> WinUdpSocket::SendConcurrent(
    Span<std::uint8_t> data, ConcurrentSendHandle& handle) {
  if (handle != nullptr) {
    auto const status = handle->status.load(std::memory_order_acquire);
    if (status == 0) {
      return 0;
    }
    return status == 1 ? std::optional{handle->transferred} : std::nullopt;
  }
  auto lock = std::scoped_lock{socket_lock_};
  if (socket_ == INVALID_SOCKET) {
    return std::nullopt;
  }
  if (concurrent_active_ >= concurrent_limit_) {
    return 0;
  }
  auto const it =
      std::find_if(concurrent_sends_.begin(), concurrent_sends_.end(),
                   [](auto const& slot) { return !slot.state; });
  assert(it != concurrent_sends_.end());
  auto& slot = *it;
  auto const event = slot.overlapped.hEvent;
  slot.overlapped = OVERLAPPED{};
  slot.overlapped.hEvent = event;
  WSAResetEvent(event);
  slot.data.assign(data.begin(), data.end());
  slot.state = std::make_shared<ConcurrentSendState>();
  handle = slot.state;
  ++concurrent_active_;
  slot.was_pending = false;
  auto buffer = WSABUF{static_cast<ULONG>(slot.data.size()),
                       reinterpret_cast<char*>(slot.data.data())};
  auto const result =
      WSASend(socket_, &buffer, 1, nullptr, 0, &slot.overlapped, nullptr);
  auto const error = result == SOCKET_ERROR ? WSAGetLastError() : 0;

  if (result == SOCKET_ERROR && error != WSA_IO_PENDING) {
    --concurrent_active_;
    ++failed_;
    slot.state->status.store(2, std::memory_order_release);
    slot.state.reset();
    slot.data.clear();
    return std::nullopt;
  }
  ++posted_;
  peak_active_ = std::max(peak_active_, concurrent_active_);
  if (slot.data.size() >= 900) {
    ++large_posted_;
    peak_large_ = std::max(peak_large_, ++large_active_);
  }
  if (error == WSA_IO_PENDING) {
    slot.was_pending = true;
    peak_pending_ = std::max(peak_pending_, ++pending_active_);
    if (slot.data.size() >= 900) {
      peak_large_pending_ = std::max(peak_large_pending_, ++large_pending_);
    }
  }
  // Even synchronous success has an IOCP completion. Reuse the OVERLAPPED only
  // after that notification, and report success only after it is consumed.
  return 0;
}

void WinUdpSocket::PollEvent(LPOVERLAPPED overlapped) {
  auto const it =
      std::find_if(concurrent_sends_.begin(), concurrent_sends_.end(),
                   [overlapped](auto const& slot) {
                     return &slot.overlapped == overlapped;
                   });
  if (it == concurrent_sends_.end()) {
    WinSocket::PollEvent(overlapped);
    return;
  }
  {
    auto lock = std::scoped_lock{socket_lock_};
    auto& slot = *it;
    if (!slot.state) {
      return;
    }
    DWORD transferred = 0;
    DWORD flags = 0;
    auto const result = WSAGetOverlappedResult(socket_, &slot.overlapped,
                                               &transferred, false, &flags);
    if (!result && WSAGetLastError() == WSA_IO_INCOMPLETE) return;
    auto const success = result != FALSE && transferred == slot.data.size();
    slot.state->transferred = transferred;
    slot.state->status.store(success ? 1u : 2u, std::memory_order_release);
    --concurrent_active_;
    if (slot.was_pending) --pending_active_;
    if (slot.data.size() >= 900) {
      --large_active_;
      if (slot.was_pending) --large_pending_;
    }
    if (success)
      ++completed_;
    else
      ++failed_;
    slot.state.reset();
    slot.data.clear();
  }
  OnWrite();
}

void WinUdpSocket::Disconnect() {
  if (socket_ == INVALID_SOCKET) {
    return;
  }
  // Remove waits for an in-progress poller callback. Do not hold socket_lock_
  // while obtaining the poller's lock (callbacks take them in reverse order).
  poller_->Remove(socket_);
  auto lock = std::scoped_lock{socket_lock_};
  for (auto& slot : concurrent_sends_) {
    if (!slot.state) {
      continue;
    }
    CancelIoEx(reinterpret_cast<HANDLE>(socket_), &slot.overlapped);
    DWORD transferred = 0;
    DWORD flags = 0;
    auto const result = WSAGetOverlappedResult(socket_, &slot.overlapped,
                                               &transferred, true, &flags);
    auto const success = result != FALSE && transferred == slot.data.size();
    slot.state->transferred = transferred;
    slot.state->status.store(success ? 1u : 2u, std::memory_order_release);
    --concurrent_active_;
    if (slot.was_pending) --pending_active_;
    if (success)
      ++completed_;
    else
      ++failed_;
    slot.state.reset();
    slot.data.clear();
  }
  // A read may still own WinSocket's receive buffer after the poller callback
  // has been removed. Drain that cancellation before destruction as well.
  if (is_recv_pending_.load()) {
    CancelIoEx(reinterpret_cast<HANDLE>(socket_), &recv_overlapped_);
    DWORD transferred = 0;
    DWORD flags = 0;
    WSAGetOverlappedResult(socket_, &recv_overlapped_, &transferred, true,
                           &flags);
    is_recv_pending_ = false;
  }

  char directory[768]{};
  auto const length = GetEnvironmentVariableA("AEROFILES_ADAPTIVE_TRACE_DIR",
                                              directory, sizeof(directory));
  if (length && length < sizeof(directory) && (posted_ || failed_)) {
    char path[1024]{};
    static std::atomic<unsigned> serial{};
    std::snprintf(path, sizeof(path), "%s/udp-send-%lu-%u.csv", directory,
                  GetCurrentProcessId(), ++serial);
    std::FILE* file{};
    if (fopen_s(&file, path, "w") == 0 && file) {
      sockaddr_in peer{};
      int peer_size = sizeof(peer);
      char address[INET_ADDRSTRLEN]{};
      if (getpeername(socket_, reinterpret_cast<sockaddr*>(&peer),
                      &peer_size) == 0) {
        InetNtopA(AF_INET, &peer.sin_addr, address, sizeof(address));
      }
      std::fprintf(file,
                   "peer,port,limit,posted,completed,failed,peak_active,peak_"
                   "iopending,posted_ge900,peak_active_ge900,peak_iopending_"
                   "ge900\n%s,%u,%zu,%llu,%llu,%llu,%zu,%zu,%llu,%zu,%zu\n",
                   address, static_cast<unsigned>(ntohs(peer.sin_port)),
                   concurrent_limit_, static_cast<unsigned long long>(posted_),
                   static_cast<unsigned long long>(completed_),
                   static_cast<unsigned long long>(failed_), peak_active_,
                   peak_pending_,
                   static_cast<unsigned long long>(large_posted_), peak_large_,
                   peak_large_pending_);
      std::fclose(file);
    }
  }
  closesocket(socket_);
  socket_ = INVALID_SOCKET;
}

ISocket& WinUdpSocket::Connect(AddressPort const& destination,
                               ConnectedCb connected_cb) {
  assert(socket_ != INVALID_SOCKET);

  ConnectionState connection_state{ConnectionState::kNone};

  ae_defer[&]() {
    Poll();
    connected_cb(connection_state);
  };

  {
    auto lock = std::scoped_lock{socket_lock_};

    auto addr = GetSockAddr(destination);
#  if AE_BENCH_TCP_PROXY
    // Private benchmark relay: one loopback control datagram binds this socket
    // to its real endpoint. Subsequent datagrams retain their original bytes.
    unsigned char relay_header[6]{};
    char relay_port[16]{};
    auto const relay_length = GetEnvironmentVariableA(
        "AE_BENCH_UDP_PROXY_PORT", relay_port, sizeof(relay_port));
    bool const relayed = relay_length > 0;
    if (relayed) {
      char* end{};
      auto port = std::strtoul(relay_port, &end, 10);
      if (relay_length >= sizeof(relay_port) || !port || port > 65535 || *end ||
          addr.data.ipv4.sin_family != AF_INET) {
        connection_state = ConnectionState::kConnectionFailed;
        return *this;
      }
      std::memcpy(relay_header, &addr.data.ipv4.sin_addr.s_addr, 4);
      std::memcpy(relay_header + 4, &addr.data.ipv4.sin_port, 2);
      addr.data.ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.data.ipv4.sin_port = htons(static_cast<unsigned short>(port));
    }
#  endif
    auto res =
        connect(socket_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (res == SOCKET_ERROR) {
      AETHER_TELED_ERROR("Socket connect error {}", WSAGetLastError());
      connection_state = ConnectionState::kConnectionFailed;
      return *this;
    }
#  if AE_BENCH_TCP_PROXY
    if (relayed && send(socket_, reinterpret_cast<char const*>(relay_header),
                        static_cast<int>(sizeof(relay_header)),
                        0) != static_cast<int>(sizeof(relay_header))) {
      connection_state = ConnectionState::kConnectionFailed;
      return *this;
    }
#  endif
  }

  if (!RequestRecv()) {
    AETHER_TELED_ERROR("Request receive failed!");
    connection_state = ConnectionState::kConnectionFailed;
    return *this;
  }

  connection_state = ConnectionState::kConnected;
  return *this;
}
}  // namespace ae
#endif
