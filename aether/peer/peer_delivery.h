// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_PEER_PEER_DELIVERY_H_
#define AETHER_PEER_PEER_DELIVERY_H_
#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <utility>
#include <vector>
#include "aether/peer/peer_types.h"
namespace ae {
inline constexpr std::uint32_t kPeerDeliveryRaw = 0x31444d41;
inline constexpr std::uint32_t kPeerDeliveryLz4 = 0x34444d41;

Uid NewPeerDeliveryEpoch();
// The same delivery frame is used for routed and direct peer messages.
struct PeerDelivery {
  AE_REFLECT_MEMBERS(magic, epoch, number, stream, data, service)
  std::uint32_t magic{kPeerDeliveryRaw};
  Uid epoch{};
  std::uint64_t number{};
  std::uint32_t stream{};
  DataBuffer data;
  PeerService service{};
};

DataBuffer EncodePeerDelivery(PeerDelivery message);
// Returns the original payload with its original delivery metadata.
bool DecodePeerDelivery(DataBuffer const& frame, PeerDelivery& output);

#if AE_SUPPORT_P2P
// Maximum uncompressed application payload of a native kData record.
std::size_t MaxDirectPeerPayload();

struct PeerDeliveryId {
  AE_REFLECT_MEMBERS(epoch, number)
  Uid epoch{};
  std::uint64_t number{};
  bool operator==(PeerDeliveryId const&) const = default;
};

enum class PeerReceiptMethod : std::uint32_t {
  kRequest = 0x31514441,
  kReceived = 0x31524441,
};

struct PeerDeliveryReceipt {
  AE_REFLECT_MEMBERS(method, id)
  PeerReceiptMethod method{};
  PeerDeliveryId id;
};

// Only carried as authenticated records on the direct session. The ordinary
// delivery frame remains identical on both routes, even with older peers.
std::optional<PeerDeliveryReceipt> DecodePeerDeliveryReceipt(
    DataBuffer const& wire);

class PeerRouteHandover {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::size_t kRequiredReceipts = 3;

  void Select(Uid const& session);
  bool Confirmed(Uid const& session) const;
  // Called only after this particular data frame was accepted on the path.
  bool RequestReceipt(Uid const& session, PeerDeliveryId const& id,
                      Clock::time_point now, Clock::duration retry_after);
  // Returns true once, on promotion of this exact session.
  bool Confirm(Uid const& session, PeerDeliveryId const& id);

 private:
  struct Sample {
    PeerDeliveryId id;
    Clock::time_point sent{};
  };
  Uid session_{};
  std::array<Sample, kRequiredReceipts> pending_{};
  std::size_t confirmed_{};
};

// Each authenticated ingress session owns a separate history. A late direct
// copy can satisfy a request even if the relay copy reached the product first.
class PeerReceiptHistory {
 public:
  bool OnData(PeerDeliveryId const& id);
  bool OnRequest(PeerDeliveryId const& id);

 private:
  std::array<PeerDeliveryId, 16> recent_{};
  std::size_t next_recent_{};
  std::vector<PeerDeliveryId> waiting_;
};
#endif

class PeerDeliveryWindow {
 public:
  bool Accept(Uid const& sender, PeerDelivery const& message) {
    if (message.magic != kPeerDeliveryRaw || message.epoch.empty() ||
        message.number == 0) {
      return false;
    }
    auto key = std::pair{sender, message.epoch};
    auto found = windows_.find(key);
    if (found == windows_.end()) {
      if (windows_.size() >= 256) {
        auto oldest = std::min_element(windows_.begin(), windows_.end(),
                                       [](auto const& a, auto const& b) {
                                         return a.second.used < b.second.used;
                                       });
        windows_.erase(oldest);
      }
      found = windows_.emplace(key, Window{}).first;
    }
    auto& window = found->second;
    window.used = ++clock_;
    if (message.number > window.high) {
      auto const gap = message.number - window.high;
      if (gap >= 256) {
        window.bits = {};
      } else {
        auto const shift = static_cast<std::size_t>(gap);
        for (std::size_t bit = 256; bit-- > 0;) {
          bool value = bit >= shift && Test(window, bit - shift);
          Set(window, bit, value);
        }
      }
      window.high = message.number;
      Set(window, 0, true);
      return true;
    }
    auto const age = window.high - message.number;
    if (age >= 256 || Test(window, static_cast<std::size_t>(age))) {
      return false;
    }
    Set(window, static_cast<std::size_t>(age), true);
    return true;
  }

 private:
  struct Window {
    std::uint64_t high{};
    std::uint64_t used{};
    std::array<std::uint64_t, 4> bits{};
  };
  static bool Test(Window const& window, std::size_t bit) {
    return (window.bits[bit / 64] & (std::uint64_t{1} << (bit % 64))) != 0;
  }
  static void Set(Window& window, std::size_t bit, bool value) {
    auto mask = std::uint64_t{1} << (bit % 64);
    if (value) {
      window.bits[bit / 64] |= mask;
    } else {
      window.bits[bit / 64] &= ~mask;
    }
  }
  std::map<std::pair<Uid, Uid>, Window> windows_;
  std::uint64_t clock_{};
};
}  // namespace ae
#endif
