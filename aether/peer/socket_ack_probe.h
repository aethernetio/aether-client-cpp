#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace ae::socket_ack_probe {
inline std::uint64_t Tick() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline bool Selected(unsigned port) { return port == 46422 || port == 46424; }
inline std::uint64_t Key(void const* data, std::size_t size) {
  auto* bytes = static_cast<unsigned char const*>(data);
  std::uint64_t hash = 14695981039346656037ULL;
  for (std::size_t i = 0; i < size; ++i)
    hash = (hash ^ bytes[i]) * 1099511628211ULL;
  return hash;
}
inline thread_local std::uint64_t rx_key{};
inline void Trace(char kind, std::uint64_t key, std::uint64_t at,
                  std::uint64_t edge, std::size_t bytes, unsigned port) {
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, "AetherSocketAck", "SockAck %c %016llx %llu %llu %zu %u",
    kind, (unsigned long long)key, (unsigned long long)at, (unsigned long long)edge, bytes, port);
#else
  std::fprintf(stderr, "SockAck %c %016llx %llu %llu %zu %u\n",
    kind, (unsigned long long)key, (unsigned long long)at, (unsigned long long)edge, bytes, port);
#endif
}
}
