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

#ifndef AETHER_TRANSPORT_SYSTEM_SOCKETS_SOCKETS_WIN_UDP_SOCKET_H_
#define AETHER_TRANSPORT_SYSTEM_SOCKETS_SOCKETS_WIN_UDP_SOCKET_H_

#include "aether/config.h"
#include "aether/transport/system_sockets/sockets/win_socket.h"  // IWYU pragma: keep

#if AE_SUPPORT_UDP && WIN_SOCKET_ENABLED

#  include <array>
#  include <memory>

namespace ae {
class WinUdpSocket final : public WinSocket {
 public:
  explicit WinUdpSocket(Ptr<IPoller> const& poller);
  ~WinUdpSocket() override;

  ISocket& Connect(AddressPort const& destination,
                   ConnectedCb connected_cb) override;

  struct ConcurrentSendState {
    // 0 pending, 1 successful completion, 2 failed completion.
    std::atomic<unsigned> status{0};
    std::size_t transferred{0};
  };
  using ConcurrentSendHandle = std::shared_ptr<ConcurrentSendState>;

  std::optional<std::size_t> SendConcurrent(Span<std::uint8_t> data,
                                            ConcurrentSendHandle& handle);
  void Disconnect() override;

 protected:
  void PollEvent(LPOVERLAPPED overlapped) override;

 private:
  struct ConcurrentSendSlot {
    OVERLAPPED overlapped{};
    DataBuffer data;
    ConcurrentSendHandle state;
    bool was_pending{};
  };
  std::array<ConcurrentSendSlot, 8> concurrent_sends_{};
  std::size_t concurrent_limit_{1};
  std::size_t concurrent_active_{0};
  std::size_t peak_active_{}, pending_active_{}, peak_pending_{};
  std::size_t large_active_{}, large_pending_{}, peak_large_{},
      peak_large_pending_{};
  std::uint64_t large_posted_{};
  std::uint64_t posted_{}, completed_{}, failed_{};
};
}  // namespace ae
#endif

#endif  // AETHER_TRANSPORT_SYSTEM_SOCKETS_SOCKETS_WIN_UDP_SOCKET_H_
