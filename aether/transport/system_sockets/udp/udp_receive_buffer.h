// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_RECEIVE_BUFFER_H_
#define AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_RECEIVE_BUFFER_H_

#ifdef _WIN32
#  include <winsock2.h>
#else
#  include <sys/socket.h>
#endif

namespace ae::udp_socket_internal {
#ifdef _WIN32
using NativeSocket = SOCKET;
#else
using NativeSocket = int;
#endif

// The kernel may cap or double the request. Report its actual accounting limit.
inline int ConfigureReceiveBuffer(NativeSocket socket, int requested) {
  auto read_size = [socket]() {
    int size{};
#ifdef _WIN32
    int length = sizeof size;
#else
    socklen_t length = sizeof size;
#endif
    return getsockopt(socket, SOL_SOCKET, SO_RCVBUF,
                      reinterpret_cast<char*>(&size), &length) == 0
               ? size
               : -1;
  };
  auto const current = read_size();
  if (current >= requested) {
    return current;
  }
  auto set_size = [socket](int size) {
    return setsockopt(socket, SOL_SOCKET, SO_RCVBUF,
                      reinterpret_cast<char const*>(&size), sizeof size) == 0;
  };
  constexpr int kFallback = 512 * 1024;
  if (!set_size(requested) && requested > kFallback && current < kFallback) {
    set_size(kFallback);
  }
  return read_size();
}
}  // namespace ae::udp_socket_internal
#endif  // AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_RECEIVE_BUFFER_H_
