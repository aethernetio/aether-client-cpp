# Copyright 2024 Aethernet Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.16.0)

list(APPEND aether_srcs
            "client_messages/priority_send_queue.cpp"
            "client_messages/raw_resource.cpp"
            "peer/peer_crypto.cpp"
            "peer/peer_delivery.cpp"
            "peer/peer_message_codec.cpp"
            "peer/peer_protocol.cpp"
            "peer/peer_udp.cpp"
            "peer/peer_tcp.cpp"
            "peer/peer_transport.cpp"
            "peer/peer_identity.cpp"
            "peer/rendezvous_protocol.cpp"
            "peer/rendezvous_client.cpp"
            "aether_app.cpp"
            "aether.cpp"
            "aether_tele.cpp"
            "telemetry_namespaces.cpp"
            "telemetry_capture.cpp"
            "telemetry_delivery.cpp"
            "adapter_registry.cpp"
            "client_connectivity_policy.cpp"
            "client.cpp"
            "cloud.cpp"
            "registration_cloud.cpp"
            "work_cloud.cpp"
            "server.cpp"
            "server_keys.cpp"
            "socket_initializer.cpp"
            "tele_statistics.cpp"
            "env.cpp"
            )

list(APPEND aether_srcs
            "aether_c/c_uid.cpp"
            "aether_c/aether_capi.cpp")

list(APPEND aether_srcs
            "types/address.cpp")

list(APPEND aether_srcs
            "transport/websocket/websocket.cpp"
            "transport/websocket/native_websocket_backend.cpp"
            "transport/websocket/browser_websocket_backend.cpp"
            "transport/websocket/disabled_websocket_backend.cpp")

if(APPLE AND AE_NATIVE_WEBSOCKET)
  list(APPEND aether_srcs "transport/websocket/apple_websocket_backend.cpp")
endif()

list(APPEND aether_srcs
            "poller/epoll_poller.cpp"
            "poller/kqueue_poller.cpp"
            "poller/freertos_poller.cpp"
            "poller/win_poller.cpp")

list(APPEND aether_srcs
            "dns/dns_resolve.cpp"
            "dns/dns_c_ares.cpp"
            "dns/dns_system.cpp"
            "dns/esp32_dns_resolve.cpp")

list(APPEND aether_srcs
            "ae_actions/query_peer_presence.cpp"
            "ae_actions/get_servers.cpp"
            "ae_actions/ping.cpp"
            "ae_actions/check_access_for_send_message.cpp"
            "ae_actions/telemetry.cpp"
            "ae_actions/select_client.cpp")

list(APPEND aether_srcs
            "registration/api/client_reg_api_unsafe.cpp"
            "registration/api/global_reg_server_api.cpp"
            "registration/api/registration_root_api.cpp"
            "registration/api/server_registration_api.cpp"
            "registration/proof_of_work.cpp"
            "registration/registration.cpp"
            "registration/registration_crypto_provider.cpp"
            "registration/root_server_select_stream.cpp")

list(APPEND aether_srcs
            "adapters/adapter.cpp"
            "adapters/wifi_adapter.cpp"
            "adapters/ethernet.cpp"
            "adapters/lora_module_adapter.cpp"
            "adapters/modem_adapter.cpp"
            "adapters/parent_lora_module.cpp"
            "adapters/parent_modem.cpp"
            "adapters/parent_wifi.cpp"
            )

list(APPEND aether_srcs
            "access_points/access_point.cpp"
            "access_points/ethernet_access_point.cpp"
            "access_points/wifi_access_point.cpp"
            "access_points/lora_module_access_point.cpp"
            "access_points/modem_access_point.cpp")

list(APPEND aether_srcs
            "modems/modem_factory.cpp"
            "modems/bg95_at_modem.cpp"
            "modems/sim7070_at_modem.cpp"
            "modems/thingy91x_at_modem.cpp")

list(APPEND aether_srcs
            "lora_modules/dx_smart_lr02_lm.cpp"
            "lora_modules/ebyte_e22_lm.cpp"
            "lora_modules/lora_module_factory.cpp")

list(APPEND aether_srcs
            "gateway_api/gateway_api.cpp")

list(APPEND aether_srcs
            "wifi/wifi_driver_factory.cpp"
            "wifi/esp_wifi_driver.cpp"
            )

list(APPEND aether_srcs
            "serial_ports/at_support/at_buffer.cpp"
            "serial_ports/at_support/at_dispatcher.cpp"
            "serial_ports/at_support/at_listener.cpp"
            "serial_ports/at_support/at_support.cpp"
            "serial_ports/serial_port_factory.cpp"
            "serial_ports/esp32_serial_port.cpp"
            "serial_ports/win_serial_port.cpp"
            "serial_ports/unix_serial_port.cpp"
            )

