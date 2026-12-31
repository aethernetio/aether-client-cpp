# Copyright 2026 Aethernet Inc.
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

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(AE_PROJECT_VERSION "0.1.0")

find_program(GIT_COMMAND git)
if ( GIT_COMMAND )
  # get current git version
  execute_process(
        COMMAND ${GIT_COMMAND} -C ${CMAKE_CURRENT_SOURCE_DIR} rev-parse --verify HEAD
        OUTPUT_VARIABLE GIT_VERSION
    )
  if ( NOT GIT_VERSION )
    message(WARNING "Not a git repo")
  else()
    string(STRIP ${GIT_VERSION} GIT_VERSION)
    message(STATUS "Get aether git version ${GIT_VERSION}")
    # also show current commit message
    execute_process(
          COMMAND ${GIT_COMMAND} -C ${CMAKE_CURRENT_SOURCE_DIR} show -s --format=%h:%D:%s
          OUTPUT_VARIABLE GIT_DESCRIBE
      )
    message(STATUS "Aether head on\n\t${GIT_DESCRIBE}")
  endif()
endif()

project(aether VERSION ${AE_PROJECT_VERSION} LANGUAGES CXX C)

set(TARGET_NAME "${PROJECT_NAME}")

# Android shared-library consumers require PIC for static archives.
if(ANDROID)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if("${CMAKE_CURRENT_BINARY_DIR}" STREQUAL "${CMAKE_BINARY_DIR}")
  set(AE_ROOT_PORJECT On)
else()
  set(AE_ROOT_PORJECT Off)
endif()

option(AE_SODIUM_ONLY "Require the Sodium profile and omit libhydrogen" OFF)
option(AE_SUPPORT_RAW_BALANCER "Enable shared Raw send balancing by default" OFF)
option(AE_SUPPORT_ADAPTIVE_DATAGRAM "Build adaptive datagram streams" ON)
option(AE_DISTILLATION "Build aether in distillation mode" On)
option(AE_FILTRATION "Build aether in filtration mode" Off)
option(AE_INSTALL "Install aether" ${AE_ROOT_PORJECT})
option(AE_BUILD_TOOLS "Build tools" ${AE_ROOT_PORJECT})
option(AE_BUILD_EXAMPLES "Build examples" ${AE_ROOT_PORJECT})
option(AE_BUILD_TESTS "Build tests" ${AE_ROOT_PORJECT})
option(AE_BUILD_TELE_DISABLED_TESTS "Build the disabled-telemetry application regression" OFF)
option(AE_BUILD_ANDROID_SMOKE "Build Android NDK smoke shared library and runner" Off)
option(AE_ADDRESS_SANITIZE "Enable address sanitizer" Off)
option(AE_NATIVE_WEBSOCKET "Build native ws/wss transport (browser uses its built-in API)" OFF)
option(AE_ENABLE_STREAM_HIERARCHY "Build the application stream hierarchy" ON)
option(AE_BUILD_WEBSOCKET_PROBE "Build the real-server WebSocket transport probe" OFF)

set(UTM_ID "0" CACHE STRING "User Tracking Measurement ID, must be a uint32 value")
set(USER_CONFIG "" CACHE PATH "Path to user provided configuration header file")
set(FS_INIT "" CACHE PATH "Path to user provided saved state header file")
set(AE_REG_CLOUD_ADDR "" CACHE STRING "Address of the registration cloud")

message(STATUS "Aether build options:
   AE_ROOT_PORJECT=${AE_ROOT_PORJECT}
   AE_SODIUM_ONLY=${AE_SODIUM_ONLY}
   AE_SUPPORT_RAW_BALANCER (default) = ${AE_SUPPORT_RAW_BALANCER}
   AE_ENABLE_STREAM_HIERARCHY=${AE_ENABLE_STREAM_HIERARCHY}
   AE_SUPPORT_ADAPTIVE_DATAGRAM=${AE_SUPPORT_ADAPTIVE_DATAGRAM}
   AE_DISTILLATION=${AE_DISTILLATION}
   AE_FILTRATION=${AE_FILTRATION}
   AE_INSTALL=${AE_INSTALL}
   AE_BUILD_TOOLS=${AE_BUILD_TOOLS}
   AE_BUILD_EXAMPLES=${AE_BUILD_EXAMPLES}
   AE_BUILD_TESTS=${AE_BUILD_TESTS}
   AE_BUILD_ANDROID_SMOKE=${AE_BUILD_ANDROID_SMOKE}
   AE_ADDRESS_SANITIZE=${AE_ADDRESS_SANITIZE}
   UTM_ID=${UTM_ID}
   USER_CONFIG=${USER_CONFIG}
   FS_INIT=${FS_INIT}
   AE_REG_CLOUD_ADDR=${AE_REG_CLOUD_ADDR}
")

# Must be before add_library/CPM so the SDK and dependencies share sanitizer flags.
if(AE_ADDRESS_SANITIZE)
  if(MSVC)
    add_compile_options(/fsanitize=address)
    add_link_options(/INFERASANLIBS)
    if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_CONFIGURATION_TYPES)
      add_compile_options($<$<CONFIG:Release>:/Zi>)
      add_link_options($<$<CONFIG:Release>:/DEBUG>)
    endif()
  else()
    add_compile_options(-fsanitize=address)
    add_link_options(-fsanitize=address)
  endif()
