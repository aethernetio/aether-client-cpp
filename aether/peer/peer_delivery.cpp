// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/peer/peer_delivery.h"
#include "aether/errors.h"
#include <random>
#include <stdexcept>
#if AE_SUPPORT_P2P
#  include "aether/peer/peer_protocol.h"
#  include "aether/peer/peer_serialization.h"
#  include "aether/peer/peer_udp.h"
#endif
#if AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
#  include <sodium/core.h>
#  include <sodium/crypto_aead_chacha20poly1305.h>
#  include <sodium/randombytes.h>
#elif AE_CRYPTO_SYNC == AE_HYDRO_CRYPTO_SK
#  include <hydrogen.h>
#endif
namespace ae {
Uid NewPeerDeliveryEpoch() {
  Uid epoch{};
#if AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
  static bool const initialized = sodium_init() >= 0;
  if (!initialized) {
    Raise<std::runtime_error>("Delivery RNG initialization failed");
  }
  randombytes_buf(epoch.value.data(), epoch.value.size());
#elif AE_CRYPTO_SYNC == AE_HYDRO_CRYPTO_SK
  static bool const initialized = hydro_init() == 0;
  if (!initialized) {
    Raise<std::runtime_error>("Delivery RNG initialization failed");
  }
  hydro_random_buf(epoch.value.data(), epoch.value.size());
#else
  std::random_device random;
  for (auto& byte : epoch.value) {
    byte = static_cast<std::uint8_t>(random());
  }
#endif
  return epoch;
}

#if AE_SUPPORT_P2P
std::size_t MaxDirectPeerPayload() {
  static auto const limit = [] {
    // Measure constant fields with the same serializer as the transport.
    // The empty payload in PeerDelivery contributes one length byte.
    auto const delivery_fields = PeerEncode(PeerDelivery{}).size() - 1;
    auto const root_fields =
        sizeof(MessageId) + PeerEncode(PeerHeader{}).size();
    auto sized = [](std::size_t bytes) {
      std::uint8_t length[PackedSize::kMaxWireBytes];
      return bytes + PackedSize{bytes}.Serialize(length);
    };
#  if AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
    constexpr auto tag = crypto_aead_chacha20poly1305_ietf_ABYTES;
#  else
    constexpr auto tag = hydro_secretbox_HEADERBYTES;
#  endif
    std::size_t low = 0, high = kPeerWireBudget;
    while (low < high) {
      auto middle = low + (high - low + 1) / 2;
      auto delivery = delivery_fields + sized(middle);
      auto plain = sizeof(PeerSessionMethod) + sized(delivery);
      auto record = sizeof(std::uint64_t) + sized(plain + tag);
      if (root_fields + sized(record) <= kPeerWireBudget) {
        low = middle;
      } else {
        high = middle - 1;
      }
    }
    return low;
  }();
  return limit;
}

std::optional<PeerDeliveryReceipt> DecodePeerDeliveryReceipt(
    DataBuffer const& wire) {
  // Fast reject for ordinary data. Even an empty PeerDelivery is larger.
  constexpr auto kWireSize =
      sizeof(PeerReceiptMethod) + Uid::kSize + sizeof(std::uint64_t);
  if (wire.size() != kWireSize) {
    return {};
  }
  PeerDeliveryReceipt receipt;
  if (!PeerDecode(wire, receipt) || receipt.id.epoch.empty() ||
      receipt.id.number == 0 ||
      (receipt.method != PeerReceiptMethod::kRequest &&
       receipt.method != PeerReceiptMethod::kReceived)) {
    return {};
  }
  return receipt;
}

void PeerRouteHandover::Select(Uid const& session) {
  if (session_ != session) {
    session_ = session;
    pending_ = {};
    confirmed_ = 0;
  }
}

bool PeerRouteHandover::Confirmed(Uid const& session) const {
  return confirmed_ == kRequiredReceipts && session_ == session;
}

bool PeerRouteHandover::RequestReceipt(Uid const& session,
                                       PeerDeliveryId const& id,
                                       Clock::time_point now,
                                       Clock::duration retry_after) {
  if (session.empty() || session != session_ ||
      confirmed_ == kRequiredReceipts || id.number == 0 || id.epoch.empty() ||
      std::any_of(pending_.begin(), pending_.end(),
                  [&](auto const& sample) { return sample.id == id; })) {
    return false;
  }
  // Keep up to three samples in flight; high message rates must never evict
  // one before an ordinary RTT. Lost queries/data are replaced by new samples.
  auto first = pending_.begin() + static_cast<std::ptrdiff_t>(confirmed_);
  auto slot = std::find_if(first, pending_.end(), [&](auto const& sample) {
    return sample.id.number == 0 || now - sample.sent >= retry_after;
  });
  if (slot == pending_.end()) {
    return false;
  }
  *slot = {id, now};
  return true;
}

bool PeerRouteHandover::Confirm(Uid const& session, PeerDeliveryId const& id) {
  if (session.empty() || session != session_ || id.number == 0) {
    return false;
  }
  auto first = pending_.begin() + static_cast<std::ptrdiff_t>(confirmed_);
  auto slot = std::find_if(first, pending_.end(),
                           [&](auto const& sample) { return sample.id == id; });
  if (slot == pending_.end()) {
    return false;
  }
  std::iter_swap(slot, first);
  ++confirmed_;
  return confirmed_ == kRequiredReceipts;
}

bool PeerReceiptHistory::OnData(PeerDeliveryId const& id) {
  recent_[next_recent_] = id;
  next_recent_ = (next_recent_ + 1) % recent_.size();
  return std::erase(waiting_, id) != 0;
}

bool PeerReceiptHistory::OnRequest(PeerDeliveryId const& id) {
  if (std::find(recent_.begin(), recent_.end(), id) != recent_.end()) {
    return true;
  }
  if (std::find(waiting_.begin(), waiting_.end(), id) == waiting_.end()) {
    if (waiting_.size() == recent_.size()) {
      waiting_.erase(waiting_.begin());
    }
    waiting_.push_back(id);
  }
  return false;
}
#endif
}  // namespace ae
