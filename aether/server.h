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

#ifndef AETHER_SERVER_H_
#define AETHER_SERVER_H_

#include <optional>
#include <vector>

#include "aether/adapter_registry.h"
#include "aether/channels/channel.h"
#include "aether/crypto/signed_key.h"
#include "aether/events/events.h"
#include "aether/types/address.h"
#include "aether/types/server_id.h"

namespace ae {
class Server : public Obj {
  AE_OBJECT(Server, Obj, 1)

  Server() = default;

 public:
  using ChannelsChanged = Event<void()>;

  explicit Server(ObjProp prop, ServerId server_id,
                  std::vector<Endpoint> endpoints,
                  AdapterRegistry::ptr adapter_registry);

  AE_OBJECT_REFLECT(AE_MMBRS(server_id, endpoints, adapter_registry_, channels,
                             signing_keys))
  template <typename Dnv>
  void Save(Version<0>, Dnv& dnv) const {
    dnv(base_);
    dnv(server_id, endpoints, adapter_registry_, channels);
  }
  template <typename Dnv>
  void Load(Version<0>, Dnv& dnv) {
    dnv(base_);
    dnv(server_id, endpoints, adapter_registry_, channels);
  }
  template <typename Dnv>
  void Save(CurrentVersion, Dnv& dnv) const {
    dnv(signing_keys);
  }
  template <typename Dnv>
  void Load(CurrentVersion, Dnv& dnv) {
    dnv(signing_keys);
  }

  ChannelsChanged const& channels_changed();
  void Register();

  ServerId server_id{};
  std::vector<Endpoint> endpoints;
  std::vector<SignedKey> signing_keys;
  std::vector<Channel::ptr> channels;

 private:
  void Loaded();
  void UpdateSubscription();
  void AddChannels(AccessPoint::ptr const& access_point);

  AdapterRegistry::ptr adapter_registry_;
  MultiSubscription access_point_added_;
  std::optional<ChannelsChanged> channels_changed_;
  bool subscribed_{false};
};
}  // namespace ae
#endif  // AETHER_SERVER_H_ */
