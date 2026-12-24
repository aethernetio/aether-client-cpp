/*
 * Copyright 2025 Aethernet Inc.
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

#include "aether/work_cloud_api/client_api/client_api_unsafe.h"
#include "aether/diagnostics/presence_api_trace.h"

#include "aether/tele.h"

namespace ae {
ClientApiUnsafe::ClientApiUnsafe(EventSystem& event_system,
                                 IDecryptProvider& decrypt_provider)

    : server_pub_key_event{event_system},
      pow_params_event{event_system},
      resolved_servers_event{event_system},

      registration_direct_event{event_system},
      my_ip_event{event_system},

      decrypt_provider_{&decrypt_provider},
      client_safe_api_{event_system},
      recovered_client_state_event_{event_system}
#if AE_SUPPORT_REGISTRATION
      , client_reg_safe_api_{recovered_client_state_event_}
#endif
{}

void ClientApiUnsafe::SendRecoveredClientState(RecoveryResult result) {
  recovered_client_state_event_.Emit(result);
}

#if AE_SUPPORT_REGISTRATION
void ClientApiUnsafe::EnterRegistration(SubApi<ClientRegApiSafe> stream) {
  auto& context = server_context();
  auto payload = decrypt_provider_->Decrypt(std::move(stream).buffer());
  auto parser = ApiParser{context.protocol_context(), payload};
  if (payload.empty() || !parser.Parse(client_reg_safe_api_)) {
    context.reader().Cancel();
  }
}
#endif

void ClientApiUnsafe::SendSafeApiData(SubApi<ClientApiSafe> sub_api) {
  ParseSafeApiData(std::move(sub_api), std::nullopt);
}

void ClientApiUnsafe::SendSafeApiDataMulti(std::int16_t back_id,
                                          SubApi<ClientApiSafe> sub_api) {
  ParseSafeApiData(std::move(sub_api), back_id);
}

void ClientApiUnsafe::ParseSafeApiData(SubApi<ClientApiSafe> sub_api,
                                      std::optional<std::int16_t> back_id) {
  auto unsafe_data = decrypt_provider_->Decrypt(std::move(sub_api).buffer());
  AETHER_TELED_DEBUG("Client api unsafe bytes {}", unsafe_data.size());

  auto parser = ApiParser{server_context().protocol_context(), unsafe_data};
  // A response marker applies only to this decrypted packet.
  client_safe_api_.ResetResponseContext();
  // not fully parsed
  auto const previous_back_id = client_safe_api_.response_back_id_;
  client_safe_api_.response_back_id_ = back_id;
  auto const parsed = parser.Parse(client_safe_api_);
  client_safe_api_.response_back_id_ = previous_back_id;
  if (!parsed) {
    server_context().reader().Cancel();
  }
}

void ClientApiUnsafe::SendAsymmetricPublicKey(SignedKey key) {
  server_pub_key_event.Emit(std::move(key));
}

void ClientApiUnsafe::SendPowParams(PowParams params) {
  pow_params_event.Emit(std::move(params));
}

void ClientApiUnsafe::SendResolvedServers(
    std::vector<ServerDescriptor> servers) {
  resolved_servers_event.Emit(std::move(servers));
}

void ClientApiUnsafe::SendRegistrationDirect(RegistrationDirectResult result) {
  registration_direct_event.Emit(std::move(result));
}

void ClientApiUnsafe::SendMyIpInfo(InfoIp info) {
  my_ip_event.Emit(std::move(info));
}

// The connectivity probe consumes its reply on the candidate socket. A
// delayed duplicate can still reach the regular decoder after handover.
void ClientApiUnsafe::SendCurrentTimeUtc(std::int64_t) {}

}  // namespace ae