endif()

include(cmake/CPM.cmake)

option(AE_BUILD_LZ4_BLOCK_CODEC "Expose the reusable LZ4 block codec target" OFF)

include(CheckCXXSourceCompiles)
function(ae_require_sodium_profile)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}")
  if(USER_CONFIG)
    set(CMAKE_REQUIRED_DEFINITIONS "-DUSER_CONFIG=\"${USER_CONFIG}\"")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${USER_CONFIG}")
  endif()
  unset(AE_CONFIG_USES_SODIUM CACHE)
  check_cxx_source_compiles([=[
    #include "aether/config.h"
    static_assert(AE_CRYPTO_ASYNC == AE_SODIUM_BOX_SEAL &&
                  AE_CRYPTO_SYNC == AE_CHACHA20_POLY1305 &&
                  AE_SIGNATURE == AE_ED25519 && AE_KDF == AE_SODIUM_KDF &&
                  AE_CRYPTO_HASH == AE_BLAKE2B, "Expected the Sodium profile");
    int main() {}
  ]=] AE_CONFIG_USES_SODIUM)
  if(NOT AE_CONFIG_USES_SODIUM)
    message(FATAL_ERROR "AE_SODIUM_ONLY requires the Sodium profile in USER_CONFIG or the SDK defaults")
  endif()
endfunction()

if(AE_SODIUM_ONLY)
  ae_require_sodium_profile()
endif()

# Keep the message codec selectable entirely through USER_CONFIG. Do not
# fetch or link LZ4 for SDK builds that only send uncompressed messages.
function(ae_check_message_lz4)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}")
  if(USER_CONFIG)
    set(CMAKE_REQUIRED_DEFINITIONS "-DUSER_CONFIG=\"${USER_CONFIG}\"")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${USER_CONFIG}")
  endif()
  unset(AE_CONFIG_USES_LZ4_MESSAGES CACHE)
  check_cxx_source_compiles([=[
    #include "aether/config.h"
    #if AE_MESSAGE_COMPRESSION != AE_MESSAGE_CODEC_LZ4
    #error LZ4 is not selected for peer messages
    #endif
    int main() {}
  ]=] AE_CONFIG_USES_LZ4_MESSAGES)
  set(AE_CONFIG_USES_LZ4_MESSAGES "${AE_CONFIG_USES_LZ4_MESSAGES}" PARENT_SCOPE)
endfunction()

ae_check_message_lz4()
if(AE_BUILD_LZ4_BLOCK_CODEC OR AE_CONFIG_USES_LZ4_MESSAGES)
  add_subdirectory(aether/compression)
endif()
find_package(Git REQUIRED)

# For using CPM.cmake projects with external package managers, such as conan or vcpkg,
# setting the variable CPM_USE_LOCAL_PACKAGES will make CPM.cmake try to add a package through
# find_package first, and add it from source if it doesn't succeed.
# It is possible to override the consumer's dependency with the version by supplying
# the CMake option CPM_<dependency name>_SOURCE set to the absolute path of the local library.
# All dependencies must be EXCLUDE_FROM_ALL FALSE to make them install together with the aether.
# To avoid extra downloads it is recommend to set the CPM_SOURCE_CACHE environmental variable
# Git applies patches consistently without depending on an unrelated patch.exe on PATH.
#
if (NOT CPM_SOURCE_CACHE)
  set(CPM_SOURCE_CACHE "${CMAKE_CURRENT_BINARY_DIR}/cpm.cache")
endif()

