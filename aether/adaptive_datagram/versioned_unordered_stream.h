// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_ADAPTIVE_DATAGRAM_VERSIONED_UNORDERED_STREAM_H_
#define AETHER_ADAPTIVE_DATAGRAM_VERSIONED_UNORDERED_STREAM_H_

#include "aether/config.h"

#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include "aether/adaptive_datagram/adaptive_datagram_stream.h"
#  include "aether/client_messages/raw_send_policy.h"

namespace ae {
class P2pAdaptiveDatagramStream;

struct VersionedUnorderedConfig {
  // Used on each new route until sufficient ACK samples arrive. Both the
  // transport round trip and complete-version ACK delay inform the retry.
  Duration initial_retry_delay{500ms};
  // Per endpoint, independently for each direction. Keys retain a version
  // watermark for this session. Capacity rejection leaves the old value live.
  std::size_t max_keys{4096};
  std::size_t max_value_bytes{1024 * 1024};
  // Payload bytes. Reassembly also uses one coverage bit per byte.
  std::size_t max_buffered_bytes{16 * 1024 * 1024};
  // Scales the waiting interval for a complete-version ACK.
  std::uint32_t retry_delay_multiplier{1};
};

struct VersionedUnorderedStatistics {
  Duration retry_delay{};
  std::size_t rtt_samples{};
  std::size_t pending_versions{};
  std::uint64_t retry_rounds{};
  std::size_t completion_ack_samples{};
  Duration
      completion_ack_delay{};  // Full-version ACK delay estimate with headroom.
};

// One instance on each end of a dedicated Adaptive session. A key identifies
// an application value; its versions strictly increase within that session.
// The two peers must agree on receive limits. Different keys are independent.
//
// Write accepts a version into the local send budget. Only acknowledged_event
// means that the remote transport has reassembled the entire value. A lost
// completion ACK may cause another transmission. The receiver hands its ACK
// to the carrier before notifying the application, once per delivered version.
// Under backpressure a newer version can supersede a pending notification.
// Each retry sends the current version from its first byte using the current
// MTU. All fragments and complete-version ACKs pass through Adaptive.
class VersionedUnorderedStream final {
 public:
  using Key = std::uint64_t;
  using Version = std::uint64_t;
  enum class WriteResult { kAccepted, kStaleVersion, kTooLarge, kNoCapacity };
  using ReceivedEvent = Event<void(Key, Version, DataBuffer const&)>;
  using AcknowledgedEvent = Event<void(Key, Version)>;

  VersionedUnorderedStream(AeContext const& context,
                           std::shared_ptr<AdaptiveDatagramStream> transport,
                           VersionedUnorderedConfig config = {},
                           AdaptiveDatagramStream::Clock clock = {});
  VersionedUnorderedStream(AeContext const& context,
                           std::shared_ptr<P2pAdaptiveDatagramStream> transport,
                           VersionedUnorderedConfig config = {},
                           AdaptiveDatagramStream::Clock clock = {});
  ~VersionedUnorderedStream();
  AE_CLASS_NO_COPY_MOVE(VersionedUnorderedStream);

  [[nodiscard]] WriteResult Write(
      Key key, Version version, DataBuffer&& data,
      SendPriority priority = SendPriority::kNormal);
  // Changes the order among ready versions, preserving the active ACK deadline.
  bool SetPriority(Key key, Version version, SendPriority priority);
  ReceivedEvent const& received_event() const;
  AcknowledgedEvent const& acknowledged_event() const;
  VersionedUnorderedStatistics statistics() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
}  // namespace ae
#endif  // AE_SUPPORT_ADAPTIVE_DATAGRAM
#endif  // AETHER_ADAPTIVE_DATAGRAM_VERSIONED_UNORDERED_STREAM_H_
