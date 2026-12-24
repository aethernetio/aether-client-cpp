// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_ERRORS_H_
#define AETHER_ERRORS_H_

#include <cstdlib>
#include <stdexcept>

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#  define AE_EXCEPTIONS_ENABLED 1
#else
#  define AE_EXCEPTIONS_ENABLED 0
#endif

namespace ae {
// Keep the exception type and diagnostic in exception-enabled builds.
// A failed precondition cannot return a partially constructed object.
template <typename Exception>
[[noreturn]] void Raise(char const* message) {
#if AE_EXCEPTIONS_ENABLED
  throw Exception(message);
#else
  static_cast<void>(message);
  std::abort();
#endif
}
}  // namespace ae

#endif  // AETHER_ERRORS_H_