list(APPEND aether_srcs
            "transport/system_sockets/sockets/get_sock_addr.cpp"
            "transport/system_sockets/sockets/lwip_cb_tcp_socket.cpp"
            "transport/system_sockets/sockets/lwip_cb_udp_socket.cpp"
            "transport/system_sockets/sockets/lwip_get_addr.cpp"
            "transport/system_sockets/sockets/lwip_socket.cpp"
            "transport/system_sockets/sockets/lwip_tcp_socket.cpp"
            "transport/system_sockets/sockets/lwip_udp_socket.cpp"
            "transport/system_sockets/sockets/unix_socket.cpp"
            "transport/system_sockets/sockets/unix_tcp_socket.cpp"
            "transport/system_sockets/sockets/unix_udp_socket.cpp"
            "transport/system_sockets/sockets/win_socket.cpp"
            "transport/system_sockets/sockets/win_tcp_socket.cpp"
            "transport/system_sockets/sockets/win_udp_socket.cpp"
            "transport/modems/modem_transport.cpp"
            "transport/data_packet_collector.cpp"
            "transport/system_sockets/tcp/tcp.cpp"
            "transport/system_sockets/udp/udp.cpp"
            "transport/modems/modem_transport.cpp"
            "transport/gateway/gateway_transport.cpp"
)

list(APPEND aether_srcs
            "stream_api/sized_packet_gate.cpp"
)

list(APPEND aether_srcs
            "write_action/buffer_write.cpp"
)

list(APPEND aether_srcs
            "api_protocol/details/protocol_context.cpp"
            "api_protocol/details/api_packer.cpp"
            "api_protocol/details/api_parser.cpp"
            "api_protocol/details/packet_reader.cpp"
            )

list(APPEND aether_srcs
            "crypto/crypto_nonce.cpp"
            "crypto/signed_key.cpp"
            "crypto/key_gen.cpp"
            "crypto/sync_crypto_provider.cpp"
            "crypto/async_crypto_provider.cpp"
            "crypto/sodium/sodium_async_crypto_provider.cpp"
            "crypto/sodium/sodium_sync_crypto_provider.cpp"
            )
if(NOT AE_SODIUM_ONLY)
  list(APPEND aether_srcs
              "crypto/hydrogen/hydro_async_crypto_provider.cpp"
              "crypto/hydrogen/hydro_sync_crypto_provider.cpp")
endif()

list(APPEND aether_srcs
            "work_cloud_api/work_server_api/login_api.cpp"
            "work_cloud_api/work_server_api/authorized_api.cpp"
            "work_cloud_api/client_api/client_api_unsafe.cpp"
            "work_cloud_api/client_api/client_api_safe.cpp")

list(APPEND aether_srcs
            "cloud_connections/cloud_server_connection.cpp"
            "cloud_connections/cloud_server_connections.cpp"
            "cloud_connections/ping_cloud_servers.cpp"
            "cloud_connections/cloud_subscription.cpp"
            "cloud_connections/cloud_request.cpp")

list(APPEND aether_srcs
            "server_connections/client_server_connection.cpp"
            "prepared_packet/prepared_send_message.cpp"
            "prepared_packet/packet_encoder.cpp"
            "server_connections/channel_select_action.cpp"
            "server_connections/server_connection.cpp")

list(APPEND aether_srcs
            "connection_manager/peer_presence_query.cpp"
            "connection_manager/work_parent_check.cpp"
            "connection_manager/get_cloud_aether.cpp"
            "connection_manager/client_cloud_manager.cpp"
            "connection_manager/server_connection_manager.cpp")

list(APPEND aether_srcs
            "client_messages/p2p_message_stream.cpp"
            "client_messages/p2p_message_stream_manager.cpp"
            "client_messages/p2p_safe_message_stream.cpp"
            "client_messages/p2p_port_handle.cpp")

list(APPEND aether_srcs
            "domain_storage/domain_storage_factory.cpp"
            "domain_storage/registrar_domain_storage.cpp"
            "domain_storage/static_domain_storage.cpp"
            "domain_storage/spifs_domain_storage.cpp"
            "domain_storage/sync_domain_storage.cpp")

list(APPEND aether_srcs
            "channels/channel_statistics.cpp"
            "channels/channel.cpp"
            "channels/ethernet_transport_factory.cpp"
            "channels/ethernet_channel.cpp"
            "channels/wifi_channel.cpp"
            "channels/lora_module_channel.cpp"
            "channels/modem_channel.cpp")

if(AE_ENABLE_STREAM_HIERARCHY)
  list(APPEND aether_srcs "streams/stream_hierarchy.cpp")
endif()
target_sources(${TARGET_NAME} PRIVATE ${aether_srcs})

target_sources(${TARGET_NAME} PRIVATE
   transport/emulated/emulated_datagram_socket.cpp
   client_messages/p2p_stream_write_budget.cpp
   safe_stream/safe_stream.cpp)

if(AE_SUPPORT_ADAPTIVE_DATAGRAM)
  target_sources(${TARGET_NAME} PRIVATE
    adaptive_datagram/adaptive_datagram_stream.cpp
    adaptive_datagram/rate_controller.cpp
    adaptive_datagram/repeat_datagram_stream.cpp
    adaptive_datagram/versioned_unordered_stream.cpp
    client_messages/p2p_adaptive_datagram_stream.cpp)
endif()

if((WIN32 OR UNIX) AND NOT ANDROID AND NOT ESP_PLATFORM AND NOT EMSCRIPTEN)
  target_sources(${TARGET_NAME} PRIVATE telemetry_keeper.cpp)
endif()
