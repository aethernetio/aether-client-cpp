#include <iostream>
#include <string>

#include <openssl/crypto.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "aether/domain_storage/aep1_profile.h"

int main(int argc, char** argv) {
  if (argc != 6 || std::string_view{argv[1]} != "inspect-profile") return 64;
  std::string password;
  char c{};
  while (std::cin.get(c) && c != '\n' && password.size() <= 4096) password += c;
  int code = 1;
  try {
    auto uid = std::string_view{argv[4]};
    auto parent = std::string_view{argv[5]};
    if (uid.size() != 36 || parent.size() != 36) throw std::invalid_argument("UID");
    auto profile = ae::ReadAep1Profile(argv[2], password, argv[3],
        ae::Uid::FromString(ae::UidString{uid}),
        ae::Uid::FromString(ae::UidString{parent}));
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer{buffer};
    writer.StartObject();
    writer.Key("uid"); writer.String(ae::Format("{}", profile.client.uid).c_str());
    writer.Key("parent"); writer.String(ae::Format("{}", profile.client.parent_uid).c_str());
    writer.Key("environment"); writer.String(argv[3]);
    writer.EndObject();
    std::cout << buffer.GetString() << '\n';
    code = 0;
  } catch (std::exception const&) {
    std::cerr << "Profile rejected\n";
  }
  OPENSSL_cleanse(password.data(), password.size());
  return code;
}
