// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef TESTS_TEST_PEER_PEER_FIXTURE_H_
#define TESTS_TEST_PEER_PEER_FIXTURE_H_

#include <chrono>
#include "aether-objects/domain_storage/ram_domain_storage.h"
#include "aether-objects/obj/domain.h"
#include "aether/ae_context.h"
#include "aether/client_connectivity_policy.h"
#include "aether/env.h"
#include "aether/events/events.h"
#include "aether/peer/peer_protocol.h"
#include "aether/tasks/manual_task_scheduler.h"

namespace ae::test_peer {
struct Authority {
  PeerKeyPair root{GeneratePeerSigningKey()};
  PeerKeyPair server{GeneratePeerSigningKey()};
  PeerIdentity Issue() const {
    auto pair = GeneratePeerSigningKey();
    PeerIdentity identity;
    identity.private_key = pair.private_key;
    identity.certificate.uid = RandomPeerToken();
    identity.certificate.public_key = pair.public_key;
    identity.certificate.server_key = SignedKey{
        server.public_key,
        SignPeerBytes(root.private_key,
                      {server.public_key.Data(), server.public_key.Size()})};
    identity.certificate.signature = SignPeerBytes(
        server.private_key,
        PeerEncode(identity.certificate.uid, identity.certificate.public_key));
    identity.certified = true;
    return identity;
  }
};
struct Context : Env {
  Context() {
    policy->ConfigureRxTimings().ForAllPriorities(
        RxTimingConf::Every(std::chrono::milliseconds{50})
            .WithWindow(std::chrono::milliseconds{20}));
    policy->SetOfflineDetectionTimeout(std::chrono::milliseconds{250});
  }
  void* find_component(EnvId id) noexcept override {
    if (id == EnvTypeId<TaskScheduler>::value) {
      return &scheduler;
    }
    if (id == EnvTypeId<EventSystem>::value) {
      return &events;
    }
    return nullptr;
  }
  TaskScheduler scheduler;
  EventSystem events;
  RamDomainStorage storage;
  Domain domain{storage, this};
  ClientConnectivityPolicy::ptr policy{
      ClientConnectivityPolicy::ptr::Create(CreateWith{domain})};
};
}  // namespace ae::test_peer
#endif  // TESTS_TEST_PEER_PEER_FIXTURE_H_
