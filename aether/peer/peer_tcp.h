// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_PEER_PEER_TCP_H_
#define AETHER_PEER_PEER_TCP_H_

#include "aether/peer/peer_udp.h"

#if AE_SUPPORT_P2P && AE_SUPPORT_TCP
namespace ae {
// Nonblocking peer socket driven by the same scheduler as peer UDP.
// Each write accepts a complete length-prefixed encrypted peer record or none.
class PeerTcp {
 public:
  static std::unique_ptr<PeerTcp> Listen(AddressPort const& local,
                                         std::uint32_t interface_index = 0,
                                         bool require_pin = false);
  static std::unique_ptr<PeerTcp> Dial(Address const& local,
                                       AddressPort const& remote,
                                       std::uint32_t interface_index = 0,
                                       bool require_pin = false);
  static std::size_t FramedSize(std::size_t size);
  ~PeerTcp();
  std::unique_ptr<PeerTcp> Accept();
  PeerSendResult TrySend(DataBuffer const& data);
  std::optional<DataBuffer> Receive();
  void Progress();
  void Retire();
  bool retiring() const;
  bool failed() const;
  bool pending_write() const;
  AddressPort const& local() const;
  AddressPort const& remote() const;
  bool interface_pinned() const;

 private:
  struct Impl;
  explicit PeerTcp(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
}  // namespace ae
#endif
#endif  // AETHER_PEER_PEER_TCP_H_
