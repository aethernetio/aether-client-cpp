#include <winsock2.h>

#include <sodium.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "aether/crypto/key_gen.h"
#include "aether/registration/api/client_reg_api_unsafe.h"
#include "aether/registration/api/registration_root_api.h"
#include "aether/registration/proof_of_work.h"
#include "aether/registration/registration_crypto_provider.h"
#include "aether/vector_buffer.h"

namespace {
using namespace ae;  // NOLINT: standalone fixture.

void Require(bool condition, char const* message) {
  if (!condition) {
    throw std::runtime_error{message};
  }
}

class Loopback {
 public:
  explicit Loopback(unsigned short port) {
    WSADATA data{};
    Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "WSAStartup");
    socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    Require(socket_ != INVALID_SOCKET, "socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    DWORD const timeout_ms = 8000;
    Require(setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<char const*>(&timeout_ms),
                       sizeof(timeout_ms)) == 0,
            "setsockopt");
    Require(connect(socket_, reinterpret_cast<sockaddr*>(&address),
                    sizeof(address)) == 0,
            "connect to local Java server");
  }

  ~Loopback() {
    closesocket(socket_);
    WSACleanup();
  }

  void Write(DataBuffer const& packet) {
    DataBuffer framed;
    VectorBuffer<PacketSize> buffer{framed};
    buffer.Write(seri::SizeWriteTag{packet.size()});
    buffer.Write(seri::DataWriteTag{packet.data(), packet.size()});
    for (std::size_t offset = 0; offset < framed.size();) {
      auto const n =
          send(socket_, reinterpret_cast<char const*>(framed.data() + offset),
               static_cast<int>(framed.size() - offset), 0);
      Require(n > 0, "send");
      offset += static_cast<std::size_t>(n);
    }
  }

  DataBuffer Read() {
    DataBuffer header;
    while (header.size() < PacketSize::kMaxWireBytes) {
      header.push_back(ReadByte());
      if (PacketSize::WireBytesNeeded(header.data(), header.size()) == 0) {
        continue;
      }
      PacketSize size{};
      Require(size.Deserialize(header.data(), header.size()), "frame length");
      Require(static_cast<std::size_t>(size) <= 65536,
              "fixture frame too large");
      DataBuffer packet(static_cast<std::size_t>(size));
      for (std::size_t offset = 0; offset < packet.size();) {
        auto const n =
            recv(socket_, reinterpret_cast<char*>(packet.data() + offset),
                 static_cast<int>(packet.size() - offset), 0);
        Require(n > 0, "read response frame");
        offset += static_cast<std::size_t>(n);
      }
      return packet;
    }
    throw std::runtime_error{"invalid frame header"};
  }

 private:
  std::uint8_t ReadByte() {
    std::uint8_t byte{};
    Require(recv(socket_, reinterpret_cast<char*>(&byte), 1, 0) == 1,
            "read response frame header");
    return byte;
  }

  SOCKET socket_{INVALID_SOCKET};
};

