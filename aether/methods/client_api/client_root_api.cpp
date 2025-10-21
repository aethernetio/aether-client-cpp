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

#include "aether/methods/client_api/client_root_api.h"

namespace ae {
ClientRootApi::ClientRootApi(ProtocolContext& protocol_context)
    : ApiClass{protocol_context},
      ReturnResultApi{protocol_context},
      ApiClassImpl{protocol_context} {}

void ClientRootApi::SendSafeApiData(ApiParser&, DataBuffer data) {
  send_safe_api_data_event.Emit(std::move(data));
}

}  // namespace ae
