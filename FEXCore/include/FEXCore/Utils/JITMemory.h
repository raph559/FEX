// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#if defined(__linux__) && defined(__aarch64__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

// Pinguin runs FEX on iOS, where the only executable memory is what a debugger authorised, and where one mapping is
// never writable and executable at once. It answers its private system call 0x4d46:
//   0x4d46(0, &Delta)       the modes below, and the distance from code to where it is written
//   0x4d46(1, Size)         code memory from the host (its address, where the code runs), or -errno
//   0x4d46(2, Ptr, Size)    gives it back; -EINVAL when the host did not allocate Ptr
//   0x4d46(3, Function)     an address JIT code can call Function at (when the host runs JIT code itself)
//   0x4d46(5, &LowBase)     4 GiB-aligned host base of the virtual < 4 GiB guest aperture (or ENOSYS)
//   0x4d46(6, Ptr, NewSize) extends a host allocation in place if trailing chunks are free, or -errno
//   0x4d46(7, Address, Name) writes the file and offset of a host address outside FEX's code into Name (256 bytes),
//                           or -ENOENT
// Anything else refuses the call (ENOSYS), and FEX keeps its own allocations with a distance of 0.
namespace FEXCore::JITMemory {
enum : uint32_t {
  HOST_ALLOCATES = 1,   // code buffers come from the host
  HOST_RUNS_NATIVE = 2, // the host runs the JIT's code as it is: calls out to FEX's own code go through HostCallable
};

inline std::atomic<intptr_t> WriteDelta {0};

// What FEX's compiler did, read by the host (0x4d46(4, &Stats)) to report it. The layout is the host's to read:
// 64-bit counters, only ever added to: eight in version 1, ten from version 2, twelve from version 3.
struct CompilerStats {
  std::atomic<uint64_t> Version {3};
  std::atomic<uint64_t> Compiled {};   // blocks compiled
  std::atomic<uint64_t> CompileNs {};  // time spent compiling them
  std::atomic<uint64_t> CodeBytes {};  // host code they took
  std::atomic<uint64_t> Reused {};     // dropped after a write to their page, used again as their bytes were unchanged
  std::atomic<uint64_t> WriteFaults {}; // writes to pages holding compiled code
  std::atomic<uint64_t> Clears {};      // full code buffers thrown away
  std::atomic<uint64_t> Spare {};       // times every thread was sent out of the older code buffers
  std::atomic<uint64_t> Recompiled {};  // blocks compiled at a RIP compiled before in this process
  std::atomic<uint64_t> RecompiledSame {}; // of those, compiled from the same bytes as last time
  std::atomic<uint64_t> PauseSpins {};     // x86 PAUSE spins begun (SpinPause), counted a few at a time per thread
  std::atomic<uint64_t> PauseSpinNs {};    // time in those that ended, from their first PAUSE to their last
};
inline CompilerStats Stats;
inline std::atomic<uint32_t> HostMode {0};
// The span of what the host gave: the distance applies there only. Memory FEX allocates itself, once the host has
// no room left, is written where it runs.
inline std::atomic<uintptr_t> HostLow {UINTPTR_MAX};
inline std::atomic<uintptr_t> HostHigh {0};

inline uintptr_t Writable(uintptr_t Address) {
  if (Address < HostLow.load(std::memory_order_relaxed) || Address >= HostHigh.load(std::memory_order_relaxed)) {
    return Address;
  }
  return Address + WriteDelta.load(std::memory_order_relaxed);
}

template<typename T>
inline T* Writable(T* Address) {
  return reinterpret_cast<T*>(Writable(reinterpret_cast<uintptr_t>(Address)));
}

// The distance for a code buffer starting at Base: 0 for one FEX allocated itself.
inline intptr_t WriteDeltaFor(const void* Base) {
  auto Address = reinterpret_cast<uintptr_t>(Base);
  return static_cast<intptr_t>(Writable(Address) - Address);
}

inline bool HostAllocates() {
  return HostMode.load(std::memory_order_relaxed) & HOST_ALLOCATES;
}

inline bool RunsNative() {
  return HostMode.load(std::memory_order_relaxed) & HOST_RUNS_NATIVE;
}

#if defined(__linux__) && defined(__aarch64__)
inline long HostCall(long Op, long A = 0, long B = 0) {
  return ::syscall(0x4d46, Op, A, B);
}
#else
inline long HostCall(long, long = 0, long = 0) {
  return -1;
}
#endif

// Once, before any code buffer exists.
inline void QueryHost() {
  intptr_t Delta = 0;
  long Mode = HostCall(0, reinterpret_cast<long>(&Delta));
  if (Mode >= 0) {
    WriteDelta.store(Delta, std::memory_order_relaxed);
    HostMode.store(static_cast<uint32_t>(Mode), std::memory_order_relaxed);
    HostCall(4, reinterpret_cast<long>(&Stats));
  }
}

// Code memory from the host, or nullptr: the caller then allocates its own.
inline void* Allocate(size_t Size) {
  if (!(HostMode.load(std::memory_order_relaxed) & HOST_ALLOCATES)) {
    return nullptr;
  }
  long Ptr = HostCall(1, static_cast<long>(Size));
  if (Ptr < 0 && Ptr > -4096) {
    return nullptr;
  }
  uintptr_t Low = static_cast<uintptr_t>(Ptr), High = Low + Size;
  for (uintptr_t Seen = HostLow.load(); Low < Seen && !HostLow.compare_exchange_weak(Seen, Low);) {}
  for (uintptr_t Seen = HostHigh.load(); High > Seen && !HostHigh.compare_exchange_weak(Seen, High);) {}
  return reinterpret_cast<void*>(Ptr);
}

// Extends a host code buffer in place to NewSize without moving or discarding compiled blocks.
inline bool Grow(void* Ptr, size_t NewSize) {
  if (!(HostMode.load(std::memory_order_relaxed) & HOST_ALLOCATES)) {
    return false;
  }
  if (HostCall(6, reinterpret_cast<long>(Ptr), static_cast<long>(NewSize)) != 0) {
    return false;
  }
  uintptr_t High = reinterpret_cast<uintptr_t>(Ptr) + NewSize;
  for (uintptr_t Seen = HostHigh.load(); High > Seen && !HostHigh.compare_exchange_weak(Seen, High);) {}
  return true;
}

// True when the host took it back (it had allocated it).
inline bool Free(void* Ptr, size_t Size) {
  if (!(HostMode.load(std::memory_order_relaxed) & HOST_ALLOCATES)) {
    return false;
  }
  return HostCall(2, reinterpret_cast<long>(Ptr), static_cast<long>(Size)) == 0;
}

// Where JIT code calls one of FEX's functions.
inline uint64_t HostCallable(uint64_t Function) {
  if (!RunsNative() || !Function) {
    return Function;
  }
  long Thunk = HostCall(3, static_cast<long>(Function));
  return Thunk < 0 && Thunk > -4096 ? Function : static_cast<uint64_t>(Thunk);
}

// Virtual < 4 GiB aperture for hosts (iOS) that forbid user mappings below 4 GiB.
// Lazily activated on non-PIE / 32-bit ELFs or first MAP_32BIT / low MAP_FIXED.
inline std::atomic<uint64_t> LowMemBase {0};
inline std::atomic<int> LowMemState {0}; // 0 = unknown, 1 = active, -1 = unavailable

inline uint64_t LowBase() {
  return LowMemBase.load(std::memory_order_acquire);
}

inline uint64_t EnsureLowMem() {
  int State = LowMemState.load(std::memory_order_acquire);
  if (State == 1) {
    return LowMemBase.load(std::memory_order_relaxed);
  }
  if (State == -1) {
    return 0;
  }
  uint64_t Base = 0;
  if (HostCall(5, reinterpret_cast<long>(&Base)) == 0 && Base != 0) {
    LowMemBase.store(Base, std::memory_order_relaxed);
    LowMemState.store(1, std::memory_order_release);
    return Base;
  }
  LowMemState.store(-1, std::memory_order_release);
  return 0;
}

inline uint64_t LowToHost(uint64_t Addr) {
  if (Addr != 0 && (Addr >> 32) == 0) {
    uint64_t Base = LowBase();
    if (Base) {
      return Addr + Base;
    }
  }
  return Addr;
}

template<typename T>
inline T* LowToHostPtr(T* Ptr) {
  return reinterpret_cast<T*>(LowToHost(reinterpret_cast<uint64_t>(Ptr)));
}

template<typename T = void>
inline T* LowToHostPtr(uint64_t Addr) {
  return reinterpret_cast<T*>(LowToHost(Addr));
}
} // namespace FEXCore::JITMemory
