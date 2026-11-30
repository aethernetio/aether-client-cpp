// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_PEER_PEER_NATIVE_SOCKET_H_
#define AETHER_PEER_PEER_NATIVE_SOCKET_H_

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "aether/types/address.h"

namespace ae::peer_native_socket_internal {
#ifdef _WIN32
using Socket = SOCKET;
using SocketSize = int;
using AddrLength = int;
constexpr Socket kInvalid = INVALID_SOCKET;
#else
using Socket = int;
using SocketSize = std::size_t;
using AddrLength = socklen_t;
constexpr Socket kInvalid = -1;
#endif
void Close(Socket socket);
void Initialize();
bool NonBlocking(Socket socket);
bool PinInterface(Socket socket, std::uint32_t index, bool udp);
in_addr NativeAddress(Address const& address);
Address FromNative(in_addr address);
sockaddr_in ToNative(AddressPort const& endpoint);
}  // namespace ae::peer_native_socket_internal
#endif  // AETHER_PEER_PEER_NATIVE_SOCKET_H_
