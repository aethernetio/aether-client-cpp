// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#include "aether/streams/stream_hierarchy.h"
#include "aether/errors.h"
#include <algorithm>
#include <set>
#include <stdexcept>
#include "aether/client.h"
#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include "aether/adaptive_datagram/repeat_datagram_stream.h"
#  include "aether/client_messages/p2p_adaptive_datagram_stream.h"
#endif
#include "aether/client_messages/p2p_safe_message_stream.h"
namespace ae {
namespace stream_hierarchy_internal {
std::vector<StreamLayer> ResolveLayers(StreamDefinition const& node) {
  using L = StreamLayer;
  if (!node.layers.empty()) {
    return node.layers;
  }
  switch (node.delivery) {
    case StreamDelivery::kMessages:
      return {L::kP2p};
    case StreamDelivery::kReliable:
      return {L::kP2p, L::kSafe};
    case StreamDelivery::kAdaptiveDatagram:
      return {L::kP2p, L::kAdaptive};
    case StreamDelivery::kReliableOverAdaptive:
      return {L::kP2p, L::kAdaptive, L::kSafe};
    case StreamDelivery::kReliableOverRepeated:
      return {L::kP2p, L::kAdaptive, L::kRepeated, L::kSafe};
  }
  Raise<std::invalid_argument>("Unknown stream delivery mode");
}

bool HasLayer(std::vector<StreamLayer> const& layers, StreamLayer layer) {
  return std::find(layers.begin(), layers.end(), layer) != layers.end();
}

bool CanStack(StreamLayer lower, StreamLayer upper) {
  using L = StreamLayer;
  switch (upper) {
    case L::kP2p:
      return false;
    case L::kAdaptive:
      return lower == L::kP2p;
    case L::kRepeated:
      return lower == L::kAdaptive;
    case L::kSafe:
      return lower == L::kP2p || lower == L::kAdaptive || lower == L::kRepeated;
  }
  return false;
}

void Validate(std::vector<StreamDefinition> const& nodes, Uid inherited,
              std::set<std::uint32_t>& ids, unsigned depth = 0) {
  if (depth > 16) {
    Raise<std::invalid_argument>("Stream hierarchy is too deep");
  }
  for (auto const& node : nodes) {
    auto uid = node.destination.empty() ? inherited : node.destination;
    if (uid.empty() || node.id == 0 || !ids.insert(node.id).second ||
        ids.size() > 64 || node.delivery > StreamDelivery::kReliableOverRepeated) {
      Raise<std::invalid_argument>("Invalid or duplicate stream definition");
    }
    auto const layers = ResolveLayers(node);
    auto const repeated = HasLayer(layers, StreamLayer::kRepeated);
    if (layers.front() != StreamLayer::kP2p ||
        std::adjacent_find(layers.begin(), layers.end(), [](auto lower, auto upper) {
          return !CanStack(lower, upper);
        }) != layers.end() ||
        (node.repetition && !repeated)) {
      Raise<std::invalid_argument>("Invalid stream layer stack");
    }
#if !AE_SUPPORT_ADAPTIVE_DATAGRAM
    if (HasLayer(layers, StreamLayer::kAdaptive) || node.adaptive) {
      Raise<std::invalid_argument>("Adaptive datagram support is disabled");
    }
#else
    if (node.repetition &&
        (node.repetition->max_attempts == 0 ||
         node.repetition->max_attempts > RepeatDatagramConfig::kMaxAttempts ||
         node.repetition->latency_target == Duration::zero())) {
      Raise<std::invalid_argument>("Invalid stream repetition policy");
    }
#endif
    if (node.adaptive && !node.adaptive->ToConfig().Validate()) {
      Raise<std::invalid_argument>("Invalid stream adaptation policy");
    }
    if (node.storage) {
      Raise<std::logic_error>("Offline storage providers are not implemented");
    }
    if (node.routing && !(node.routing->lan && AE_SUPPORT_LAN) &&
        !(node.routing->direct_ip && AE_SUPPORT_DIRECT_IP) &&
        !(node.routing->hole_punching && AE_SUPPORT_HOLE_PUNCH) &&
        !node.routing->cloud) {
      Raise<std::invalid_argument>("Stream has no enabled route");
    }
    Validate(node.children, uid, ids, depth + 1);
  }
}
HierarchicalStream* Find(HierarchicalStream& node, std::uint32_t id) {
  if (node.id() == id) {
    return &node;
  }
  for (auto const& child : node.children()) {
    if (auto* found = Find(*child, id)) {
      return found;
    }
  }
  return nullptr;
}
}  // namespace stream_hierarchy_internal

HierarchicalStream::HierarchicalStream(
    AeContext context, Ptr<Client> const& client, StreamDefinition definition,
    Uid destination, StreamRoutePolicy inherited, PeerService inherited_service,
    StreamSendPolicy inherited_sending, StreamAdaptivePolicy inherited_adaptive)
    : definition_{std::move(definition)},
      layers_{stream_hierarchy_internal::ResolveLayers(definition_)} {
  if (!definition_.destination.empty()) {
    destination = definition_.destination;
  }
  if (definition_.service.id.empty()) {
    definition_.service = inherited_service;
  }
  auto policy = definition_.routing.value_or(inherited);
  auto sending = definition_.sending.value_or(inherited_sending);
  sending_ = sending;
  routing_ = policy;
  adaptive_ = definition_.adaptive.value_or(inherited_adaptive);
  destination_ = destination;
  auto handle = client->message_stream_manager().CreatePort(
      destination, definition_.id, definition_.service);
#if AE_SUPPORT_ADAPTIVE_DATAGRAM
  if (stream_hierarchy_internal::HasLayer(layers_, StreamLayer::kAdaptive)) {
    auto config = adaptive_.ToConfig();
    auto transport = std::make_shared<P2pAdaptiveDatagramStream>(
        context, client, destination, std::move(handle), config,
        RequestPolicy::MainServer{}, policy, sending);
    transport_ = transport;
    std::shared_ptr<ByteIStream> carrier = transport;
    if (stream_hierarchy_internal::HasLayer(layers_, StreamLayer::kRepeated)) {
      auto const repetition = definition_.repetition.value_or(StreamRepeatPolicy{});
      carrier = std::make_shared<RepeatDatagramStream>(
          context, std::move(transport),
          RepeatDatagramConfig{
              repetition.latency_target.value_or(config.latency_target),
              repetition.max_attempts});
    }
    if (layers_.back() == StreamLayer::kSafe) {
      auto safe_config = SafeStreamConfig::ForAdaptiveTransport(
          config.latency_target, config.max_rate_bytes_per_second,
          std::max<std::size_t>(16 * 1024, config.max_datagram_size));
      carrier = std::make_shared<P2pSafeStream>(
          context, safe_config, std::move(carrier));
    }
    delivery_ = std::move(carrier);
    stream_ = delivery_.get();
  }
#endif
  if (!stream_) {
    transport_ = std::make_shared<P2pStream>(
        context, client, destination, std::move(handle),
        RequestPolicy::MainServer{}, policy, sending);
    stream_ = transport_.get();
  }
  if (layers_.size() == 2 && layers_.back() == StreamLayer::kSafe) {
    SafeStreamConfig config{AE_SAFE_STREAM_CAPACITY / 2 - 1,
                            AE_SAFE_STREAM_CAPACITY - 8,
                            10,
                            std::chrono::seconds{2},
                            std::chrono::milliseconds{5},
                            std::chrono::milliseconds{500}};
    delivery_ = std::make_shared<P2pSafeStream>(context, config, transport_);
    stream_ = delivery_.get();
  }
  for (auto const& child : definition_.children) {
    children_.emplace_back(
        new HierarchicalStream{context, client, child, destination, policy,
                               definition_.service, sending, adaptive_});
  }
}
HierarchicalStream::~HierarchicalStream() = default;
WriteAction& HierarchicalStream::Write(DataBuffer&& data) {
  return stream_->Write(std::move(data));
}
StreamInfo HierarchicalStream::stream_info() const {
  return stream_->stream_info();
}
ByteIStream::StreamUpdateEvent const&
HierarchicalStream::stream_update_event() {
  return stream_->stream_update_event();
}
ByteIStream::OutDataEvent const& HierarchicalStream::out_data_event() {
  return stream_->out_data_event();
}
void HierarchicalStream::Restream() { stream_->Restream(); }
#if AE_SUPPORT_ADAPTIVE_DATAGRAM
std::optional<adaptive_datagram::PeerClockEstimate>
HierarchicalStream::peer_clock_estimate() const {
  if (!stream_hierarchy_internal::HasLayer(layers_, StreamLayer::kAdaptive)) {
    return std::nullopt;
  }
  return static_cast<P2pAdaptiveDatagramStream const*>(transport_.get())
      ->peer_clock_estimate();
}
#endif
std::array<TransportStatistics, kPeerRouteCount>
HierarchicalStream::statistics() const {
#if AE_SUPPORT_ADAPTIVE_DATAGRAM
  if (stream_hierarchy_internal::HasLayer(layers_, StreamLayer::kAdaptive)) {
    return static_cast<P2pAdaptiveDatagramStream*>(transport_.get())
        ->transport_statistics();
  }
#endif
  return static_cast<P2pStream*>(transport_.get())->statistics();
}
StreamHierarchy::StreamHierarchy(
    AeContext context, Ptr<Client> const& client,
    std::vector<StreamDefinition> const& definitions) {
  std::set<std::uint32_t> ids;
  stream_hierarchy_internal::Validate(definitions, {}, ids);
  for (auto const& definition : definitions) {
    roots_.emplace_back(new HierarchicalStream{context,
                                               client,
                                               definition,
                                               {},
                                               StreamRoutePolicy{},
                                               {},
                                               StreamSendPolicy{},
                                               StreamAdaptivePolicy{}});
  }
}
HierarchicalStream* StreamHierarchy::Find(std::uint32_t id) const {
  for (auto const& root : roots_) {
    if (auto* found = stream_hierarchy_internal::Find(*root, id)) {
      return found;
    }
  }
  return nullptr;
}
}  // namespace ae
