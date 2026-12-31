#include <iostream>

#include "aether-objects/domain_storage/ram_domain_storage.h"
#include "aether-objects/obj/domain.h"
#include "aether/aether.h"
#include "aether/adapter_registry.h"
#include "aether/client.h"
#include "aether/crypto/key_gen.h"
#include "aether/env.h"

int main() {
  using namespace ae;
  AeEnv context;
  RamDomainStorage storage;
  Domain domain{storage, &context};
  auto aether = Aether::ptr::Create(CreateWith{domain});
  context.SetAether(aether);
  aether->client_prefab = Client::ptr::Create(CreateWith{domain}, aether);
  aether->client_prefab.Save();

  const Uid parent{{1}};
  const Uid uid{{2}};
  const Uid other{{3}};
  auto select = [&](std::string const& name, Uid id, Uid owner) {
    return aether->SelectExistingClient(name, id, owner);
  };
  if (select("service", uid, parent) || select("missing", uid, parent)) return 1;
  ClientConfig config{};
  config.parent_uid = parent;
  config.uid = uid;
  config.ephemeral_uid = Uid{{4}};
  if (!CryptoSyncKeygen(config.master_key)) return 2;
#if AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
  aether->adapter_registry = AdapterRegistry::ptr::Create(CreateWith{domain});
  config.cloud.push_back({21, {Endpoint{{IpV4Addr{{127, 0, 0, 1}}, 9023},
                                        Protocol::kWebSocketSecure}}});
  if (aether->ImportClientConfig(config, "service", other, parent)) return 8;
  config.cloud.push_back(config.cloud.front());
  if (aether->ImportClientConfig(config, "service", uid, parent)) return 9;
  config.cloud.pop_back();
  auto stored = aether->ImportClientConfig(config, "service", uid, parent);
  if (aether->ImportClientConfig(config, "duplicate", uid, parent)) return 10;
#else
  auto stored = aether->CreateClient(config, "service");
#endif
  if (!stored) return 3;
  auto selected = select("service", uid, parent);
  if (!selected || selected->uid() != uid || selected->parent_uid() != parent ||
      selected->id() != "service") {
    return 4;
  }
  if (select("Service", uid, parent) || select("", uid, parent) ||
      select("service", other, parent) || select("service", uid, other) ||
      select("service", {}, parent) || select("service", uid, {})) {
    return 5;
  }
#if AE_SUPPORT_REGISTRATION && AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305
  // Preparation refuses a stored profile, a registration or a pending action.
  // The failed lookups must leave both names available for explicit enrollment.
  if (!aether->PrepareRegistration("Service", parent) ||
      !aether->PrepareRegistration("missing", parent)) {
    return 6;
  }
#endif
  if (!select("service", uid, parent)) return 7;
  if (!aether->SelectExistingClient(uid) || aether->SelectExistingClient(other) ||
      aether->SelectExistingClient(Uid{})) return 8;
  std::cout << "PASS existing profile, repeat and strict identity checks\n";
}
