#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "aether/types/client_config.h"

namespace ae {
struct Aep1Profile {
  ClientConfig client;
  std::vector<Key> root_signers;
  std::vector<std::string> registration_uris;
};

// Reads and authenticates a profile without opening connections or writing it.
// The caller must still verify Accounts authorization and its trusted network.
Aep1Profile ReadAep1Profile(std::filesystem::path const& path,
                           std::string_view password, std::string_view origin,
                           Uid expected_uid, Uid expected_parent);
}  // namespace ae
