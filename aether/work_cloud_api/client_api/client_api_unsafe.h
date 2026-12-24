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

#ifndef AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_UNSAFE_H_
#define AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_UNSAFE_H_


#include "aether/api_protocol/api_protocol.h"
#include "aether/work_cloud_api/info_ip.h"


#include "aether/crypto/icrypto_provider.h"

#include "aether/work_cloud_api/client_api/client_api_safe.h"
#include "aether/events/events.h"
#include "aether/crypto/signed_key.h"
#include "aether/work_cloud_api/server_descriptor.h"
#include "aether/registration/api/server_registration_api.h"
#include "aether/registration/api/client_reg_api_safe.h"
#include "aether/registration/api/recovery_result.h"
#include "aether/types/server_id.h"
#include "aether/types/uid.h"


namespace ae {



struct RegistrationDirectResult {
  AE_REFLECT_MEMBERS(ephemeral_uid, uid, cloud)
  Uid ephemeral_uid;
  Uid uid;
  std::vector<ServerId> cloud;
};

class ClientApiUnsafe : public DeclareApi<ClientApiUnsafe> {

 public:
  explicit ClientApiUnsafe(EventSystem& event_system,
                           IDecryptProvider& decrypt_provider);

  void SendSafeApiData(SubApi<ClientApiSafe> sub_api);
  void SendSafeApiDataMulti(std::int16_t back_id,
                            SubApi<ClientApiSafe> sub_api);

  Event<void(SignedKey)> server_pub_key_event;
  Event<void(PowParams)> pow_params_event;
  Event<void(std::vector<ServerDescriptor>)> resolved_servers_event;


  Event<void(RegistrationDirectResult)> registration_direct_event;
  Event<void(InfoIp)> my_ip_event;



  auto const& recovered_client_state_event() const {
    return recovered_client_state_event_;
  }
  void SendRecoveredClientState(RecoveryResult result);
#if AE_SUPPORT_REGISTRATION
  void EnterRegistration(SubApi<ClientRegApiSafe> stream);
#endif

  void SendAsymmetricPublicKey(SignedKey key);
  void SendPowParams(PowParams params);
  void SendResolvedServers(std::vector<ServerDescriptor> servers);


  void SendRegistrationDirect(RegistrationDirectResult result);
  void SendCurrentTimeUtc(std::int64_t time);
  void SendMyIpInfo(InfoIp info);

#if AE_SUPPORT_REGISTRATION
#  define AE_REGISTRATION_ENTER_METHOD METHOD(5, EnterRegistration),
#else
#  define AE_REGISTRATION_ENTER_METHOD
#endif
  API_LIST(AE_REGISTRATION_ENTER_METHOD METHOD(69, SendRecoveredClientState), METHOD(3, SendSafeApiDataMulti), METHOD(4, SendSafeApiData), METHOD(70, SendAsymmetricPublicKey),
           METHOD(67, SendPowParams), METHOD(66, SendRegistrationDirect),
           METHOD(68, SendResolvedServers), METHOD(46, SendCurrentTimeUtc),
           METHOD(47, SendMyIpInfo))
#undef AE_REGISTRATION_ENTER_METHOD

  ClientApiSafe& client_api_safe() { return client_safe_api_; }

 private:
  void ParseSafeApiData(SubApi<ClientApiSafe> sub_api,
                        std::optional<std::int16_t> back_id);
  IDecryptProvider* decrypt_provider_;
  ClientApiSafe client_safe_api_;
  Event<void(RecoveryResult const&)> recovered_client_state_event_;
#if AE_SUPPORT_REGISTRATION
  ClientRegApiSafe client_reg_safe_api_;
#endif
};
}  // namespace ae

#endif  // AETHER_WORK_CLOUD_API_CLIENT_API_CLIENT_API_UNSAFE_H_
