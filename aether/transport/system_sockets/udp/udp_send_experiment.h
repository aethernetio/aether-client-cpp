#ifndef AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_SEND_EXPERIMENT_H_
#define AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_SEND_EXPERIMENT_H_

#include <cstddef>
#include <cstdlib>

namespace ae::udp_send_experiment {
inline std::size_t ActiveLimit() noexcept {
#if defined(_WIN32)
  char limit[4]{};
  std::size_t size{};
  if (getenv_s(&size, limit, sizeof(limit), "AE_BENCH_UDP_ACTIVE_SENDS") == 0 &&
      size == 2 && limit[0] == '1') {
    return 1;
  }
  return 8;
#else
  return 1;
#endif
}
}  // namespace ae::udp_send_experiment
#endif