CPMAddPackage(
  NAME libbcrypt
  GIT_REPOSITORY "https://github.com/rg3/libbcrypt.git"
  GIT_TAG "8aa32ad94ebe06b76853b0767c910c9fbf7ccef4"
  GIT_CONFIG "core.autocrlf=false"
  PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn
                "${CMAKE_CURRENT_LIST_DIR}/third_party/libbcrypt.patch"
  OPTIONS "ENABLE_INSTALL ${AE_INSTALL}"
  EXCLUDE_FROM_ALL FALSE
)
if(NOT AE_SODIUM_ONLY)
  # TODO: libhydrogen newer than bbca575 is not compatible with used in aether server
  CPMAddPackage(
    NAME libhydrogen
    GIT_REPOSITORY "https://github.com/jedisct1/libhydrogen.git"
    GIT_TAG "bbca575b62510bfdc6dd927a4bfa7df4a51cb846"
    GIT_CONFIG "core.autocrlf=false"
    PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn
                  "${CMAKE_CURRENT_LIST_DIR}/third_party/libhydrogen.patch"
    OPTIONS "ENABLE_INSTALL ${AE_INSTALL}"
    EXCLUDE_FROM_ALL FALSE
  )
endif()
CPMAddPackage(
  NAME libsodium
  GIT_REPOSITORY "https://github.com/jedisct1/libsodium.git"
  GIT_TAG "fe84810bbd4c01c65e1503e97c5adf3e375555f0"
  GIT_CONFIG "core.autocrlf=false"
  PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn
                "${CMAKE_CURRENT_LIST_DIR}/third_party/libsodium.patch"
                "${CMAKE_CURRENT_LIST_DIR}/third_party/libsodium_cmake.patch"
  OPTIONS "ENABLE_INSTALL ${AE_INSTALL}"
  EXCLUDE_FROM_ALL FALSE
)
CPMAddPackage(
  NAME gcem
  GIT_REPOSITORY "https://github.com/aethernetio/gcem.git"
  GIT_TAG "f182c6f3d6e0742eb9eef4fff506a3928d4c5107"
  EXCLUDE_FROM_ALL FALSE
)
# Predeclare the test framework before dependencies request its moving branch.
if(AE_BUILD_TESTS)
  CPMAddPackage(
    NAME Unity
    GIT_REPOSITORY "https://github.com/ThrowTheSwitch/Unity.git"
    GIT_TAG "54f864cf6027a50f4cc5424616e9e01e1bb729da"
    EXCLUDE_FROM_ALL FALSE
  )
  # Dependencies use double assertions; build Unity and its users consistently.
  target_compile_definitions(unity PUBLIC UNITY_INCLUDE_DOUBLE)
endif()

