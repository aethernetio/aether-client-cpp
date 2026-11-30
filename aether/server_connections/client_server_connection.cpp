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

#include "aether/server_connections/client_server_connection.h"

#include <algorithm>
#include <limits>
#include <random>

#include "aether/aether.h"
#include "aether/api_protocol/api_protocol.h"
#include "aether/client.h"
#include "aether/crypto/ikey_provider.h"
#include "aether/crypto/sync_crypto_provider.h"
#include "aether/server.h"
#include "aether/stream_api/api_call_adapter.h"

#include "aether/tele.h"

namespace ae {
namespace client_server_connection_internal {
namespace {
// Use the real field serializers and PackedSize codec without constructing a
// ciphertext buffer. The binary archive only asks this buffer to count bytes.
struct FramingSizeBuffer {
  seri::SeriResult Write(seri::SizeWriteTag tag) {
    if (static_cast<std::uint64_t>(tag.size) > PackedSize::kUpper) {
      return Error{seri::write_error};
    }
    std::uint8_t prefix[PackedSize::kMaxWireBytes];
    return Write(
        seri::DataWriteTag{nullptr, PackedSize{tag.size}.Serialize(prefix)});
  }
  seri::SeriResult Write(seri::DataWriteTag tag) {
    if (tag.size > std::numeric_limits<std::size_t>::max() - bytes) {
      return Error{seri::write_error};
    }
    bytes += tag.size;
    return Ok{seri::good};
  }
  seri::SeriResult Read(seri::SizeReadTag) { return Error{seri::read_error}; }
  seri::SeriResult Read(seri::DataReadTag) { return Error{seri::read_error}; }
  std::size_t bytes{};
};
}  // namespace

std::size_t AuthorizedApiCallSize(std::size_t authorized_payload_size,
                                  std::size_t encrypt_overhead) noexcept {
  auto const maximum = std::numeric_limits<std::size_t>::max();
  if (authorized_payload_size > maximum - encrypt_overhead) {
    return maximum;
  }
  auto const encrypted_size = authorized_payload_size + encrypt_overhead;
  auto archive = seri::BinaryArchive{FramingSizeBuffer{}};
  // LoginApi::LoginByAlias serializes (MessageId, Uid, DataBuffer). Only the
  // ciphertext length changes with its contents; Uid has fixed-width fields.
  if (!archive.Save(MessageId{}) || !archive.Save(Uid{}) ||
      !archive.buffer().Write(seri::SizeWriteTag{encrypted_size}) ||
      !archive.buffer().Write(seri::DataWriteTag{nullptr, encrypted_size})) {
    return maximum;
  }
  return archive.buffer().bytes;
}

class ClientKeyProvider : public ISyncKeyProvider {
 public:
  explicit ClientKeyProvider(Ptr<Client> const& client, ServerId server_id)
      : client_{client}, server_id_{server_id} {}

  CryptoNonce const& Nonce() const override {
    auto client_ptr = client_.Lock();
    assert(client_ptr);
    auto* server_key = client_ptr->server_state(server_id_);
    assert(server_key);
    server_key->Next();
    return server_key->nonce();
  }

 protected:
  PtrView<Client> client_;
  ServerId server_id_;
};

class ClientEncryptKeyProvider : public ClientKeyProvider {
 public:
  using ClientKeyProvider::ClientKeyProvider;

  Key GetKey() const override {
    auto client_ptr = client_.Lock();
    assert(client_ptr);
    auto const* server_key = client_ptr->server_state(server_id_);
    assert(server_key);

    return server_key->client_to_server();
  }
};

class ClientDecryptKeyProvider : public ClientKeyProvider {
 public:
  using ClientKeyProvider::ClientKeyProvider;

