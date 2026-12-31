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

#ifndef AETHER_AETHER_H_
#define AETHER_AETHER_H_

#include <chrono>
#include <map>
#include <memory>
#include <string>

#include "aether-objects/obj/obj.h"

#include "aether/ae_actions/select_client.h"
#include "aether/memory.h"
#include "aether/types/client_config.h"

namespace ae {
class Server;
class Client;
class Crypto;
class IPoller;
class DnsResolver;
class Registration;
class AdapterRegistry;
class ActionProcessor;
class RegistrationCloud;
class RegistrationCloud;
class TeleStatistics;

#if AE_SUPPORT_REGISTRATION
// A single-use, local registration. Preparing it does not start a connection.
class PreparedRegistration {
 public:
  PreparedRegistration(PreparedRegistration&&) noexcept;
  PreparedRegistration& operator=(PreparedRegistration&&) noexcept;
  ~PreparedRegistration();

  explicit operator bool() const noexcept;
  // Lowercase SHA-256 hex, or an empty string for an invalid preparation.
  std::string Fingerprint() const;
  // Set once from the enrollment response before submitting the registration.
  bool SetExpiration(std::chrono::system_clock::time_point expires_at);
  void Cancel() noexcept;

 private:
  friend class Aether;
  struct State;
  explicit PreparedRegistration(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};
#endif

class Aether : public Obj {
  AE_OBJECT(Aether, Obj, 0)

  Aether();

 public:
  // Internal.
  explicit Aether(ObjProp prop);

  ~Aether() override;

  AE_OBJECT_REFLECT(AE_MMBRS(client_prefab, registration_cloud, crypto,
                             clients_, servers_, tele_statistics, poller,
                             dns_resolver, adapter_registry,
                             select_client_actions_))

  template <typename Dnv>
  void Load(CurrentVersion, Dnv& dnv) {
    dnv(base_);
    dnv(client_prefab, registration_cloud, crypto, clients_, servers_,
        tele_statistics, poller, dns_resolver, adapter_registry);
  }

  template <typename Dnv>
  void Save(CurrentVersion, Dnv& dnv) const {
    dnv(base_);
    dnv(client_prefab, registration_cloud, crypto, clients_, servers_,
        tele_statistics, poller, dns_resolver, adapter_registry);
  }

  ObjPtr<Client> CreateClient(ClientConfig const& config,
                              std::string const& client_id);
  // Install a profile whose file and environment have already been validated.
  // Only an empty SDK client store is accepted. The caller saves the domain.
  [[nodiscard]] ObjPtr<Client> ImportClientConfig(
      ClientConfig const& config, std::string const& client_id,
      Uid expected_uid, Uid expected_parent_uid);
  SelectClientAction& SelectClient(Uid parent_uid,
                                   std::string const& client_id);

  // Load a stored profile only. Returns an empty pointer for a missing,
  // unreadable or mismatched profile. Never starts or joins registration.
  [[nodiscard]] ObjPtr<Client> SelectExistingClient(
      std::string const& client_id, Uid expected_uid, Uid expected_parent_uid);
  // Select a unique stored identity independently of its display name.
  [[nodiscard]] ObjPtr<Client> SelectExistingClient(Uid expected_uid);

  void StoreServer(ObjPtr<Server> s);
  ObjPtr<Server> GetServer(ServerId server_id);

  ObjPtr<Client> client_prefab;
  ObjPtr<RegistrationCloud> registration_cloud;

  ObjPtr<Crypto> crypto;
  ObjPtr<IPoller> poller;
  ObjPtr<DnsResolver> dns_resolver;

  ObjPtr<AdapterRegistry> adapter_registry;

  ObjPtr<TeleStatistics> tele_statistics;

 private:
  ObjPtr<Client> FindClient(std::string const& client_id);
  void StoreClient(ObjPtr<Client> client);

  SelectClientAction* FindSelectClientAction(std::string const& client_id);
  SelectClientAction& MakeSelectClient();
  SelectClientAction& MakeSelectClient(ObjPtr<Client> const& client);
#if AE_SUPPORT_REGISTRATION
  SelectClientAction& MakeSelectClient(Registration& registration,
                                       std::string const& client_id);

 public:
  Registration& RegisterClient(std::string const& client_id, Uid parent_uid);

  // For a new client on the SODIUM profile. No automatic registration.
  [[nodiscard]] PreparedRegistration PrepareRegistration(
      std::string const& client_id, Uid parent_uid);
  // Consumes the preparation even on failure. Returns nullptr for an invalid,
  // expired, unapproved or already registered client. On success, SelectClient
  // joins the same action and stores the client through the normal profile path.
  Registration* RegisterClient(PreparedRegistration&& prepared);

 private:
  std::map<std::string, std::unique_ptr<Registration>> registrations_;
#endif

  std::map<std::string, ObjPtr<Client>> clients_;
  std::map<ServerId, ObjPtr<Server>> servers_;

  std::map<std::string, std::unique_ptr<SelectClientAction>>
      select_client_actions_;
};

}  // namespace ae

#endif  // AETHER_AETHER_H_
