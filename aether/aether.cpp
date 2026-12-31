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

#include "aether/aether.h"

#include <set>
#include <utility>

#include "aether-objects/obj/obj_ptr.h"
#include "aether/client.h"
#include "aether/crypto/crypto_definitions.h"
#include "aether/registration_cloud.h"
#include "aether/server.h"

#include "aether/registration/registration.h"

#if AE_SUPPORT_REGISTRATION && AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
#  include <sodium.h>
#endif
#include "aether/work_cloud.h"

#include "aether/tele.h"

namespace ae {

Aether::Aether() = default;

Aether::Aether(ObjProp prop) : Obj{prop} { AETHER_TELE_DEBUG(AetherCreated); }

Aether::~Aether() { AETHER_TELE_DEBUG(AetherDestroyed); }

Client::ptr Aether::CreateClient(ClientConfig const& config,
                                 std::string const& client_id) {
  auto client = FindClient(client_id);
  if (client.is_valid()) {
    return client;
  }
  // create new client
  AETHER_TELED_DEBUG("Create new client {} with uid {}", client_id, config.uid);

  client = client_prefab.Clone();
  client.SetFlags(ObjFlags::kUnloadedByDefault);

  // make servers
  std::vector<Server::ptr> servers;
  for (auto const& server_config : config.cloud) {
    if (auto cached = GetServer(server_config.id); cached) {
      cached->signing_keys = server_config.signing_keys;
      servers.emplace_back(std::move(cached));
    } else {
      auto new_server = Server::ptr::Create(
          domain, server_config.id, server_config.endpoints, adapter_registry);
      StoreServer(new_server);
      new_server->signing_keys = server_config.signing_keys;
      servers.emplace_back(std::move(new_server));
    }
  }

  auto client_cloud = WorkCloud::ptr::Create(domain, config.uid);
  [[maybe_unused]] auto res =  // ~(^.^)~
      client_cloud.WithLoaded(
          [&](auto const& cloud) { cloud->SetServers(servers); }) &&  // ~(^.^)~
      client.WithLoaded([&](auto const& client) {
        client->SetConfig(client_id, config.parent_uid, config.uid,
                          config.ephemeral_uid, config.master_key,
                          std::move(client_cloud), config.peer_identity);
#if AE_SUPPORT_P2P
        if (!config.peer_settings.app_id.empty()) {
          client->ConfigurePeer(config.peer_settings);
        }
#endif
        if (!config.streams.empty()) {
          client->ConfigureStreams(config.streams);
        }
      });
  assert(res && "Failed to set client config");

  StoreClient(client);
  return client;
}

SelectClientAction& Aether::SelectClient([[maybe_unused]] Uid parent_uid,
                                         std::string const& client_id) {
  AETHER_TELED_DEBUG("Select client {} with parent uid {}", client_id,
                     parent_uid);

  auto* select_action = FindSelectClientAction(client_id);
  if (select_action != nullptr) {
    return *select_action;
  }

  auto client = FindClient(client_id);
  if (client.is_valid()) {
    return MakeSelectClient(client);
  }
// register new client
#if AE_SUPPORT_REGISTRATION
  return MakeSelectClient(RegisterClient(client_id, parent_uid), client_id);
#else
  return MakeSelectClient();
#endif
}

Client::ptr Aether::SelectExistingClient(std::string const& client_id,
                                         Uid expected_uid,
                                         Uid expected_parent_uid) {
  if (client_id.empty() || expected_uid.empty() || expected_parent_uid.empty()) {
    return {};
  }
  auto client = FindClient(client_id);
  if (!client || client->id() != client_id || client->uid() != expected_uid ||
      client->parent_uid() != expected_parent_uid) {
    return {};
  }
  return client;
}

Client::ptr Aether::SelectExistingClient(Uid expected_uid) {
  if (expected_uid.empty()) return {};
  Client::ptr selected;
  for (auto const& [id, stored] : clients_) {
    auto client = FindClient(id);
    if (!client || client->id() != id) return {};
    if (client->uid() != expected_uid) continue;
    if (selected) return {};
    selected = std::move(client);
  }
  return selected;
}

Client::ptr Aether::ImportClientConfig(ClientConfig const& config,
                                       std::string const& client_id,
                                       Uid expected_uid,
                                       Uid expected_parent_uid) {
  if (kDefaultCryptoLibProfile != CryptoLib::kSodiumLib ||
      client_id.empty() || expected_uid.empty() || expected_parent_uid.empty() ||
      config.uid != expected_uid || config.parent_uid != expected_parent_uid ||
      config.ephemeral_uid.empty() || config.cloud.empty() ||
      config.master_key.Index() != CryptoKeyType::kSodiumChacha20Poly1305 ||
      !clients_.empty() || !servers_.empty() || !select_client_actions_.empty()) {
    return {};
  }
#if AE_SUPPORT_REGISTRATION
  if (!registrations_.empty()) return {};
#endif
  std::set<ServerId> ids;
  for (auto const& server : config.cloud) {
    if (server.endpoints.empty() || !ids.insert(server.id).second) return {};
    for (auto const& signing_key : server.signing_keys) {
      if (signing_key.key.Index() != CryptoKeyType::kSodiumSignPublic ||
          signing_key.sign.Index() != SignatureMethod::kEd25519) {
        return {};
      }
    }
  }
  return CreateClient(config, client_id);
}

void Aether::StoreServer(Server::ptr s) {
  s.SetFlags(ObjFlags::kUnloadedByDefault);
  servers_.insert({s->server_id, std::move(s)});
}

Server::ptr Aether::GetServer(ServerId server_id) {
  auto it = servers_.find(server_id);
  if (it == std::end(servers_)) {
    return {};
  }
  return it->second;
}

Client::ptr Aether::FindClient(std::string const& client_id) {
  auto client_it = clients_.find(client_id);
  if (client_it == std::end(clients_)) {
    return {};
  }
  // keep client loaded
  client_it->second.Load();
  return client_it->second;
}

void Aether::StoreClient(Client::ptr client) {
  assert(client.is_valid() && "Client is invalid");
  auto const loaded_client = client.Load();
  assert(loaded_client && "Client failed to load");
  clients_[loaded_client->id()] = std::move(client);
}

SelectClientAction* Aether::FindSelectClientAction(
    std::string const& client_id) {
  auto select_act_it = select_client_actions_.find(client_id);
  if (select_act_it != std::end(select_client_actions_)) {
    return select_act_it->second.get();
  }
  return {};
}

SelectClientAction& Aether::MakeSelectClient() {
  // use tag "not_found" for failed client selections
  if (auto it = select_client_actions_.find("not_found");
      it != std::end(select_client_actions_)) {
    if (it->second->is_finished()) {
      it->second = std::make_unique<SelectClientAction>(*this);
    }
    return *it->second;
  }

  auto [it, _] = select_client_actions_.emplace(
      "not_found", std::make_unique<SelectClientAction>(*this));
  return *it->second;
}

SelectClientAction& Aether::MakeSelectClient(Client::ptr const& client) {
  auto [it, ok] = select_client_actions_.emplace(
      client->id(), std::make_unique<SelectClientAction>(*this, client));
  assert(ok);
  return *it->second;
}

#if AE_SUPPORT_REGISTRATION
SelectClientAction& Aether::MakeSelectClient(Registration& registration,
                                             std::string const& client_id) {
  auto [it, ok] = select_client_actions_.emplace(
      client_id, std::make_unique<SelectClientAction>(AeContext{*this}, *this,
                                                      registration, client_id));
  assert(ok);
  return *it->second;
}

struct PreparedRegistration::State {
  Aether* owner;
  std::string client_id;
  Uid parent_uid;
  RegistrationCryptoProvider provider;
  Key master_key;
  std::string fingerprint;
  std::optional<TimePoint> expires_at;
};

PreparedRegistration::PreparedRegistration(std::unique_ptr<State> state)
    : state_{std::move(state)} {}
PreparedRegistration::PreparedRegistration(PreparedRegistration&&) noexcept = default;
PreparedRegistration& PreparedRegistration::operator=(PreparedRegistration&&) noexcept = default;
PreparedRegistration::~PreparedRegistration() = default;

PreparedRegistration::operator bool() const noexcept {
  return state_ && (!state_->expires_at || Now() < *state_->expires_at);
}

std::string PreparedRegistration::Fingerprint() const {
  return *this ? state_->fingerprint : std::string{};
}

bool PreparedRegistration::SetExpiration(TimePoint expires_at) {
  if (!state_ || state_->expires_at || expires_at <= Now()) {
    Cancel();
    return false;
  }
  state_->expires_at = expires_at;
  return true;
}

void PreparedRegistration::Cancel() noexcept { state_.reset(); }

PreparedRegistration Aether::PrepareRegistration(
    std::string const& client_id, Uid parent_uid) {
#if AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
  if (client_id.empty() || parent_uid.empty() || clients_.contains(client_id) ||
      registrations_.contains(client_id) || FindSelectClientAction(client_id)) {
    return PreparedRegistration{nullptr};
  }
  auto state = std::make_unique<PreparedRegistration::State>();
  state->owner = this;
  state->client_id = client_id;
  state->parent_uid = parent_uid;
  state->master_key = state->provider.GetDecryptionKey();
  if (state->master_key.Index() != CryptoKeyType::kSodiumChacha20Poly1305) {
    return PreparedRegistration{nullptr};
  }
  unsigned char digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(digest, state->master_key.Data(), state->master_key.Size());
  char hex[sizeof(digest) * 2 + 1];
  sodium_bin2hex(hex, sizeof(hex), digest, sizeof(digest));
  state->fingerprint = hex;
  return PreparedRegistration{std::move(state)};
#else
  static_cast<void>(client_id);
  static_cast<void>(parent_uid);
  return PreparedRegistration{nullptr};
#endif
}

Registration* Aether::RegisterClient(PreparedRegistration&& prepared) {
  auto state = std::move(prepared.state_);
  if (!state || state->owner != this || !state->expires_at ||
      *state->expires_at <= Now() || clients_.contains(state->client_id) ||
      registrations_.contains(state->client_id) ||
      FindSelectClientAction(state->client_id)) {
    return nullptr;
  }
  auto reg_cloud = registration_cloud.Load();
  if (!reg_cloud) {
    return nullptr;
  }
  auto& reg = registrations_[state->client_id];
  reg.reset(new Registration{AeContext{*this}, reg_cloud, state->parent_uid,
                             std::move(state->provider), std::move(state->master_key),
                             state->expires_at});
  MakeSelectClient(*reg, state->client_id);
  return reg.get();
}

Registration& Aether::RegisterClient(std::string const& client_id,
                                     Uid parent_uid) {
  auto reg_cloud = registration_cloud.Load();
  assert(reg_cloud && "Registration cloud not loaded");

  auto& reg = registrations_[client_id] =
      std::make_unique<Registration>(AeContext{*this}, reg_cloud, parent_uid);
  return *reg;
}
#endif

}  // namespace ae