void Run(char const* signer_file, unsigned short port) {
  Require(sodium_init() >= 0, "sodium initialization");
  std::ifstream input{signer_file};
  std::string hex;
  input >> hex;
  SodiumSignPublicKey signer{};
  std::size_t length{};
  Require(sodium_hex2bin(signer.key.data(), signer.key.size(), hex.data(),
                         hex.size(), nullptr, &length, nullptr) == 0 &&
              length == signer.key.size(),
          "read fixture signer");
  Key const root_signer{signer};
  constexpr auto parent =
      Uid::FromString("b1ac52c8-8d94-bd39-4c01-a631ac594165");

  EventSystem events;
  TaskScheduler scheduler;
  ProtocolContext protocol{scheduler, events};
  RegistrationCryptoProvider root_crypto;
  RegistrationCryptoProvider global_crypto;
  RegistrationRootApi api{*root_crypto.encryptor(), *global_crypto.encryptor()};
  ClientRegRootApi replies{events, *root_crypto.decryptor(),
                           *global_crypto.decryptor()};
  Loopback socket{port};
  auto push = [&](auto const& call) {
    ApiContext frame{api, protocol};
    call(frame);
    socket.Write(std::move(frame).Pack());
  };
  auto receive = [&](auto const& done) {
    for (int i = 0; i < 12 && !done(); ++i) {
      auto packet = socket.Read();
      ApiParser parser{protocol, packet};
      Require(parser.Parse(replies), "registration response decoding");
      scheduler.Update();
    }
    Require(done(), "expected registration response");
  };

  std::optional<SignedKey> server_key;
  Subscription on_key = replies.server_pub_key_event.Subscribe(
      [&](SignedKey key) { server_key = std::move(key); });
  push([](auto& frame) { frame->GetPublicKey(kDefaultCryptoLibProfile); });
  receive([&] { return server_key.has_value(); });
  Require(CryptoSignVerify(server_key->sign, server_key->key, root_signer),
          "verify fixture registration key");
  root_crypto.SetEncryptionKey(server_key->key);
  auto const return_key = root_crypto.GetDecryptionKey();

  std::optional<PowParams> challenge;
  Subscription on_challenge = replies.pow_params_event.Subscribe(
      [&](PowParams value) { challenge = std::move(value); });
  push([&](auto& frame) {
    frame->Enter(kDefaultCryptoLibProfile,
                 [&](ApiContext<ServerRegistrationApi>& reg) {
                   reg->SetReturnKey(return_key);
                   reg->RequestProofOfWorkData(parent, PowMethod::kBCryptCrc32);
                 });
  });
  receive([&] { return challenge.has_value(); });
  Require(CryptoSignVerify(challenge->global_key.sign,
                           challenge->global_key.key, root_signer),
          "verify fixture global key");
  global_crypto.SetEncryptionKey(challenge->global_key.key);
  auto const master = global_crypto.GetDecryptionKey();
  auto const proof = ProofOfWork::ComputeProofOfWork(
      challenge->pool_size, challenge->salt, challenge->password_suffix,
      challenge->max_hash_value);

  std::optional<RegistrationResponse> registered;
  bool completed = false;
  Subscription on_finish;
  SubApi<GlobalRegServerApi> finish_calls{
      [&](ApiContext<GlobalRegServerApi>& global) {
        global->SetMasterKey(master);
        auto finish = global->Finish();
        on_finish = finish.Subscribe([&](auto const& result) {
          if (result.IsOk()) {
            registered = result.value();
          }
          completed = true;
        });
      }};
  push([&](auto& frame) {
    frame->Enter(
        kDefaultCryptoLibProfile, [&](ApiContext<ServerRegistrationApi>& reg) {
          reg->Registration(challenge->salt, challenge->password_suffix, proof,
                            parent, std::move(finish_calls));
        });
  });
  receive([&] { return completed; });
  Require(registered && !registered->uid.empty(),
          "legacy registration rejected");
  std::cout << "PASS legacy registration 3 with encrypted global response 4\n";

  Key replacement;
  Require(CryptoSyncKeygen(replacement), "generate fixture replacement key");
  std::optional<RecoveryResult> recovered;
  int recovery_replies = 0;
  Subscription on_recovery = replies.recovered_client_state_event().Subscribe(
      [&](RecoveryResult const& result) {
        recovered = result;
        ++recovery_replies;
      });
  push([&](auto& frame) {
    frame->Enter(kDefaultCryptoLibProfile,
                 [&](ApiContext<ServerRegistrationApi>& reg) {
                   reg->Recovery(registered->uid, master, replacement);
                 });
  });
  receive([&] { return recovery_replies == 2; });
  Require(recovered->alias == registered->ephemeral_uid &&
              recovered->cloud == registered->cloud,
          "recovery identity or cloud changed");
  std::cout << "PASS recovery 8, root response 69, and encrypted registration "
               "stream 5\n";
}
}  // namespace

int main(int argc, char** argv) {
  try {
    Require(argc == 2, "usage: registration-local.exe fixture-public-signer");
    Run(argv[1], 29010);
  } catch (std::exception const& error) {
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
  }
}