  Key GetKey() const override {
    auto client_ptr = client_.Lock();
    assert(client_ptr);
    auto const* server_key = client_ptr->server_state(server_id_);
    assert(server_key);

    return server_key->server_to_client();
  }
};

class ClientCryptoProvider final : public ICryptoProvider {
 public:
  ClientCryptoProvider(Ptr<Client> const& client, ServerId server_id)
      : encryptor_{std::make_unique<ClientEncryptKeyProvider>(client,
                                                              server_id)},
        decryptor_{
            std::make_unique<ClientDecryptKeyProvider>(client, server_id)} {}

  IEncryptProvider* encryptor() override { return &encryptor_; }
  IDecryptProvider* decryptor() override { return &decryptor_; }

 private:
  SyncEncryptProvider encryptor_;
  SyncDecryptProvider decryptor_;
};

RegisteredServerUdpProbe::RegisteredServerUdpProbe(ProtocolContext& context,
                                                   LoginApi& login,
                                                   ClientApiUnsafe& client_api,
                                                   Uid alias)
    : context_{&context},
      login_{&login},
      client_api_{&client_api},
      alias_{alias} {}

DataBuffer RegisteredServerUdpProbe::Request(Stage stage) {
  auto call = ApiContext{*login_, *context_};
  if (stage == Stage::kReachability) {
    // A one-way UDP route must not steal the server's push destination from
    // a working TCP socket. This work API does not log in or change it.
    call->GetTimeUtc();
  } else {
    // Positive, representable by both PackedSize and the server's Java long.
    std::random_device random;
    auto const upper = std::min<std::uint64_t>(
        PackedSize::kUpper, std::numeric_limits<std::int64_t>::max());
    challenge_ = std::uniform_int_distribution<std::uint64_t>{1, upper}(random);
    call->LoginByAlias(alias_, [this](ApiContext<AuthorizedApi>& auth) {
      auth->SetSessionId(challenge_);
    });
  }
  return std::move(call).Pack();
}

bool RegisteredServerUdpProbe::Response(Stage stage, DataBuffer const& packet) {
  constexpr auto methods = ClientApiUnsafe::ApiList<ClientApiUnsafe>();
  constexpr auto time_reply = api_class_declate_internal::FindRegByMethod<
      &ClientApiUnsafe::SendCurrentTimeUtc>(methods);
  constexpr auto safe_reply = api_class_declate_internal::FindRegByMethod<
      &ClientApiUnsafe::SendSafeApiData>(methods);
  if (packet.empty()) {
    return false;
  }
  if (stage == Stage::kReachability) {
    PacketReader reader{packet};
    return reader.TryExtract<MessageId>() == time_reply.kMessageId &&
           reader.TryExtract<std::int64_t>().has_value() && reader.eof();
  }
  if (challenge_ == 0 || packet.front() != safe_reply.kMessageId) {
    return false;
  }
  // Observe the authenticated echo only during dispatch from this candidate.
  // The normal decoder also delivers any application pushes in the packet.
  bool matched = false;
  Subscription echo =
      client_api_->client_api_safe().session_id_event().Subscribe(
          [&matched, expected = challenge_](std::uint64_t id) {
            matched |= id == expected;
          });
  return ApiParser{*context_, packet}.Parse(*client_api_) && matched;
}

DataBuffer RegisteredServerUdpProbe::Rebind() {
  auto call = ApiContext{*login_, *context_};
  call->LoginByAlias(
      alias_, [](ApiContext<AuthorizedApi>& auth) { auth->SetSessionId(0); });
  return std::move(call).Pack();
}

BufferedServerConnection::BufferedServerConnection(AeContext const& ae_context,
                                                   Ptr<Server> const& server,
                                                   ServerUdpProbe* probe)
    : buffer_write{ae_context,
                   [&](DataBuffer&& in_data) -> WriteAction* {
                     if (server_connection.stream_info().is_writable) {
                       return &server_connection.Write(std::move(in_data));
                     }
                     return nullptr;
                   }},
      server_connection{ae_context, server, probe} {
  if (server_connection.stream_info().is_writable) {
    buffer_write.buffer_off();
  }
  server_connection.stream_update_event().Subscribe([&]() {
    if (server_connection.stream_info().is_writable) {
      if (buffer_write.is_buffer_on()) {
        buffer_write.buffer_off();
      }
    } else {
      if (!buffer_write.is_buffer_on()) {
        buffer_write.buffer_on();
      }
    }
  });
}

WriteAction& BufferedServerConnection::Write(DataBuffer&& in_data) {
  return buffer_write.Write(std::move(in_data));
}

BufferedServerConnection::StreamUpdateEvent const&
BufferedServerConnection::stream_update_event() {
  return server_connection.stream_update_event();
}

StreamInfo BufferedServerConnection::stream_info() const {
  return server_connection.stream_info();
}

BufferedServerConnection::OutDataEvent const&
BufferedServerConnection::out_data_event() {
  return server_connection.out_data_event();
}
void BufferedServerConnection::Restream() { server_connection.Restream(); }

}  // namespace client_server_connection_internal

ClientServerConnection::ClientServerConnection(AeContext const& ae_context,
                                               Ptr<Client> const& client,
                                               Ptr<Server> const& server)
    : ae_context_{ae_context},
      client_{client},
      server_{server},
      uid_{client->uid()},
      ephemeral_uid_{client->ephemeral_uid()},
      crypto_provider_{std::make_unique<
          client_server_connection_internal::ClientCryptoProvider>(
          client, server->server_id)},
      protocol_context_{ae_context},
      client_api_unsafe_{ae_context.event_system(),
                         *crypto_provider_->decryptor()},
      login_api_{*crypto_provider_->encryptor()},
      udp_probe_{protocol_context_, login_api_, client_api_unsafe_,
                 ephemeral_uid_},
      server_connection_{ae_context_, server, &udp_probe_} {
  AETHER_TELED_DEBUG("Client server connection from {}:e-{} to {}", uid_,
                 ephemeral_uid_, server->server_id);

  server_connection_.out_data_event().Subscribe(
      MethodPtr<&ClientServerConnection::OutData>{this});
}

ClientServerConnection::~ClientServerConnection() {
  auto server = server_.Lock();
  assert(server);
  AETHER_TELED_DEBUG("Destroy client server connection from {}:e-{} to {}", uid_,
                 ephemeral_uid_, server->server_id);
}

void ClientServerConnection::Restream() { server_connection_.Restream(); }

StreamInfo ClientServerConnection::stream_info() const {
  return server_connection_.stream_info();
}

ByteIStream::StreamUpdateEvent const&
ClientServerConnection::stream_update_event() {
  return server_connection_.stream_update_event();
}

WriteAction& ClientServerConnection::LoginApiCall(SubApi<LoginApi> login_api) {
  auto packet = std::move(login_api)(ApiContext{login_api_, protocol_context_});
  return server_connection_.Write(std::move(packet));
}

WriteAction& ClientServerConnection::AuthorizedApiCall(
    SubApi<AuthorizedApi> auth_api) {
  auto api_call = ApiContext{login_api_, protocol_context_};
  api_call->LoginByAlias(ephemeral_uid_, std::move(auth_api));
  return server_connection_.Write(std::move(api_call));
}

std::size_t ClientServerConnection::AuthorizedApiCallSize(
    std::size_t authorized_payload_size) const {
  return client_server_connection_internal::AuthorizedApiCallSize(
      authorized_payload_size,
      crypto_provider_->encryptor()->EncryptOverhead());
}

ClientApiSafe& ClientServerConnection::client_safe_api() {
  return client_api_unsafe_.client_api_safe();
}

ServerConnection& ClientServerConnection::server_connection() {
  return server_connection_.server_connection;
}

void ClientServerConnection::OutData(DataBuffer const& data) {
  auto parser = ApiParser{protocol_context_, data};
  [[maybe_unused]] auto res = parser.Parse(client_api_unsafe_);
  assert(res && "Not all data parsed");
}

}  // namespace ae
