/*
 * Copyright 2024 Aethernet Inc.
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

#include "aether/server.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "aether-miscpp/types/method_ptr.h"

#include "aether/access_points/filter_endpoints.h"
#include "aether/ae_context.h"

namespace ae {
Server::Server(ObjProp prop, ServerId server_id,
               std::vector<Endpoint> endpoints,
               AdapterRegistry::ptr adapter_registry)
    : Obj{prop},
      server_id{server_id},
      endpoints{std::move(endpoints)},
      adapter_registry_{std::move(adapter_registry)},
      channels_changed_{std::in_place, AeContext{*this}} {
  Register();
}

void Server::Loaded() {
  channels_changed_.emplace(AeContext{*this});
  // Channels cache platform/configuration-specific factories. Rebuild only
  // when that cached selection is incompatible, preserving valid statistics.
  bool rebuild = channels.empty();
#if defined(APPTRAVERSE_CLOUD_PROTOCOL_OVERRIDE)
  std::vector<Endpoint> cached_endpoints;
#endif
  for (auto const& channel : channels) {
    auto loaded = channel.Load();
    if (!loaded) {
      // An incompatible transport is a cache-selection change. A failed
      // required object load is not permission to silently repair its graph.
      assert(false && "Stored channel failed to load");
      std::abort();
    }
    auto const endpoint = loaded->endpoint();
#if defined(APPTRAVERSE_CLOUD_PROTOCOL_OVERRIDE)
    if (endpoint) {
      if (!FilterProductRelayProtocol(*endpoint, server_id)) {
        rebuild = true;
        break;
      }
      cached_endpoints.push_back(*endpoint);
    }
#endif
    if (endpoint &&
        !FilterProtocol<Protocol::kTcp, Protocol::kUdp, Protocol::kWebSocket,
                        Protocol::kWebSocketSecure>(*endpoint)) {
      rebuild = true;
      break;
    }
  }
#if defined(APPTRAVERSE_CLOUD_PROTOCOL_OVERRIDE)
  // Older native profiles only generated TCP channels. Recreate the allowed
  // channels from the already registered endpoints without re-registering.
  if (!rebuild) {
    rebuild = std::any_of(endpoints.begin(), endpoints.end(), [&](auto const& endpoint) {
      return FilterAddresses<AddrVersion::kIpV4, AddrVersion::kIpV6, AddrVersion::kNamed>(endpoint) &&
             FilterProtocol<Protocol::kTcp, Protocol::kUdp, Protocol::kWebSocket,
                            Protocol::kWebSocketSecure>(endpoint) &&
             FilterProductRelayProtocol(endpoint, server_id) &&
             std::none_of(cached_endpoints.begin(), cached_endpoints.end(), [&](auto const& cached) {
               return cached.protocol == endpoint.protocol && cached.port == endpoint.port &&
                      cached.address == endpoint.address;
             });
    });
  }
#endif
  if (rebuild) {
    Register();
    return;
  }
  if (!subscribed_) {
    subscribed_ = true;
    UpdateSubscription();
  }
}

Server::ChannelsChanged const& Server::channels_changed() {
  assert(!!channels_changed_);
  return *channels_changed_;
}

void Server::Register() {
  channels.clear();
  UpdateSubscription();

  for (auto const& adapter : adapter_registry_->adapters()) {
    for (auto const& ap : adapter->access_points()) {
      AddChannels(ap);
    }
  }
  subscribed_ = true;
}

void Server::UpdateSubscription() {
  access_point_added_.Reset();
  assert(adapter_registry_.is_valid());
  adapter_registry_.WithLoaded([&](auto const& ar) {
    for (auto const& adapter : ar->adapters()) {
      access_point_added_ += adapter->new_access_point().Subscribe(
          MethodPtr<&Server::AddChannels>{this});
    }
  });
  channels_changed_->Emit();
}

void Server::AddChannels(AccessPoint::ptr const& access_point) {
  auto server_ptr = Server::ptr::MakeFromThis(this);
  auto new_channels = access_point->GenerateChannels(server_ptr);
  channels.insert(std::end(channels), std::begin(new_channels),
                  std::end(new_channels));
  channels_changed_->Emit();
}

}  // namespace ae
