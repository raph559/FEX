// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/Utils/LongJump.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/vector.h>

#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <type_traits>

namespace FEXCore {
class LookupCache;
struct JITSymbolBuffer;
} // namespace FEXCore

namespace FEXCore::Context {
class Context;
}

namespace FEXCore::CPU {
class CPUBackend;
} // namespace FEXCore::CPU

namespace FEXCore::Frontend {
class Decoder;
}

namespace FEXCore::IR {
class OpDispatchBuilder;
class PassManager;
} // namespace FEXCore::IR

namespace FEXCore::SHMStats {
struct ThreadStats;
};

namespace FEXCore::Core {

// Special-purpose replacement for std::unique_ptr to allow InternalThreadState to be standard layout.
// Since a NonMovableUniquePtr is neither copyable nor movable, its only function is to own and release the contained object.
template<typename T>
struct NonMovableUniquePtr {
  NonMovableUniquePtr() noexcept = default;
  NonMovableUniquePtr(const NonMovableUniquePtr&) = delete;
  NonMovableUniquePtr& operator=(const NonMovableUniquePtr& UPtr) = delete;

  NonMovableUniquePtr& operator=(fextl::unique_ptr<T> UPtr) noexcept {
    Ptr = UPtr.release();
    return *this;
  }

  ~NonMovableUniquePtr() {
    fextl::default_delete<T> {}(Ptr);
  }

  T* operator->() const noexcept {
    return Ptr;
  }

  std::add_lvalue_reference_t<T> operator*() const noexcept {
    return *Ptr;
  }

  T* get() const noexcept {
    return Ptr;
  }

  explicit operator bool() const noexcept {
    return Ptr != nullptr;
  }

private:
  T* Ptr = nullptr;
};
static_assert(!std::is_move_constructible_v<NonMovableUniquePtr<int>>);
static_assert(!std::is_move_assignable_v<NonMovableUniquePtr<int>>);

// Store used for unaligned LDAXR*/STLXR* emulation.
struct UnalignedExclusiveStore {
  uint64_t Addr;
  uint64_t Store;
  uint8_t Size;
};

struct alignas(FEXCore::Utils::HOST_GUARD_PAGE_SIZE) InternalThreadState : public FEXCore::Allocator::FEXAllocOperators {
  FEXCore::Core::CpuStateFrame* const CurrentFrame = &BaseFrameState;

  FEXCore::Context::Context* const CTX;

  NonMovableUniquePtr<FEXCore::IR::OpDispatchBuilder> OpDispatcher;

  NonMovableUniquePtr<FEXCore::CPU::CPUBackend> CPUBackend;
  NonMovableUniquePtr<FEXCore::LookupCache> LookupCache;

  NonMovableUniquePtr<FEXCore::Frontend::Decoder> FrontendDecoder;
  NonMovableUniquePtr<FEXCore::IR::PassManager> PassManager;
  NonMovableUniquePtr<JITSymbolBuffer> SymbolBuffer;

  // This pointer is owned by the frontend.
  FEXCore::SHMStats::ThreadStats* ThreadStats {};

  UnalignedExclusiveStore ExclusiveStore;

  ///< Data pointer for exclusive use by the frontend
  void* FrontendPtr;

  static constexpr size_t CALLRET_STACK_SIZE {0x10000};

  // Clear every populated return-stack entry in user space without madvise/page-fault churn.
  // Only the guest address is cleared: a return uses an entry only when it matches, and no return goes to 0. Another
  // thread clears this stack while its owner pushes (an invalidation goes to every thread), and clearing both words
  // let a push land between the two stores, leaving a matching guest address with host address 0: the return then
  // jumped to 0. One store leaves either the owner's whole entry or a guest address of 0.
  static inline void ClearCallRetStack(void* Base) {
    if (!Base) {
      return;
    }
    auto* Entries = reinterpret_cast<uint64_t*>(Base);
    constexpr size_t Count = CALLRET_STACK_SIZE / (2 * sizeof(uint64_t));
    for (size_t i = 0; i < Count; ++i) {
      if (__atomic_load_n(&Entries[i * 2], __ATOMIC_RELAXED) != 0) {
        __atomic_store_n(&Entries[i * 2], 0ULL, __ATOMIC_RELEASE);
      }
    }
  }

  // The low address of the call-ret stack allocation (not including guard pages)
  void* CallRetStackBase {};

  // Set when this thread started a new code buffer: at its next compile it sends every thread out of the older ones.
  bool LeaveOldCodeBuffers {};

  uintptr_t JITGuardPage {};
  uint64_t JITGuardOverflowArgument {};
  FEXCore::UncheckedLongJump::JumpBuf RestartJump;

  // BaseFrameState should always be at the end, directly before the interrupt fault page
  FEXCore::Core::CpuStateFrame BaseFrameState {};

  // Can be reprotected as PROT_NONE to trigger an interrupt at deferred-signal exits and block entrypoints.
  // Must occupy its own host page (16 KiB on Apple Silicon / iOS) so mprotect(PROT_NONE) does not share a page
  // with BaseFrameState or neighbouring heap allocations.
  alignas(FEXCore::Utils::HOST_GUARD_PAGE_SIZE) uint8_t InterruptFaultPage[FEXCore::Utils::HOST_GUARD_PAGE_SIZE];
};
static_assert(std::is_standard_layout_v<FEXCore::Core::InternalThreadState>);
static_assert(offsetof(FEXCore::Core::InternalThreadState, InterruptFaultPage) % FEXCore::Utils::HOST_GUARD_PAGE_SIZE == 0,
              "InterruptFaultPage must be aligned to HOST_GUARD_PAGE_SIZE");
static_assert(sizeof(FEXCore::Core::InternalThreadState) % FEXCore::Utils::HOST_GUARD_PAGE_SIZE == 0,
              "InternalThreadState size must be a multiple of HOST_GUARD_PAGE_SIZE");
// Maximum unsigned-offset 64-bit store range (str xzr, [STATE, #imm]) for fault page.
static_assert(
  (offsetof(FEXCore::Core::InternalThreadState, InterruptFaultPage) - offsetof(FEXCore::Core::InternalThreadState, BaseFrameState)) % 8 == 0,
  "Fault page offset from CPU state must be 8-byte aligned");
static_assert(
  (offsetof(FEXCore::Core::InternalThreadState, InterruptFaultPage) - offsetof(FEXCore::Core::InternalThreadState, BaseFrameState)) <= 32760,
  "Fault page is outside of 64-bit immediate store range from CPU state");

} // namespace FEXCore::Core