CPMAddPackage(
  NAME ae-numeric
  GIT_REPOSITORY "https://github.com/aethernetio/aethernet-numeric.git"
  GIT_TAG "d5969e7a50f1fbbf0a195bb8b256ad0c9c15115c"
  OPTIONS "AE_NUMERIC_INSTALL ${AE_INSTALL}" "AE_BUILD_TESTS OFF"
  EXCLUDE_FROM_ALL FALSE
)
CPMAddPackage(
  NAME aether-miscpp
  GIT_REPOSITORY "https://github.com/aethernetio/aether-miscpp.git"
  GIT_TAG "6839624442621a5b060ae610e91f480278ebaf6e"
  OPTIONS "AE_INSTALL ${AE_INSTALL}" "AE_BUILD_TESTS ${AE_BUILD_TESTS}"
  EXCLUDE_FROM_ALL FALSE
)
# Use the matching telemetry checkout for coordinated wire-format development.
set(AE_TELE_SOURCE_DIR "" CACHE PATH "Local aether-tele checkout (optional)")
if(AE_TELE_SOURCE_DIR)
  get_filename_component(AE_TELE_SOURCE_DIR "${AE_TELE_SOURCE_DIR}" ABSOLUTE
    BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  set(CPM_aether-tele_SOURCE "${AE_TELE_SOURCE_DIR}")
endif()
CPMAddPackage(
  NAME aether-tele
  GIT_REPOSITORY "https://github.com/aethernetio/aether-tele.git"
  GIT_TAG "d7b05610e03750e017b8d227d468dd4950449af1"
  OPTIONS "AE_TELE_INSTALL ${AE_INSTALL}"
          "AE_TELE_BUILD_TESTS ${AE_BUILD_TESTS}"
  EXCLUDE_FROM_ALL FALSE
)
# The persistent backend accepts independently decodable thread blocks. Mixing
# it with the old flat writer would reject continuation drains at runtime.
file(STRINGS "${aether-tele_SOURCE_DIR}/src/aether-tele/raw/wire.h"
  _ae_thread_block_api REGEX "inline bool WriteBlockPrefix")
if(NOT _ae_thread_block_api)
  message(FATAL_ERROR "This client requires thread-block aether-tele. Set AE_TELE_SOURCE_DIR to the matching checkout.")
endif()
# Keep third-party header diagnostics separate from the SDK's strict warnings.
foreach(_ae_external_target IN ITEMS gcem ae-numeric aether-tele)
  get_target_property(_ae_external_includes ${_ae_external_target}
    INTERFACE_INCLUDE_DIRECTORIES)
  set_property(TARGET ${_ae_external_target} APPEND PROPERTY
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_ae_external_includes}")
endforeach()
set(AE_OBJECTS_RAW_TELE ON CACHE BOOL "Route object system telemetry to its independent raw space")
set(AE_OBJECTS_SOURCE_DIR "" CACHE PATH "Local aether-objects checkout (optional)")
if(AE_OBJECTS_SOURCE_DIR)
  get_filename_component(AE_OBJECTS_SOURCE_DIR "${AE_OBJECTS_SOURCE_DIR}" ABSOLUTE
    BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  set(CPM_aether-objects_SOURCE "${AE_OBJECTS_SOURCE_DIR}")
endif()
CPMAddPackage(
  NAME aether-objects
  GIT_REPOSITORY "https://github.com/aethernetio/aether-objects.git"
  GIT_TAG "2e2ac62eca981a1be748318060598852c78fc0c2"
  OPTIONS "AE_INSTALL ${AE_INSTALL}"
          "AE_BUILD_TESTS ${AE_BUILD_TESTS}"
  EXCLUDE_FROM_ALL FALSE
)
# Object logs include the telemetry environment headers while compiling Objects,
# before the Aether target's public version definitions can reach them.
target_compile_definitions(aether-objects PRIVATE "AE_PROJECT_VERSION=\"${AE_PROJECT_VERSION}\"")
CPMAddPackage(
  NAME etl
  GIT_REPOSITORY "https://github.com/ETLCPP/etl.git"
  GIT_TAG "20.44.2"
  GIT_CONFIG "core.autocrlf=false"
  PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn
                "${CMAKE_CURRENT_LIST_DIR}/third_party/etl.patch"
  OPTIONS "GIT_DIR_LOOKUP_POLICY ALLOW_LOOKING_ABOVE_CMAKE_SOURCE_DIR" "ENABLE_INSTALL ${AE_INSTALL}"
  EXCLUDE_FROM_ALL FALSE
)
CPMAddPackage(
  NAME stdexec
  GIT_REPOSITORY "https://github.com/aethernetio/stdexec.git"
  GIT_TAG "4e0624d53ceec916c7c16a3ef456588b61c4ab77"
  OPTIONS "STDEXEC_BUILD_EXAMPLES OFF" "STDEXEC_INSTALL ${AE_INSTALL}"
  EXCLUDE_FROM_ALL FALSE
)

add_library(${TARGET_NAME} STATIC )
if(AE_CONFIG_USES_LZ4_MESSAGES)
  target_link_libraries(${TARGET_NAME} PRIVATE aether_lz4_block)
endif()
target_compile_definitions(${TARGET_NAME} PUBLIC
  AE_RAW_BALANCER_DEFAULT=$<BOOL:${AE_SUPPORT_RAW_BALANCER}>
  AE_ENABLE_STREAM_HIERARCHY=$<BOOL:${AE_ENABLE_STREAM_HIERARCHY}>
  AE_SUPPORT_ADAPTIVE_DATAGRAM=$<BOOL:${AE_SUPPORT_ADAPTIVE_DATAGRAM}>)
# collect sources
add_subdirectory(aether)

if(WIN32)
  # Windows SDK headers include <bcrypt.h> for CNG. Only proof_of_work.cpp
  # needs the identically named password hashing header.
  get_target_property(bcrypt_includes bcrypt INTERFACE_INCLUDE_DIRECTORIES)
  list(FILTER bcrypt_includes EXCLUDE REGEX "^\\$<BUILD_INTERFACE:")
  set_property(TARGET bcrypt PROPERTY INTERFACE_INCLUDE_DIRECTORIES
               "${bcrypt_includes}")
  set_property(SOURCE aether/registration/proof_of_work.cpp APPEND PROPERTY
               INCLUDE_DIRECTORIES "${libbcrypt_SOURCE_DIR}")
endif()
if(WIN32)
  target_link_libraries(aether PRIVATE iphlpapi ws2_32)
elseif(ANDROID)
  target_link_libraries(aether PRIVATE log)
endif()

if(EMSCRIPTEN)
  target_link_options(aether PUBLIC -lwebsocket.js)
elseif(AE_NATIVE_WEBSOCKET AND APPLE)
  # Network.framework supplies WebSocket, DNS and system TLS trust on Apple.
  set_source_files_properties(aether/transport/websocket/apple_websocket_backend.cpp
    PROPERTIES COMPILE_OPTIONS "-fblocks")
  find_library(AE_NETWORK_FRAMEWORK Network REQUIRED)
  target_link_libraries(aether PRIVATE "${AE_NETWORK_FRAMEWORK}")
  target_compile_definitions(aether PUBLIC AE_NATIVE_WEBSOCKET=1)
  target_compile_definitions(aether PRIVATE AE_APPLE_WEBSOCKET=1)
elseif(AE_NATIVE_WEBSOCKET)
  # Pin TLS and RFC 6455 implementations. Certificate and hostname validation
  # stay enabled. Native transport remains an explicit build feature.
  CPMAddPackage(
    NAME mbedtls
    GIT_REPOSITORY "https://github.com/Mbed-TLS/mbedtls.git"
    GIT_TAG "0bebf8b8c7f07abe3571ded48a11aa907a1ffb20"
    OPTIONS "ENABLE_TESTING OFF" "ENABLE_PROGRAMS OFF"
            "MBEDTLS_FATAL_WARNINGS OFF" "DISABLE_PACKAGE_CONFIG_AND_INSTALL OFF"
    EXCLUDE_FROM_ALL FALSE)
  if(WIN32)
    # The SDK also has a PASSWORD hashing target named bcrypt. mbedTLS means
    # Windows CNG here, which must never resolve to that unrelated CMake target.
    if(MSVC)
      set(_ae_cng_library "bcrypt.lib")
    else()
      set(_ae_cng_library "-lbcrypt")
    endif()
    foreach(_ae_tls_target IN ITEMS mbedcrypto mbedx509 mbedtls)
      foreach(_ae_link_property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(_ae_links ${_ae_tls_target} ${_ae_link_property})
        if(_ae_links)
          string(REPLACE "bcrypt" "${_ae_cng_library}" _ae_links "${_ae_links}")
          set_property(TARGET ${_ae_tls_target} PROPERTY ${_ae_link_property} "${_ae_links}")
        endif()
      endforeach()
    endforeach()
  endif()
  set(MBEDTLS_FOUND TRUE)
  set(MBEDTLS_INCLUDE_DIRS "${mbedtls_SOURCE_DIR}/include")
  set(MBEDTLS_LIBRARIES mbedtls mbedx509 mbedcrypto)
  CPMAddPackage(
    NAME ixwebsocket
    GIT_REPOSITORY "https://github.com/machinezone/IXWebSocket.git"
    GIT_TAG "f4098c6fda378f3426ba0098fa9de5cc6d9fa81d"
    OPTIONS "USE_TLS ON" "USE_MBED_TLS ON" "USE_ZLIB OFF"
            "BUILD_DEMO OFF" "IXWEBSOCKET_INSTALL ${AE_INSTALL}"
    EXCLUDE_FROM_ALL FALSE)
  target_compile_definitions(ixwebsocket PRIVATE IXWEBSOCKET_USE_MBED_TLS_MIN_VERSION_3)
  target_compile_definitions(aether PUBLIC AE_NATIVE_WEBSOCKET=1)
  target_link_libraries(aether PRIVATE ixwebsocket)
endif()

# https://stackoverflow.com/questions/25676277/cmake-target-include-directories-prints-an-error-when-i-try-to-add-the-source
target_include_directories(${TARGET_NAME} PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(${TARGET_NAME} PUBLIC
                                      aether-tele
                                      bcrypt
                                      sodium
                                      gcem
                                      etl
                                      stdexec
                                      ae-numeric
                                      aether::miscpp
                                      aether::objects)
if(NOT AE_SODIUM_ONLY)
  target_link_libraries(${TARGET_NAME} PUBLIC hydrogen)
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
file(GLOB_RECURSE ae_tele_catalog_inputs CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/aether/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/aether/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/aether/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/aether/*.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cc")
set(ae_tele_catalog_header "${CMAKE_CURRENT_BINARY_DIR}/generated/aether_tele_catalog.h")
set(AE_TELE_FREQUENCY_PROFILE "" CACHE FILEPATH "Frozen telemetry frequency profile for compact SDK tag assignment")
set(ae_tele_catalog_profile_args)
if(AE_TELE_FREQUENCY_PROFILE)
  list(APPEND ae_tele_catalog_profile_args --profile "${AE_TELE_FREQUENCY_PROFILE}")
endif()
add_custom_command(OUTPUT "${ae_tele_catalog_header}"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/aether.tele.sites.json"
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_tele_catalog.py"
    --root "${CMAKE_CURRENT_SOURCE_DIR}" --header "${ae_tele_catalog_header}"
    --map "${CMAKE_CURRENT_BINARY_DIR}/generated/aether.tele.sites.json"
    --tele-tools "${aether-tele_SOURCE_DIR}/tools"
    --numeric-root "${ae-numeric_SOURCE_DIR}"
    ${ae_tele_catalog_profile_args}
  DEPENDS ${ae_tele_catalog_inputs} "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_tele_catalog.py"
    "${aether-tele_SOURCE_DIR}/tools/build_catalog.py"
    "${aether-tele_SOURCE_DIR}/tools/telemetry_artifact.py"
    "${aether-tele_SOURCE_DIR}/tools/thread_blocks_wire.json"
    ${AE_TELE_FREQUENCY_PROFILE}
  VERBATIM)
add_custom_target(aether-tele-catalog
  DEPENDS "${ae_tele_catalog_header}"
          "${CMAKE_CURRENT_BINARY_DIR}/generated/aether.tele.sites.json")
target_sources(${TARGET_NAME} PRIVATE "${ae_tele_catalog_header}")
target_include_directories(${TARGET_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(${TARGET_NAME} PUBLIC "$<$<CONFIG:Debug>:AE_TELE_RAW_DEBUG=1>")

message(STATUS "Aether build for CMAKE_SYSTEM_NAME: ${CMAKE_SYSTEM_NAME}")
if(NOT EMSCRIPTEN AND (WIN32 OR UNIX OR ANDROID) AND NOT ESP_PLATFORM)
  include(CheckCXXSourceCompiles)
  function(ae_check_cares)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}")
    if(USER_CONFIG)
      set(CMAKE_REQUIRED_DEFINITIONS "-DUSER_CONFIG=\"${USER_CONFIG}\"")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${USER_CONFIG}")
    endif()
    unset(AE_CONFIG_USES_CARES CACHE)
    check_cxx_source_compiles([=[
      #include "aether/config.h"
      #if AE_DNS_BACKEND != AE_DNS_CARES
      #error c-ares is not selected
      #endif
      int main() {}
    ]=] AE_CONFIG_USES_CARES)
    set(AE_CONFIG_USES_CARES "${AE_CONFIG_USES_CARES}" PARENT_SCOPE)
  endfunction()
  ae_check_cares()
endif()

if(AE_CONFIG_USES_CARES)
  CPMAddPackage(
    NAME c-ares
    GIT_REPOSITORY "https://github.com/c-ares/c-ares.git"
    GIT_TAG "46266f4ae2d309ce52009d85fc6198b5f0db6225"
    OPTIONS "CARES_BUILD_TOOLS OFF"
            "CARES_STATIC ON"
            "CARES_SHARED OFF"
            "CARES_INSTALL ${AE_INSTALL}"
  )
  target_link_libraries(${TARGET_NAME} PRIVATE c-ares )
endif()

if(ESP_PLATFORM)
  # aether requires some esp idf components to be requested
  # they must exists as cmake targets
  list(APPEND idf_components
    idf::esp_wifi
    idf::esp_netif
    idf::nvs_flash
    idf::spiffs
    idf::esp_driver_uart)

  # test if they exists
  foreach(c ${idf_components})
    if (NOT TARGET ${c})
      # component not found, print required components
      foreach(cc ${idf_components})
        string(REPLACE "idf::" "" cc_name ${cc})
        set(required_components "${required_components} ${cc_name}")
      endforeach()
      message(FATAL_ERROR "Component ${c} not found request it by \n\tidf_component_register(REQUIRES ${required_components})")
      break()
    endif()
  endforeach()

  target_link_libraries(${TARGET_NAME} PUBLIC ${idf_components})
endif()

if (CMAKE_SYSTEM_NAME MATCHES ".*BSD.*" )
  target_link_libraries(${TARGET_NAME} PRIVATE pthread)
endif()
if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
  target_compile_definitions(${TARGET_NAME} PUBLIC
                NOMINMAX # remove legacy max macro
                WIN32_LEAN_AND_MEAN
    )
  target_link_libraries(${TARGET_NAME} PRIVATE ws2_32)
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # Debug instantiations can exceed the signed COFF section-index range.
    # Consumers instantiate the same headers, so they need bigobj as well.
    target_compile_options(${TARGET_NAME} PUBLIC
      "$<$<COMPILE_LANGUAGE:CXX>:-Wa,-mbig-obj>")
  endif()
endif()

if (GIT_VERSION)
  target_compile_definitions(${TARGET_NAME} PUBLIC "AE_GIT_VERSION=\"${GIT_VERSION}\"")
endif()
target_compile_definitions(${TARGET_NAME} PUBLIC "AE_PROJECT_VERSION=\"${AE_PROJECT_VERSION}\"")

target_compile_definitions(${TARGET_NAME} PUBLIC "UTM_ID=${UTM_ID}")

if (NOT "${USER_CONFIG}" STREQUAL "")
  target_compile_definitions(${TARGET_NAME} PUBLIC "USER_CONFIG=\"${USER_CONFIG}\"")
endif()

if (NOT "${FS_INIT}" STREQUAL "")
  target_compile_definitions(${TARGET_NAME} PUBLIC "FS_INIT=\"${FS_INIT}\"")
endif()

if (AE_DISTILLATION)
  target_compile_definitions(${TARGET_NAME} PUBLIC "AE_DISTILLATION=1")
endif()
if (AE_FILTRATION)
  target_compile_definitions(${TARGET_NAME} PUBLIC "AE_FILTRATION=1")
endif()

# for debug purposes only, set registration server ip address
if(NOT "${AE_REG_CLOUD_ADDR}" STREQUAL "")
  target_compile_definitions(${TARGET_NAME} PUBLIC "_AE_REG_CLOUD_IP=\"${AE_REG_CLOUD_ADDR}\"")
endif()

# clang-cl's -Wall enables /Wall diagnostics, including C++98 compatibility.
# Keep the existing warning policy and select the level by command-line frontend.
set(_ae_clang_warning_level -Wall -Werror)
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  set(_ae_clang_warning_level /W4 /WX)
endif()

# setup warnings an Werror
target_compile_options(${TARGET_NAME} PRIVATE
  $<$<CXX_COMPILER_ID:GNU>:
    -Werror
    -Wall
    -Wextra
    -Wimplicit-fallthrough
    -Wno-missing-braces
    -Wno-sign-compare
    -Wno-ignored-attributes
    -Wno-cpp
    # gcc has a bug related to maybe-unitialized related to use std::optional
    -Wno-maybe-uninitialized
     # gcc often reports false positive, especialy on release builds
    -Wno-stringop-overflow
    >
  $<$<CXX_COMPILER_ID:Clang>:
      ${_ae_clang_warning_level}
      -Wextra
      -Wconversion
      -Wimplicit-fallthrough
      -Wno-missing-braces
      -Wno-sign-compare
      -Wno-ignored-attributes
      -Wno-cpp
      >
  $<$<CXX_COMPILER_ID:MSVC>:
      /W4
      /WX
      /w15262 #implisitfallthrough
      /wd4388 #Wno-sign-compare
      /wd4389 #Wno-sign-compare
      /Zc:preprocessor
      >
)

target_compile_options(${TARGET_NAME} PUBLIC
  # Clang's MSVC ABI ignores the standard no_unique_address attribute in headers.
  $<$<AND:$<CXX_COMPILER_ID:Clang>,$<STREQUAL:${CMAKE_CXX_COMPILER_FRONTEND_VARIANT},MSVC>>:
      -Wno-unknown-attributes
      >
  $<$<CXX_COMPILER_ID:MSVC>:
      /wd4100 /wd4101 /wd4127 /wd4244 /wd4324
      /wd4456 /wd4459 /wd4714
      >
)

if(AE_BUILD_TOOLS)
  message(STATUS "Aether builds tools!")
  add_subdirectory(tools/registrator)
endif()

if(AE_BUILD_TESTS)
  enable_testing()
endif()

if(AE_BUILD_EXAMPLES)
  message(STATUS "Aether builds examples!")

  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

  add_subdirectory(examples/common)
  add_subdirectory(examples/cloud)
  add_subdirectory(examples/a_b_message_exchange)
  if(AE_ENABLE_STREAM_HIERARCHY)
    add_subdirectory(examples/peer_lan)
    add_subdirectory(examples/peer_rendezvous)
  endif()
  add_subdirectory(examples/message_server)
  add_subdirectory(examples/capi/oddity)
  add_subdirectory(examples/benches/send_message_delays)
  add_subdirectory(examples/benches/send_messages_bandwidth)
endif()

if(AE_BUILD_TESTS)
  message(STATUS "Aether builds tests!")
  enable_testing()

  target_link_libraries(${TARGET_NAME} PRIVATE inline_tests)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/tests ${CMAKE_BINARY_DIR}/tests)
endif()

if(ANDROID AND AE_BUILD_ANDROID_SMOKE)
  message(STATUS "Aether builds Android NDK smoke targets!")
  # Shared-library consumers require PIC for aether and static dependencies.
  set_property(TARGET ${TARGET_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
  if(TARGET c-ares)
    set_property(TARGET c-ares PROPERTY POSITION_INDEPENDENT_CODE ON)
  endif()
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/tests/android_ndk_smoke
                   ${CMAKE_BINARY_DIR}/android_ndk_smoke)
endif()

if(AE_INSTALL)
  include(CMakePackageConfigHelpers)
  include(GNUInstallDirs)

  # Target installation
  set(_ae_install_targets ${TARGET_NAME})
  if(AE_BUILD_LZ4_BLOCK_CODEC OR AE_CONFIG_USES_LZ4_MESSAGES)
    list(APPEND _ae_install_targets aether_lz4_block)
  endif()
  install(TARGETS ${_ae_install_targets}
          EXPORT ${TARGET_NAME}Targets
          ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
          LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
          PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${TARGET_NAME})

  install(DIRECTORY ${TARGET_NAME} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ FILES_MATCHING PATTERN "*.h")

  # Target's cmake files: targets export
  install(EXPORT ${TARGET_NAME}Targets
          NAMESPACE ${TARGET_NAME}::
          DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${TARGET_NAME})
endif()

if(AE_SUPPORT_ADAPTIVE_DATAGRAM AND (AE_BUILD_TESTS OR AE_BUILD_EXAMPLES) AND NOT CM_PLATFORM)
  add_subdirectory(examples/adaptive_datagram_emulation)
endif()
if(AE_BUILD_WEBSOCKET_PROBE)
  add_subdirectory(examples/websocket_probe)
endif()
if(AE_BUILD_EXAMPLES AND NOT CM_PLATFORM)
  add_subdirectory(examples/adaptive_datagram_live)
endif()

option(AE_BUILD_PRESENCE_API_BENCH "Build native presence API probe" OFF)
if(AE_BUILD_PRESENCE_API_BENCH)
 target_compile_definitions(aether PUBLIC AE_BENCH_TCP_PROXY=1)
 add_subdirectory(examples/benches/presence_api)
endif()

option(AE_BUILD_TELEMETRY_KEEPER "Build the dedicated Aether telemetry keeper client" OFF)
if(AE_BUILD_TELEMETRY_KEEPER AND (WIN32 OR UNIX) AND NOT ANDROID AND NOT ESP_PLATFORM AND NOT EMSCRIPTEN)
  add_subdirectory(tools/telemetry_keeper)
endif()
option(AE_BUILD_METHOD_PARITY_SMOKE "Build the local method parity smoke test" OFF)
option(AE_BUILD_AEP1_READER "Build the native AEP1 profile reader" OFF)
if(AE_BUILD_AEP1_READER)
  if(NOT AE_SODIUM_ONLY OR EMSCRIPTEN)
    message(FATAL_ERROR "The native AEP1 reader requires AE_SODIUM_ONLY")
  endif()
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  find_path(AE_RAPIDJSON_INCLUDE_DIR rapidjson/document.h REQUIRED)
  add_library(aether-aep1 STATIC aether/domain_storage/aep1_profile.cpp)
  target_include_directories(aether-aep1 SYSTEM PUBLIC "${AE_RAPIDJSON_INCLUDE_DIR}")
  target_link_libraries(aether-aep1 PUBLIC aether OpenSSL::Crypto)
  add_executable(aether-inspect-profile tests/method_parity/inspect_profile.cpp)
  target_link_libraries(aether-inspect-profile PRIVATE aether-aep1)
endif()
if(AE_BUILD_METHOD_PARITY_SMOKE)
  enable_testing()
  add_executable(aether-method-parity-smoke tests/method_parity/smoke.cpp)
  target_link_libraries(aether-method-parity-smoke PRIVATE aether)
  if(EMSCRIPTEN)
    set_target_properties(aether-method-parity-smoke PROPERTIES SUFFIX ".html")
    target_link_options(aether-method-parity-smoke PRIVATE -sASYNCIFY -sEXIT_RUNTIME=1)
    target_link_options(aether-method-parity-smoke PRIVATE
      --shell-file "${CMAKE_CURRENT_SOURCE_DIR}/tests/method_parity/shell.html")
  else()
    add_test(NAME aether-method-parity-smoke COMMAND aether-method-parity-smoke)
    add_executable(aether-select-existing-smoke tests/method_parity/select_existing.cpp)
    target_link_libraries(aether-select-existing-smoke PRIVATE aether)
    add_test(NAME aether-select-existing-smoke COMMAND aether-select-existing-smoke)
    add_executable(aether-work-parent-smoke tests/method_parity/work_parent.cpp)
    target_link_libraries(aether-work-parent-smoke PRIVATE aether)
    add_test(NAME aether-work-parent-smoke COMMAND aether-work-parent-smoke)
  endif()
endif()
