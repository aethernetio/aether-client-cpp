#include "aether/domain_storage/aep1_profile.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <rapidjson/document.h>

#include "aether/types/packed_size.h"

namespace ae {
namespace {
constexpr std::size_t kLimit = 2 * 1024 * 1024;

void Require(bool valid) {
  if (!valid) throw std::runtime_error("Invalid AEP1 profile");
}

struct Secret {
  explicit Secret(std::size_t size) : bytes(size) {}
  ~Secret() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
  std::vector<unsigned char> bytes;
};

std::string_view String(rapidjson::Value const& object, char const* name) {
  Require(object.IsObject());
  auto const field = object.FindMember(name);
  Require(field != object.MemberEnd() && field->value.IsString());
  return {field->value.GetString(), field->value.GetStringLength()};
}

Uid TextUid(std::string_view id) {
  Require(id.size() == 36);
  for (std::size_t i = 0; i < id.size(); ++i) {
    auto const c = id[i];
    Require(i == 8 || i == 13 || i == 18 || i == 23 ? c == '-'
        : (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
  }
  return Uid::FromString(UidString{id});
}

class Reader {
 public:
  explicit Reader(std::span<unsigned char const> bytes) : bytes_{bytes} {}
  std::span<unsigned char const> Take(std::size_t n) {
    Require(n <= bytes_.size());
    auto value = bytes_.first(n);
    bytes_ = bytes_.subspan(n);
    return value;
  }
  unsigned Byte() { return Take(1).front(); }
  std::uint16_t Short() {
    auto data = Take(2);
    return static_cast<std::uint16_t>(data[0] | (data[1] << 8));
  }
  std::size_t Count() {
    auto n = PackedSize::WireBytesNeeded(bytes_.data(), bytes_.size());
    Require(n != 0);
    auto data = Take(n);
    auto size = ae::Deserialize<PackedSize>(data.data(), data.size());
    Require(size.bytes_read == n);
    auto count = static_cast<std::uint64_t>(size.value);
    Require(count <= bytes_.size());
    return static_cast<std::size_t>(count);
  }
  std::string Text() {
    auto data = Take(Count());
    Require(!data.empty() && std::find(data.begin(), data.end(), 0) == data.end());
    return {reinterpret_cast<char const*>(data.data()), data.size()};
  }
  Uid Id() {
    Uid value{};
    Copy(value.value);
    return value;
  }
  template<class Buffer>
  void Copy(Buffer& out) {
    auto data = Take(std::size(out));
    std::copy(data.begin(), data.end(), std::begin(out));
  }
  Key Signer() {
    Require(Byte() == 10);
    SodiumSignPublicKey key{};
    Copy(key.key);
    return Key{key};
  }
  Address EndpointAddress() {
    switch (Byte()) {
      case 1: {
        IpV4Addr ip{};
        Copy(ip.ipv4_value);
        return ip;
      }
      case 2: {
        IpV6Addr ip{};
        Copy(ip.ipv6_value);
        return ip;
      }
      case 3: return NamedAddr{Text()};
      default: Require(false); return {};
    }
  }
  bool Done() const { return bytes_.empty(); }

 private:
  std::span<unsigned char const> bytes_;
};

Aep1Profile DecodeState(Reader r, std::string_view format, Uid uid, Uid parent) {
  if (format == "aether-client-state-java-v1") {
    Require(r.Byte() == 1);
  } else {
    Require(format == "aether-client-state-v1");
  }
  Aep1Profile profile;
  for (auto n = r.Count(); n; --n) profile.registration_uris.push_back(r.Text());
  std::map<ServerId, ServerConfig> servers;
  for (auto n = r.Count(); n; --n) {
    ServerConfig server{};
    server.id = r.Short();
    for (auto addresses = r.Count(); addresses; --addresses) {
      auto address = r.EndpointAddress();
      for (auto ports = r.Count(); ports; --ports) {
        auto protocol = r.Byte();
        auto port = r.Short();
        Require(protocol <= 3 && port != 0);
        server.endpoints.push_back({{address, port}, static_cast<Protocol>(protocol)});
      }
    }
    for (auto keys = r.Count(); keys; --keys) {
      auto key = r.Signer();
      Require(r.Byte() == 1);
      SignSodium sign{};
      r.Copy(sign.signature);
      server.signing_keys.push_back({std::move(key), Sign{sign}});
    }
    Require(!server.endpoints.empty() && servers.emplace(server.id, std::move(server)).second);
  }
  std::set<Uid> clients;
  std::set<ServerId> own_servers;
  for (auto n = r.Count(); n; --n) {
    auto id = r.Id();
    Require(clients.insert(id).second);
    for (auto entries = r.Count(); entries; --entries) {
      auto sid = r.Short();
      if (id != uid) continue;
      auto server = servers.find(sid);
      Require(server != servers.end() && own_servers.insert(sid).second);
      profile.client.cloud.push_back(server->second);
    }
    for (auto weights = r.Count(); weights; --weights) r.Take(10);
  }
  for (auto n = r.Count(); n; --n) profile.root_signers.push_back(r.Signer());
  Require(r.Byte() == 0);
  r.Take(8);
  profile.client.parent_uid = r.Id();
  r.Take(12);
  profile.client.uid = r.Id();
  profile.client.ephemeral_uid = r.Id();
  Require(r.Byte() == 6);
  SodiumChacha20Poly1305Key key{};
  r.Copy(key.key);
  profile.client.master_key = Key{key};
  OPENSSL_cleanse(key.key.data(), key.key.size());
  Require(r.Done() && profile.client.uid == uid && profile.client.parent_uid == parent &&
          !profile.client.ephemeral_uid.empty() && !profile.client.cloud.empty() &&
          !profile.root_signers.empty() && !profile.registration_uris.empty());
  return profile;
}
}  // namespace

Aep1Profile ReadAep1Profile(std::filesystem::path const& path,
                           std::string_view password, std::string_view origin,
                           Uid expected_uid, Uid expected_parent) {
  Require(!expected_uid.empty() && !expected_parent.empty() &&
          origin.starts_with("https://") && password.size() <= 4096);
  std::size_t password_units = 0;
  for (unsigned char c : password) {
    if ((c & 0xc0U) != 0x80U) password_units += c >= 0xf0U ? 2 : 1;
  }
  Require(password_units >= 12);
  Require(std::filesystem::is_regular_file(std::filesystem::symlink_status(path)));
  std::ifstream input(path, std::ios::binary);
  std::vector<unsigned char> file(kLimit + 1);
  input.read(reinterpret_cast<char*>(file.data()), file.size());
  auto const size = static_cast<std::size_t>(input.gcount());
  Require(input.eof() && size > 48 && size <= kLimit &&
          std::equal(file.begin(), file.begin() + 4, "AEP1"));
  Secret key(32);
  Require(PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                            file.data() + 4, 16, 600000, EVP_sha256(), 32,
                            key.bytes.data()) == 1);
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx{
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free};
  Require(ctx && EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr,
                                    key.bytes.data(), file.data() + 20) == 1);
  int ignored{}, written{}, tail{};
  Secret plain(size - 48 + 1);
  Require(EVP_DecryptUpdate(ctx.get(), nullptr, &ignored, file.data(), 4) == 1 &&
          EVP_DecryptUpdate(ctx.get(), plain.bytes.data(), &written, file.data() + 32,
                            static_cast<int>(size - 48)) == 1 &&
          EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16,
                              file.data() + size - 16) == 1 &&
          EVP_DecryptFinal_ex(ctx.get(), plain.bytes.data() + written, &tail) == 1);
  Require(static_cast<std::size_t>(written + tail) == size - 48 &&
          std::find(plain.bytes.begin(), plain.bytes.end() - 1, 0) == plain.bytes.end() - 1);
  rapidjson::Document json;
  json.ParseInsitu<rapidjson::kParseValidateEncodingFlag>(reinterpret_cast<char*>(plain.bytes.data()));
  Require(!json.HasParseError() && json.IsObject() && json.HasMember("selection") && json.HasMember("grant"));
  auto const& selection = json["selection"];
  auto const& grant = json["grant"];
  Require(String(selection, "origin") == origin && TextUid(String(selection, "uid")) == expected_uid &&
          TextUid(String(grant, "parent")) == expected_parent);
  auto const root = TextUid(String(selection, "root"));
  auto const kind = String(selection, "kind");
  auto const anonymous = Uid::FromString("237e2dc0-21a4-4e83-8184-c43052f93b79");
  Require((kind == "root" && root == expected_uid && expected_parent == anonymous) ||
          (kind == "client" && root == expected_parent && root != expected_uid));
  auto const encoded = String(grant, "state");
  Require(!encoded.empty() && encoded.size() < 1400000 && encoded.size() % 4 != 1);
  Secret base64(encoded.size() + (4 - encoded.size() % 4) % 4);
  std::fill(base64.bytes.begin(), base64.bytes.end(), '=');
  for (std::size_t i = 0; i < encoded.size(); ++i) {
    auto c = encoded[i];
    Require((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-');
    base64.bytes[i] = c == '_' ? '/' : c == '-' ? '+' : static_cast<unsigned char>(c);
  }
  Secret state(base64.bytes.size() / 4 * 3);
  auto const decoded = EVP_DecodeBlock(state.bytes.data(), base64.bytes.data(),
                                      static_cast<int>(base64.bytes.size()));
  Require(decoded >= 0);
  auto const length = static_cast<std::size_t>(decoded) - (base64.bytes.size() - encoded.size());
  Require(length <= 1024 * 1024);
  return DecodeState(Reader{std::span{state.bytes}.first(length)}, String(grant, "format"),
                     expected_uid, expected_parent);
}
}  // namespace ae
