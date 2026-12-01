// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#if defined(__linux__) && defined(__aarch64__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace FEXCore::JITMemory {
// Where JIT code is written when it does not run where it is written. Pinguin, which runs FEX on iOS, gives FEX's
// executable memory as an executable view and a writable one at a fixed distance (iOS never lets one mapping be both);
// elsewhere the distance is 0. Set once at start-up, before any code is emitted.
inline std::atomic<intptr_t> WriteDelta {0};

template<typename T>
inline T* Writable(T* Address) {
  return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(Address) + WriteDelta.load(std::memory_order_relaxed));
}

inline uintptr_t Writable(uintptr_t Address) {
  return Address + WriteDelta.load(std::memory_order_relaxed);
}

// Asks the host for the distance: Pinguin answers its private system call 0x4d46 with it; Linux refuses it (ENOSYS).
inline void QueryHost() {
#if defined(__linux__) && defined(__aarch64__)
  intptr_t Delta = 0;
  if (::syscall(0x4d46, &Delta) == 0) {
    WriteDelta.store(Delta, std::memory_order_relaxed);
  }
#endif
}
} // namespace FEXCore::JITMemory
