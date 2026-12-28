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

#ifndef AETHER_SERVER_CONNECTIONS_CLIENT_SERVER_CONNECTION_H_
#define AETHER_SERVER_CONNECTIONS_CLIENT_SERVER_CONNECTION_H_

#include <cstddef>

#include "aether/config.h"

#include "aether/ae_context.h"
#include "aether/common.h"
#include "aether/crypto/icrypto_provider.h"
#include "aether/write_action/buffer_write.h"

#include "aether/work_cloud_api/client_api/client_api_safe.h"
#include "aether/work_cloud_api/client_api/client_api_unsafe.h"
#include "aether/work_cloud_api/work_server_api/authorized_api.h"
#include "aether/work_cloud_api/work_server_api/login_api.h"

#include "aether/server_connections/server_connection.h"

namespace ae {
class Client;
class Server;
class Channel;

namespace client_server_connection_internal {
static constexpr auto kBufferCapacity = AE_SERVER_CONNECTION_BUFFER_CAPACITY;

// Exact LoginByAlias frame size, including the encrypted payload's size prefix.
// Returns size_t max if the sizes overflow or cannot be encoded. Does not
// encrypt, allocate payload storage, emit logs, or advance a nonce.
std::size_t AuthorizedApiCallSize(std::size_t authorized_payload_size,
                                std::size_t encrypt_overhead) noexcept;

class RegisteredServerUdpProbe final : public ServerUdpProbe {
 public:
  RegisteredServerUdpProbe(ProtocolContext& context, LoginApi& login,
                           ClientApiUnsafe& client_api, Uid alias);
  DataBuffer Request(Stage stage) override;
  bool Response(Stage stage, DataBuffer const& packet) override;
  DataBuffer Rebind() override;

 private:
  ProtocolContext* context_;
  LoginApi* login_;
  ClientApiUnsafe* client_api_;
  Uid alias_;
  std::uint64_t challenge_{};
};

class BufferedServerConnection : public ByteIStream {
 public:
  using Buffer = BufferWrite<DataBuffer, kBufferCapacity>;

  BufferedServerConnection(AeContext const& ae_context,
                           Ptr<Server> const& server,
                           ServerUdpProbe* probe = nullptr);

  WriteAction& Write(DataBuffer&& in_data) override;
  StreamUpdateEvent const& stream_update_event() override;
  StreamInfo stream_info() const override;
  OutDataEvent const& out_data_event() override;
  void Restream() override;

  Buffer buffer_write;
  ServerConnection server_connection;
};
}  // namespace client_server_connection_internal

/**
 * \brief Client's connection to a server for messages send.
 */
class ClientServerConnection {
 public:
  ClientServerConnection(AeContext const& ae_context, Ptr<Client> const& client,
                         Ptr<Server> const& server);
  ~ClientServerConnection();

  AE_CLASS_NO_COPY_MOVE(ClientServerConnection)

  void Restream();
  StreamInfo stream_info() const;
  ByteIStream::StreamUpdateEvent const& stream_update_event();

  WriteAction& LoginApiCall(SubApi<LoginApi> login_api);
  WriteAction& AuthorizedApiCall(SubApi<AuthorizedApi> auth_api);
  std::size_t AuthorizedApiCallSize(std::size_t authorized_payload_size) const;
  ClientApiSafe& client_safe_api();

  ServerConnection& server_connection();

 private:
  friend class WorkParentCheck;
  friend class PingCloudServers;

  void OutData(DataBuffer const& data);

  AeContext ae_context_;
  PtrView<Client> client_;
  PtrView<Server> server_;
  Uid uid_;
  Uid ephemeral_uid_;

  std::unique_ptr<ICryptoProvider> crypto_provider_;
  ProtocolContext protocol_context_;
  ClientApiUnsafe client_api_unsafe_;
  LoginApi login_api_;
  client_server_connection_internal::RegisteredServerUdpProbe udp_probe_;
  client_server_connection_internal::BufferedServerConnection
      server_connection_;
  // Runtime-only: never carry a verification over to a replacement connection.
  Duration verified_service_ping_timeout_{};
};
}  // namespace ae

#endif  // AETHER_SERVER_CONNECTIONS_CLIENT_SERVER_CONNECTION_H_
