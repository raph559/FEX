// SPDX-License-Identifier: MIT
/*
$info$
category: glue ~ Logic that binds various parts together
meta: glue|driver ~ Emulation mainloop related glue logic
tags: glue|driver
desc: Glues Frontend, OpDispatcher and IR Opts & Compilation, LookupCache, Dispatcher and provides the Execution loop entrypoint
$end_info$
*/

#include <FEXCore/Utils/JITMemory.h>
#include <time.h>
#include <cstdint>
#ifdef ZYDIS_DISASSEMBLER
#include <Zydis/Zydis.h>
#endif
#include "Interface/Core/ArchHelpers/Arm64Emitter.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/CPUID.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/Core/JIT/JITClass.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/X86Tables/X86Tables.h"
#include <Interface/GDBJIT/GDBJIT.h>
#include "Interface/IR/IR.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include "Interface/IR/Passes.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/RegisterAllocationData.h"
#include "Utils/Allocator.h"
#include "Utils/Allocator/HostAllocator.h"
#include <FEXCore/Utils/SpinWaitLock.h>
#include "Utils/variable_length_integer.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/Thunks.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/HLE/SourcecodeResolver.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/Event.h>
#include <FEXCore/Utils/File.h>
#include <FEXCore/Utils/LogManager.h>
#include "FEXCore/Utils/SignalScopeGuards.h"
#include <FEXCore/Utils/Threads.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/Utils/SHMStats.h>
#include <FEXCore/fextl/fmt.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/set.h>
#include <FEXCore/fextl/sstream.h>
#include <FEXCore/fextl/vector.h>
#include <FEXHeaderUtils/Syscalls.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <signal.h>
#include <stdio.h>
#include <string_view>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <xxhash.h>

namespace FEXCore::Context {
ContextImpl::ContextImpl(const FEXCore::HostFeatures& Features)
  : HostFeatures {Features}
  , CPUID {this}
  , CodeCache {*this} {
  // Before any code buffer exists: where this host wants JIT code written (FEXCore/Utils/JITMemory.h).
  JITMemory::QueryHost();
  if (!Config.Is64BitMode()) {
    // When operating in 32-bit mode, the virtual memory we care about is only the lower 32-bits.
    Config.VirtualMemSize = 1ULL << 32;
  }

  if (Config.BlockJITNaming() || Config.GlobalJITNaming() || Config.LibraryJITNaming()) {
    // Only initialize symbols file if enabled. Ensures we don't pollute /tmp with empty files.
    Symbols.InitFile();
  }

  uint64_t FrequencyCounter = FEXCore::GetCycleCounterFrequency();
  if (FrequencyCounter && FrequencyCounter < FEXCore::Context::TSC_SCALE_MAXIMUM && Config.SmallTSCScale()) {
    // Scale TSC until it is at the minimum required.
    while (FrequencyCounter < FEXCore::Context::TSC_SCALE_MAXIMUM) {
      FrequencyCounter <<= 1;
      ++Config.TSCScale;
    }
  }

  // Track atomic TSO emulation configuration.
  UpdateAtomicTSOEmulationConfig();
}

struct GetFrameBlockInfoResult {
  const CPU::CPUBackend::JITCodeHeader* InlineHeader;
  const CPU::CPUBackend::JITCodeTail* InlineTail;
};
static GetFrameBlockInfoResult GetFrameBlockInfo(FEXCore::Core::CpuStateFrame* Frame) {
  const uint64_t BlockBegin = Frame->State.InlineJITBlockHeader;
  auto InlineHeader = reinterpret_cast<const CPU::CPUBackend::JITCodeHeader*>(BlockBegin);

  if (InlineHeader) {
    auto InlineTail = reinterpret_cast<const CPU::CPUBackend::JITCodeTail*>(Frame->State.InlineJITBlockHeader + InlineHeader->OffsetToBlockTail);
    return {InlineHeader, InlineTail};
  }

  return {InlineHeader, nullptr};
}

bool ContextImpl::IsAddressInCurrentBlock(FEXCore::Core::InternalThreadState* Thread, uint64_t Address, uint64_t Size) {
  auto [_, InlineTail] = GetFrameBlockInfo(Thread->CurrentFrame);
  return InlineTail && (Address + Size > InlineTail->RIP && Address < InlineTail->RIP + InlineTail->GuestSize);
}

bool ContextImpl::IsCurrentBlockSingleInst(FEXCore::Core::InternalThreadState* Thread) {
  auto [_, InlineTail] = GetFrameBlockInfo(Thread->CurrentFrame);
  return InlineTail && InlineTail->SingleInst;
}

bool ContextImpl::IsCurrentBlockSpeculativeNoLow4G(FEXCore::Core::InternalThreadState* Thread) {
  if (!Config.Is64BitMode) {
    return false;
  }
  auto [_, InlineTail] = GetFrameBlockInfo(Thread->CurrentFrame);
  return InlineTail && InlineTail->SpeculativeNoLow4G;
}

uint64_t ContextImpl::GetGuestBlockEntry(FEXCore::Core::InternalThreadState* Thread) {
  auto [_, InlineTail] = GetFrameBlockInfo(Thread->CurrentFrame);
  return InlineTail ? InlineTail->RIP : 0;
}

bool ContextImpl::NeedsLow4G(uint64_t RIP) const {
  if (AllLow4G.load(std::memory_order_relaxed)) {
    return true;
  }
  const uint64_t Key = (RIP & FEXCore::Utils::FEX_PAGE_MASK) | 1ULL;
  const size_t Start = static_cast<size_t>(((Key >> 12) * 0x9e3779b97f4a7c15ULL) >> 52) & (LOW4G_SET_SIZE - 1);
  for (size_t i = 0; i < 32; ++i) {
    const uint64_t Val = Low4GPages[(Start + i) & (LOW4G_SET_SIZE - 1)].load(std::memory_order_acquire);
    if (Val == Key) {
      return true;
    }
    if (Val == 0) {
      return false;
    }
  }
  return true;
}

bool ContextImpl::MarkLow4GPage(uint64_t RIP) {
  if (AllLow4G.load(std::memory_order_relaxed)) {
    return false;
  }
  const uint64_t Key = (RIP & FEXCore::Utils::FEX_PAGE_MASK) | 1ULL;
  const size_t Start = static_cast<size_t>(((Key >> 12) * 0x9e3779b97f4a7c15ULL) >> 52) & (LOW4G_SET_SIZE - 1);
  for (size_t i = 0; i < 32; ++i) {
    auto& Slot = Low4GPages[(Start + i) & (LOW4G_SET_SIZE - 1)];
    uint64_t Expected = 0;
    if (Slot.compare_exchange_strong(Expected, Key, std::memory_order_release, std::memory_order_acquire)) {
      return true;
    }
    if (Expected == Key) {
      return false;
    }
  }
  return !AllLow4G.exchange(true, std::memory_order_release);
}

uint64_t ContextImpl::RestoreRIPFromHostPC(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC) {
  const auto Frame = Thread->CurrentFrame;
  const uint64_t BlockBegin = Frame->State.InlineJITBlockHeader;
  auto [InlineHeader, InlineTail] = GetFrameBlockInfo(Thread->CurrentFrame);

  if (InlineHeader) {
    // Check if the host PC is currently within a code block.
    // If it is then RIP can be reconstructed from the beginning of the code block.
    // This is currently as close as FEX can get RIP reconstructions.
    if (HostPC >= reinterpret_cast<uint64_t>(BlockBegin) && HostPC < reinterpret_cast<uint64_t>(BlockBegin + InlineTail->Size)) {

      auto RIPEntry =
        reinterpret_cast<const uint8_t*>(Frame->State.InlineJITBlockHeader + InlineHeader->OffsetToBlockTail + InlineTail->OffsetToRIPEntries);

      // Reconstruct RIP from JIT entries for this block.
      uint64_t StartingHostPC = BlockBegin;
      uint64_t StartingGuestRIP = InlineTail->RIP;

      for (uint32_t i = 0; i < InlineTail->NumberOfRIPEntries; ++i) {
        auto Offset = FEXCore::Utils::vl64pair::Decode(RIPEntry);
        RIPEntry += Offset.Size;
        if (HostPC >= (StartingHostPC + Offset.IntegerARMPC)) {
          // We are beyond this entry, keep going forward.
          StartingHostPC += Offset.IntegerARMPC;
          StartingGuestRIP += Offset.IntegerX86RIP;
        } else {
          // Passed where the Host PC is at. Break now.
          break;
        }
      }
      return StartingGuestRIP;
    }
  }

  // Fallback to what is stored in the RIP currently.
  return Frame->State.rip;
}

uint32_t ContextImpl::ReconstructCompactedEFLAGS(FEXCore::Core::InternalThreadState* Thread, bool WasInJIT, const uint64_t* HostGPRs,
                                                 uint64_t PSTATE) {
  const auto Frame = Thread->CurrentFrame;
  uint32_t EFLAGS {};

  // Currently these flags just map 1:1 inside of the resulting value.
  for (size_t i = 0; i < FEXCore::Core::CPUState::NUM_EFLAG_BITS; ++i) {
    switch (i) {
    case X86State::RFLAG_CF_RAW_LOC:
    case X86State::RFLAG_PF_RAW_LOC:
    case X86State::RFLAG_AF_RAW_LOC:
    case X86State::RFLAG_TF_RAW_LOC:
    case X86State::RFLAG_ZF_RAW_LOC:
    case X86State::RFLAG_SF_RAW_LOC:
    case X86State::RFLAG_OF_RAW_LOC:
    case X86State::RFLAG_DF_RAW_LOC:
      // Intentionally do nothing.
      // These contain multiple bits which can corrupt other members when compacted.
      break;
    default: EFLAGS |= uint32_t {Frame->State.flags[i]} << i; break;
    }
  }

  uint32_t Packed_NZCV {};
  if (WasInJIT) {
    // If we were in the JIT then NZCV is in the CPU's PSTATE object.
    // Packed in to the same bit locations as RFLAG_NZCV_LOC.
    Packed_NZCV = PSTATE;

    // If we were in the JIT then PF and AF are in registers.
    // Move them to the CPUState frame now.
    Frame->State.pf_raw = HostGPRs[CPU::REG_PF.Idx()];
    Frame->State.af_raw = HostGPRs[CPU::REG_AF.Idx()];
  } else {
    // If we were not in the JIT then the NZCV state is stored in the CPUState RFLAG_NZCV_LOC.
    // SF/ZF/CF/OF are packed in a 32-bit value in RFLAG_NZCV_LOC.
    memcpy(&Packed_NZCV, &Frame->State.flags[X86State::RFLAG_NZCV_LOC], sizeof(Packed_NZCV));
  }

  uint32_t OF = (Packed_NZCV >> IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_OF_RAW_LOC)) & 1;
  uint32_t CF = (Packed_NZCV >> IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_CF_RAW_LOC)) & 1;
  uint32_t ZF = (Packed_NZCV >> IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_ZF_RAW_LOC)) & 1;
  uint32_t SF = (Packed_NZCV >> IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_SF_RAW_LOC)) & 1;

  // CF is inverted in our representation, undo the invert here.
  CF ^= 1;

  // Pack in to EFLAGS
  EFLAGS |= OF << X86State::RFLAG_OF_RAW_LOC;
  EFLAGS |= CF << X86State::RFLAG_CF_RAW_LOC;
  EFLAGS |= ZF << X86State::RFLAG_ZF_RAW_LOC;
  EFLAGS |= SF << X86State::RFLAG_SF_RAW_LOC;

  // PF calculation is deferred, calculate it now.
  // Popcount the 8-bit flag and then extract the lower bit.
  uint32_t PFByte = Frame->State.pf_raw & 0xff;
  uint32_t PF = std::popcount(PFByte ^ 1) & 1;
  EFLAGS |= PF << X86State::RFLAG_PF_RAW_LOC;

  // AF calculation is deferred, calculate it now.
  // XOR with PF byte and extract bit 4.
  uint32_t AF = ((Frame->State.af_raw ^ PFByte) & (1 << 4)) ? 1 : 0;
  EFLAGS |= AF << X86State::RFLAG_AF_RAW_LOC;

  uint8_t TFByte = Frame->State.flags[X86State::RFLAG_TF_RAW_LOC];
  EFLAGS |= (TFByte & 1) << X86State::RFLAG_TF_RAW_LOC;

  // DF is pretransformed, undo the transform from 1/-1 back to 0/1
  uint8_t DFByte = Frame->State.flags[X86State::RFLAG_DF_RAW_LOC];
  if (DFByte & 0x80) {
    EFLAGS |= 1 << X86State::RFLAG_DF_RAW_LOC;
  }

  return EFLAGS;
}

void ContextImpl::ReconstructXMMRegisters(const FEXCore::Core::InternalThreadState* Thread, __uint128_t* XMM_Low, __uint128_t* YMM_High) {
  const size_t MaximumRegisters = Config.Is64BitMode ? FEXCore::Core::CPUState::NUM_XMMS : 8;

  if (YMM_High != nullptr && HostFeatures.SupportsAVX) {
    const bool SupportsConvergedRegisters = HostFeatures.SupportsSVE256;

    if (SupportsConvergedRegisters) {
      ///< Output wants to de-interleave
      for (size_t i = 0; i < MaximumRegisters; ++i) {
        memcpy(&XMM_Low[i], &Thread->CurrentFrame->State.xmm.avx.data[i][0], sizeof(__uint128_t));
        memcpy(&YMM_High[i], &Thread->CurrentFrame->State.xmm.avx.data[i][2], sizeof(__uint128_t));
      }
    } else {
      ///< Matches what FEX wants with non-converged registers
      for (size_t i = 0; i < MaximumRegisters; ++i) {
        memcpy(&XMM_Low[i], &Thread->CurrentFrame->State.xmm.sse.data[i][0], sizeof(__uint128_t));
        memcpy(&YMM_High[i], &Thread->CurrentFrame->State.avx_high[i][0], sizeof(__uint128_t));
      }
    }
  } else {
    // Only support SSE, no AVX here, even if requested.
    memcpy(XMM_Low, Thread->CurrentFrame->State.xmm.sse.data, MaximumRegisters * sizeof(__uint128_t));
  }
}

void ContextImpl::SetXMMRegistersFromState(FEXCore::Core::InternalThreadState* Thread, const __uint128_t* XMM_Low, const __uint128_t* YMM_High) {
  const size_t MaximumRegisters = Config.Is64BitMode ? FEXCore::Core::CPUState::NUM_XMMS : 8;
  if (YMM_High != nullptr && HostFeatures.SupportsAVX) {
    const bool SupportsConvergedRegisters = HostFeatures.SupportsSVE256;

    if (SupportsConvergedRegisters) {
      ///< Output wants to de-interleave
      for (size_t i = 0; i < MaximumRegisters; ++i) {
        memcpy(&Thread->CurrentFrame->State.xmm.avx.data[i][0], &XMM_Low[i], sizeof(__uint128_t));
        memcpy(&Thread->CurrentFrame->State.xmm.avx.data[i][2], &YMM_High[i], sizeof(__uint128_t));
      }
    } else {
      ///< Matches what FEX wants with non-converged registers
      for (size_t i = 0; i < MaximumRegisters; ++i) {
        memcpy(&Thread->CurrentFrame->State.xmm.sse.data[i][0], &XMM_Low[i], sizeof(__uint128_t));
        memcpy(&Thread->CurrentFrame->State.avx_high[i][0], &YMM_High[i], sizeof(__uint128_t));
      }
    }
  } else {
    // Only support SSE, no AVX here, even if requested.
    memcpy(Thread->CurrentFrame->State.xmm.sse.data, XMM_Low, MaximumRegisters * sizeof(__uint128_t));
  }
}

void ContextImpl::SetFlagsFromCompactedEFLAGS(FEXCore::Core::InternalThreadState* Thread, uint32_t EFLAGS) {
  const auto Frame = Thread->CurrentFrame;
  for (size_t i = 0; i < FEXCore::Core::CPUState::NUM_EFLAG_BITS; ++i) {
    switch (i) {
    case X86State::RFLAG_OF_RAW_LOC:
    case X86State::RFLAG_CF_RAW_LOC:
    case X86State::RFLAG_ZF_RAW_LOC:
    case X86State::RFLAG_SF_RAW_LOC:
      // Intentionally do nothing.
      break;
    case X86State::RFLAG_AF_RAW_LOC:
      // AF stored in bit 4 in our internal representation. It is also
      // XORed with byte 4 of the PF byte, but we write that as zero here so
      // we don't need any special handling for that.
      Frame->State.af_raw = (EFLAGS & (1U << i)) ? (1 << 4) : 0;
      break;
    case X86State::RFLAG_PF_RAW_LOC:
      // PF is inverted in our internal representation.
      Frame->State.pf_raw = (EFLAGS & (1U << i)) ? 0 : 1;
      break;
    case X86State::RFLAG_DF_RAW_LOC:
      // DF is encoded as 1/-1
      Frame->State.flags[i] = (EFLAGS & (1U << i)) ? 0xff : 1;
      break;
    default: Frame->State.flags[i] = (EFLAGS & (1U << i)) ? 1 : 0; break;
    }
  }

  // Calculate packed NZCV. Note CF is inverted.
  uint32_t Packed_NZCV {};
  Packed_NZCV |= (EFLAGS & (1U << X86State::RFLAG_OF_RAW_LOC)) ? 1U << IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_OF_RAW_LOC) : 0;
  Packed_NZCV |= (EFLAGS & (1U << X86State::RFLAG_CF_RAW_LOC)) ? 0 : 1U << IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_CF_RAW_LOC);
  Packed_NZCV |= (EFLAGS & (1U << X86State::RFLAG_ZF_RAW_LOC)) ? 1U << IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_ZF_RAW_LOC) : 0;
  Packed_NZCV |= (EFLAGS & (1U << X86State::RFLAG_SF_RAW_LOC)) ? 1U << IR::OpDispatchBuilder::IndexNZCV(X86State::RFLAG_SF_RAW_LOC) : 0;
  memcpy(&Frame->State.flags[X86State::RFLAG_NZCV_LOC], &Packed_NZCV, sizeof(Packed_NZCV));

  // Reserved, Read-As-1, Write-as-1
  Frame->State.flags[X86State::RFLAG_RESERVED_LOC] = 1;
  // Interrupt Flag. Can't be written by CPL-3 userland.
  Frame->State.flags[X86State::RFLAG_IF_LOC] = 1;
}

bool ContextImpl::InitCore() {
  // Initialize the CPU core signal handlers & DispatcherConfig
  Dispatcher = FEXCore::CPU::Dispatcher::Create(this);

  // Set up the SignalDelegator config since core is initialized.
  SignalDelegation->SetConfig(Dispatcher->MakeSignalDelegatorConfig());

#if defined(_WIN32) && !defined(ARCHITECTURE_arm64ec)
  // WOW64 always needs the interrupt fault check to be enabled.
  Config.NeedsPendingInterruptFaultCheck = true;
#endif

  if (Config.GdbServer) {
    // If gdbserver is enabled then this needs to be enabled.
    Config.NeedsPendingInterruptFaultCheck = true;
  }

  if constexpr (BLOCK_DEBUGGING) {
    // If the developer wants to do any single-stepping points or watch points.
    // Add them here.
    //
    // eg:
    // BlockDebuggerTracker.AllTargetSingleStep();
    // BlockDebuggerTracker.AddSingleStepTarget(0x14000'0000ULL);
    // BlockDebuggerTracker.AddWriteWatchPoint(0x420BA5ED);
  }

  return true;
}

void ContextImpl::HandleCallback(FEXCore::Core::InternalThreadState* Thread, uint64_t RIP) {
  static_cast<ContextImpl*>(Thread->CTX)->Dispatcher->ExecuteJITCallback(Thread->CurrentFrame, RIP);
}

void ContextImpl::ExecuteThread(FEXCore::Core::InternalThreadState* Thread) {
  // Update the thread pointer for Thunk return to the latest.
  Thread->CurrentFrame->Pointers.ThunkCallbackRet = SignalDelegation->GetThunkCallbackRET();

  Dispatcher->ExecuteDispatch(Thread->CurrentFrame);

  // If it is the parent thread that died then just leave
  // TODO: This doesn't make sense when the parent thread doesn't outlive its children
}

void ContextImpl::InitializeCompiler(FEXCore::Core::InternalThreadState* Thread) {
  Thread->OpDispatcher = fextl::make_unique<FEXCore::IR::OpDispatchBuilder>(this, Thread);
  Thread->OpDispatcher->SetMultiblock(Config.Multiblock);
  Thread->LookupCache = fextl::make_unique<FEXCore::LookupCache>(this);
  Thread->FrontendDecoder = fextl::make_unique<FEXCore::Frontend::Decoder>(Thread);
  Thread->PassManager = fextl::make_unique<FEXCore::IR::PassManager>();

  Thread->CurrentFrame->State.L1Pointer = Thread->LookupCache->GetL1Pointer();
  Thread->CurrentFrame->State.L1Mask = Thread->LookupCache->GetScaledL1PointerMask();

  Thread->CurrentFrame->Pointers.L2Pointer = Thread->LookupCache->GetPagePointer();

  Dispatcher->InitThreadPointers(Thread);

  Thread->PassManager->AddDefaultPasses(this);
  Thread->PassManager->AddDefaultValidationPasses();

  Thread->PassManager->RegisterSyscallHandler(SyscallHandler);

  // Create CPU backend
  Thread->PassManager->InsertRegisterAllocationPass(this);
  Thread->CPUBackend = FEXCore::CPU::CreateArm64JITCore(this, Thread);

  Thread->PassManager->Finalize();
}

FEXCore::Core::InternalThreadState*
ContextImpl::CreateThread(uint64_t InitialRIP, uint64_t StackPointer, const FEXCore::Core::CPUState* NewThreadState) {
  FEXCore::Core::InternalThreadState* Thread = new FEXCore::Core::InternalThreadState {
    .CTX = this,
  };
  FEXCore::Allocator::VirtualName("FEXMem_ThreadState", Thread, sizeof(*Thread));

  Thread->CurrentFrame->State.gregs[X86State::REG_RSP] = StackPointer;
  Thread->CurrentFrame->State.rip = InitialRIP;

  // Copy over the new thread state to the new object
  if (NewThreadState) {
    memcpy(&Thread->CurrentFrame->State, NewThreadState, sizeof(FEXCore::Core::CPUState));
  }

  // Set up the thread manager state
  Thread->CurrentFrame->Thread = Thread;

  InitializeCompiler(Thread);

  Thread->CurrentFrame->State.DeferredSignalRefCount.Store(0);

  if (Config.BlockJITNaming() || Config.GlobalJITNaming() || Config.LibraryJITNaming()) {
    // Allocate a JIT symbol buffer only if enabled.
    Thread->SymbolBuffer = JITSymbols::AllocateBuffer();
  }

  return Thread;
}

void ContextImpl::DestroyThread(FEXCore::Core::InternalThreadState* Thread) {
  FEXCore::Allocator::VirtualProtect(&Thread->InterruptFaultPage, sizeof(Thread->InterruptFaultPage),
                                     Allocator::ProtectOptions::Read | Allocator::ProtectOptions::Write);
  delete Thread;
}

#ifndef _WIN32
void ContextImpl::UnlockAfterFork(FEXCore::Core::InternalThreadState* LiveThread, bool Child) {
  Allocator::UnlockAfterFork(LiveThread, Child);

  Profiler::PostForkAction(Child);
  if (Child) {
    if (CodeMapWriter) {
      CodeMapWriter->ResetAfterFork();
    }

    ForceTSOMutex.StealAndDropActiveLocks();
    CodeInvalidationMutex.StealAndDropActiveLocks();
    ForkCompileMutex.StealAndDropActiveLocks();
    if (Config.StrictInProcessSplitLocks) {
      StrictSplitLockMutex = 0;
    }
  } else {
    ForceTSOMutex.unlock();
    CodeInvalidationMutex.unlock();
    ForkCompileMutex.unlock();
    if (Config.StrictInProcessSplitLocks) {
      FEXCore::Utils::SpinWaitLock::unlock(&StrictSplitLockMutex);
    }
  }
}

void ContextImpl::LockBeforeFork(FEXCore::Core::InternalThreadState* Thread) {
  ForkCompileMutex.lock();
  CodeInvalidationMutex.lock();
  ForceTSOMutex.lock();
  Allocator::LockBeforeFork(Thread);
  if (Config.StrictInProcessSplitLocks) {
    FEXCore::Utils::SpinWaitLock::lock(&StrictSplitLockMutex);
  }
}
#endif

void ContextImpl::OnCodeBufferAllocated(const fextl::shared_ptr<CPU::CodeBuffer>& Buffer) {
  if (Config.GlobalJITNaming()) {
    Symbols.RegisterJITSpace(Buffer->Ptr, Buffer->AllocatedSize.load(std::memory_order_relaxed));
  }

  {
    std::scoped_lock lk {CodeBufferListLock};
    CodeBufferList.emplace_back(Buffer);
  }
}

void ContextImpl::ClearCodeCache(FEXCore::Core::InternalThreadState* Thread, bool NewCodeBuffer) {
  FEXCORE_PROFILE_INSTANT("ClearCodeCache");

  if (NewCodeBuffer) {
    // Allocate new CodeBuffer + L3 LookupCache and clear L1+L2 caches
    Thread->CPUBackend->ClearCache();
    // The host's code memory is limited: the old buffer is given back only once no thread holds it, and threads that
    // run code they compiled earlier would hold it for good. Done at the next compile, outside this one's lock.
    if (JITMemory::HostAllocates()) {
      Thread->LeaveOldCodeBuffers = true;
    }
  } else {
    // Clear L1+L2 cache of this thread, and clear L3 cache across any threads using it
    auto lk = Thread->LookupCache->AcquireWriteLock();
    Thread->LookupCache->ClearCache(lk);
  }
  FEXCore::Core::InternalThreadState::ClearCallRetStack(Thread->CallRetStackBase);
}

static void IRDumper(FEXCore::Core::InternalThreadState* Thread, IR::IREmitter* IREmitter, uint64_t GuestRIP) {
  FEXCore::File::File FD = FEXCore::File::File::GetStdERR();
  fextl::stringstream out;
  auto NewIR = IREmitter->ViewIR();
  FEXCore::IR::Dump(&out, &NewIR);
  fextl::fmt::print(FD, "IR-ShouldDump-{} 0x{:x}:\n{}\n@@@@@\n", NewIR.PostRA() ? "post" : "pre", GuestRIP, out.str());
};

bool ContextImpl::CheckIfBlockIsCacheable(FEXCore::Core::InternalThreadState& Thread, uint64_t GuestRIP, uint64_t MaxInst) {
  return Thread.FrontendDecoder->CheckIfCacheable(Thread, reinterpret_cast<const uint8_t*>(GuestRIP), GuestRIP, MaxInst);
}

namespace {
// ---- The file rule for X87ReducedPrecisionLibraries ----
// A 32-bit shared library computes x87 in double when no instruction of its executable sections loads or stores an
// 80-bit value (fld and fstp m80, fbld, fbstp) or saves or restores the FPU's environment or state (fldenv, fnstenv,
// frstor, fnsave, fxsave, fxrstor, xsave and the rest): its values then only ever come from or go to floats, doubles
// and integers, or stay on the stack. Its instructions are decoded one after the other, as a disassembler does, up to
// the first such instruction. And only where x87 is a real share of the code (X87MinPercent): the rule is for x87 audio
// mixers and the like (FMOD Ex: 11.7%), not for the system libraries a program loads beside them (glib 0.1%).
constexpr uint64_t X87MinPercent = 5;

// Whether a one-byte opcode has a ModRM byte, and its immediate's size (z: 2 or 4 bytes by the operand size).
bool X87ScanModRM1(uint8_t Op) {
  if (Op < 0x40) {
    return (Op & 7) < 4;
  }
  return Op == 0x62 || Op == 0x63 || Op == 0x69 || Op == 0x6B || (Op >= 0x80 && Op <= 0x8F) || Op == 0xC0 || Op == 0xC1 ||
         (Op >= 0xC4 && Op <= 0xC7) || (Op >= 0xD0 && Op <= 0xD3) || (Op >= 0xD8 && Op <= 0xDF) || Op == 0xF6 || Op == 0xF7 ||
         Op == 0xFE || Op == 0xFF;
}

int X87ScanImm1(uint8_t Op, int Z, bool Addr16) {
  if (Op < 0x40) {
    return (Op & 7) == 4 ? 1 : (Op & 7) == 5 ? Z : 0;
  }
  switch (Op) {
  case 0x68:
  case 0x69:
  case 0x81:
  case 0xA9:
  case 0xC7:
  case 0xE8:
  case 0xE9: return Z;
  case 0x6A:
  case 0x6B:
  case 0x80:
  case 0x82:
  case 0x83:
  case 0xA8:
  case 0xC0:
  case 0xC1:
  case 0xC6:
  case 0xCD:
  case 0xD4:
  case 0xD5:
  case 0xEB: return 1;
  case 0x9A:
  case 0xEA: return Z + 2;
  case 0xA0:
  case 0xA1:
  case 0xA2:
  case 0xA3: return Addr16 ? 2 : 4;
  case 0xC2:
  case 0xCA: return 2;
  case 0xC8: return 3;
  default: break;
  }
  if ((Op >= 0x70 && Op <= 0x7F) || (Op >= 0xB0 && Op <= 0xB7) || (Op >= 0xE0 && Op <= 0xE7)) {
    return 1;
  }
  return Op >= 0xB8 && Op <= 0xBF ? Z : 0;
}

bool X87ScanModRM0F(uint8_t Op) {
  return !((Op >= 0x05 && Op <= 0x09) || Op == 0x0B || Op == 0x0E || (Op >= 0x30 && Op <= 0x37) || Op == 0x77 ||
           (Op >= 0x80 && Op <= 0x8F) || (Op >= 0xA0 && Op <= 0xA2) || (Op >= 0xA8 && Op <= 0xAA) || (Op >= 0xC8 && Op <= 0xCF));
}

int X87ScanImm0F(uint8_t Op, int Z) {
  if (Op >= 0x80 && Op <= 0x8F) {
    return Z;
  }
  return (Op >= 0x70 && Op <= 0x73) || Op == 0xA4 || Op == 0xAC || Op == 0xBA || Op == 0xC2 || (Op >= 0xC4 && Op <= 0xC6) ? 1 : 0;
}

// The length of the i386 instruction at P (N bytes left), 0 when it cannot be decoded; Kept says whether it keeps its
// file at 80 bits.
size_t X87ScanInstruction(const uint8_t* P, size_t N, bool* Kept, bool* X87) {
  size_t i = 0;
  bool OpSize16 = false, Addr16 = false;
  *Kept = false;
  *X87 = false;
  for (; i < N && i < 14; i++) {
    const uint8_t b = P[i];
    if (b == 0x66) {
      OpSize16 = true;
    } else if (b == 0x67) {
      Addr16 = true;
    } else if (!(b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65)) {
      break;
    }
  }
  if (i >= N) {
    return 0;
  }
  const int Z = OpSize16 ? 2 : 4;
  int Map = 0, Imm = 0;
  bool HasModRM = false;
  uint8_t Op = P[i++];
  if (Op == 0x0F) {
    if (i >= N) {
      return 0;
    }
    Op = P[i++];
    if (Op == 0x38 || Op == 0x3A) {
      Map = Op == 0x38 ? 2 : 3;
      if (i >= N) {
        return 0;
      }
      Op = P[i++];
      HasModRM = true;
      Imm = Map == 3;
    } else {
      Map = 1;
      HasModRM = X87ScanModRM0F(Op);
      Imm = X87ScanImm0F(Op, Z);
    }
  } else if ((Op == 0xC4 || Op == 0xC5) && i < N && (P[i] & 0xC0) == 0xC0) {
    // VEX: map 0F for C5, the one it names for C4, then an opcode, a ModRM but for vzeroupper, an imm8 for map 0F3A and
    // the opcodes that have one in map 0F.
    int VexMap = 1;
    if (Op == 0xC4) {
      if (i + 1 >= N) {
        return 0;
      }
      VexMap = P[i] & 0x1F;
      i += 2;
    } else {
      i += 1;
    }
    if (i >= N) {
      return 0;
    }
    Op = P[i++];
    Map = VexMap == 2 ? 2 : VexMap == 3 ? 3 : 1;
    HasModRM = !(Map == 1 && Op == 0x77);
    Imm = Map == 3 ? 1 : (Map == 1 && !(Op >= 0x80 && Op <= 0x8F)) ? X87ScanImm0F(Op, Z) : 0;
  } else {
    HasModRM = X87ScanModRM1(Op);
    Imm = X87ScanImm1(Op, Z, Addr16);
  }
  if (HasModRM) {
    if (i >= N) {
      return 0;
    }
    const uint8_t M = P[i++];
    const int Mod = M >> 6, Reg = (M >> 3) & 7, Rm = M & 7;
    if (Addr16) {
      i += (Mod == 0 && Rm == 6) ? 2 : Mod == 1 ? 1 : Mod == 2 ? 2 : 0;
    } else {
      if (Mod != 3 && Rm == 4) {
        if (i >= N) {
          return 0;
        }
        const uint8_t Sib = P[i++];
        if (Mod == 0 && (Sib & 7) == 5) {
          i += 4;
        }
      }
      i += (Mod == 0 && Rm == 5) ? 4 : Mod == 1 ? 1 : Mod == 2 ? 4 : 0;
    }
    if (Map == 0 && (Op == 0xF6 || Op == 0xF7) && Reg <= 1) {
      Imm = Op == 0xF6 ? 1 : Z;
    }
    if (Map == 1 && Op == 0x0F) {
      Imm = 1; // 3DNow!: an opcode byte after the operands
    }
    if (Mod != 3) {
      *Kept = (Map == 0 && Op == 0xDB && (Reg == 5 || Reg == 7)) || (Map == 0 && Op == 0xDF && (Reg == 4 || Reg == 6)) ||
              (Map == 0 && (Op == 0xD9 || Op == 0xDD) && (Reg == 4 || Reg == 6)) ||
              (Map == 1 && Op == 0xAE && (Reg <= 1 || Reg == 4 || Reg == 5 || Reg == 6)) || (Map == 1 && Op == 0xC7 && Reg >= 3 && Reg <= 5);
    }
  }
  i += Imm;
  *X87 = Map == 0 && Op >= 0xD8 && Op <= 0xDF;
  return i <= N ? i : 0;
}

// The instruction Ahead places after the one at Index of Blocks[BlockIndex], in that block or in the ones that follow
// on from it in memory, or null. Code entered past its PAUSE (`jmp 2f; 1: pause; 2: mov ...; jne 1b`, Tomb Raider's
// GL ring) decodes as a block holding the PAUSE alone, which ends where the jmp's target starts the next one.
FEXCore::X86Tables::DecodedOp InstructionAfter(const fextl::vector<FEXCore::Frontend::Decoder::DecodedBlocks>& Blocks,
                                               size_t BlockIndex, size_t Index, size_t Ahead) {
  size_t i = Index + Ahead;
  while (i >= Blocks[BlockIndex].NumInstructions) {
    const auto& Block = Blocks[BlockIndex];
    if (BlockIndex + 1 >= Blocks.size() || Blocks[BlockIndex + 1].Entry != Block.Entry + Block.Size) {
      return nullptr;
    }
    i -= Block.NumInstructions;
    ++BlockIndex;
  }
  return &Blocks[BlockIndex].DecodedInstructions[i];
}

// The instruction after the PAUSE at Index of Blocks[BlockIndex] whose memory a spin loop reads, for SpinPause: the
// next one if it accesses memory, or the one after a mov into a register its address does not use, from a register or
// an immediate (Feral's GL ring waits with `pause; mov %edx,%eax; xchg %al,(%esi)`). Otherwise none, and the PAUSE stays
// a yield.
FEXCore::X86Tables::DecodedOp PauseWatchedAccess(const fextl::vector<FEXCore::Frontend::Decoder::DecodedBlocks>& Blocks,
                                                 size_t BlockIndex, size_t Index) {
  using namespace FEXCore::X86Tables;
  const DecodedOp Next = InstructionAfter(Blocks, BlockIndex, Index, 1);
  if (!Next) {
    return nullptr;
  }
  if (FEXCore::IR::OpDispatchBuilder::WatchedOperand(Next)) {
    return Next;
  }
  const uint16_t Op = Next->OP;
  const bool Mov = (Op == 0x88 || Op == 0x89 || Op == 0x8A || Op == 0x8B || (Op >= 0xB0 && Op <= 0xBF)) && Next->Dest.IsGPR() &&
                   (Next->Src[0].IsGPR() || Next->Src[0].IsLiteral());
  const DecodedOp After = Mov ? InstructionAfter(Blocks, BlockIndex, Index, 2) : nullptr;
  if (!After) {
    return nullptr;
  }
  const DecodedOperand* Memory = FEXCore::IR::OpDispatchBuilder::WatchedOperand(After);
  if (!Memory) {
    return nullptr;
  }
  const uint8_t Written = Next->Dest.Data.GPR.GPR;
  const bool Uses = Memory->IsGPRDirect()                                         ? Memory->Data.GPR.GPR == Written :
                    Memory->IsGPRIndirect() || Memory->IsGPRIndirectRelocation() ? Memory->Data.GPRIndirect.GPR == Written :
                    Memory->IsSIB() || Memory->IsSIBRelocation() ? Memory->Data.SIB.Base == Written || Memory->Data.SIB.Index == Written :
                                                                   false;
  return Uses ? nullptr : After;
}

template<typename T>
bool X87ScanRead(int FD, uint64_t Offset, T* Out) {
  return pread(FD, Out, sizeof(T), Offset) == static_cast<ssize_t>(sizeof(T));
}

// The rule for one file, logged: true to compute in double.
bool X87FileComputesInDouble(const fextl::string& Filename) {
  const auto Slash = Filename.find_last_of('/');
  const auto Name = Slash == fextl::string::npos ? Filename : Filename.substr(Slash + 1);
  int FD = open(Filename.c_str(), O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    LogMan::Msg::IFmt("x87: {} keeps 80 bits: its file cannot be read", Name);
    return false;
  }
  uint8_t Ident[16] {};
  uint16_t Type {}, PHEntSize {}, PHNum {}, SHEntSize {}, SHNum {};
  uint32_t PHOff {}, SHOff {};
  bool Ok = X87ScanRead(FD, 0, &Ident) && !memcmp(Ident, "\177ELF", 4) && Ident[4] == 1 && X87ScanRead(FD, 16, &Type) &&
            X87ScanRead(FD, 28, &PHOff) && X87ScanRead(FD, 32, &SHOff) && X87ScanRead(FD, 42, &PHEntSize) && X87ScanRead(FD, 44, &PHNum) &&
            X87ScanRead(FD, 46, &SHEntSize) && X87ScanRead(FD, 48, &SHNum);
  bool Library = Ok && Type == 3; // ET_DYN without an interpreter: not a program
  for (uint32_t k = 0; Library && k < PHNum; k++) {
    uint32_t PType {};
    if (!X87ScanRead(FD, PHOff + uint64_t {k} * PHEntSize, &PType) || PType == 3 /* PT_INTERP */) {
      Library = false;
    }
  }
  uint64_t Instructions = 0, X87 = 0, KeptAt = 0;
  bool Kept = false;
  fextl::vector<uint8_t> Code;
  for (uint32_t k = 0; Library && !Kept && SHOff && k < SHNum; k++) {
    const uint64_t Header = SHOff + uint64_t {k} * SHEntSize;
    uint32_t SType {}, SFlags {}, SOffset {}, SSize {};
    if (!X87ScanRead(FD, Header + 4, &SType) || !X87ScanRead(FD, Header + 8, &SFlags) || !X87ScanRead(FD, Header + 16, &SOffset) ||
        !X87ScanRead(FD, Header + 20, &SSize)) {
      Ok = false;
      break;
    }
    if (SType != 1 /* PROGBITS */ || !(SFlags & 4) /* EXECINSTR */ || !SSize) {
      continue;
    }
    Code.resize(SSize);
    if (pread(FD, Code.data(), SSize, SOffset) != static_cast<ssize_t>(SSize)) {
      Ok = false;
      break;
    }
    for (size_t At = 0; At < SSize;) {
      bool KeptHere, X87Here;
      const size_t Length = X87ScanInstruction(Code.data() + At, SSize - At, &KeptHere, &X87Here);
      if (KeptHere) {
        Kept = true;
        KeptAt = SOffset + At;
        break;
      }
      At += Length ? Length : 1;
      Instructions += Length != 0;
      X87 += X87Here;
    }
  }
  close(FD);
  if (!Ok) {
    LogMan::Msg::IFmt("x87: {} keeps 80 bits: its ELF headers cannot be read", Name);
    return false;
  }
  if (!Library) {
    LogMan::Msg::IFmt("x87: {} keeps 80 bits: it is a program, not a shared library", Name);
    return false;
  }
  if (Kept) {
    LogMan::Msg::IFmt("x87: {} keeps 80 bits: its instruction at file offset 0x{:x} moves an 80-bit value or the FPU state", Name, KeptAt);
    return false;
  }
  const double Share = Instructions ? 100.0 * X87 / Instructions : 0;
  if (X87 * 100 < Instructions * X87MinPercent) {
    LogMan::Msg::IFmt("x87: {} keeps 80 bits: x87 is {:.1f}% of its {} instructions, under the {}% the rule is for", Name, Share,
                      Instructions, X87MinPercent);
    return false;
  }
  LogMan::Msg::IFmt("x87: {} computes in double: x87 is {:.1f}% of its {} instructions and none moves an 80-bit value or the FPU state",
                    Name, Share, Instructions);
  return true;
}
} // namespace

bool ContextImpl::X87ReducedFor(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP) {
  if (Config.x87ReducedPrecision()) {
    return true;
  }
  if (!Config.x87ReducedPrecisionLibraries() || Config.Is64BitMode() || !SyscallHandler) {
    return false;
  }
  // Any file mapping: a library need not be executable to be mapped, and the ones games bundle often are not (FEX
  // keeps the code cache's ExecutableFileInfo for executable files only).
  const fextl::string Filename = SyscallHandler->LookupMappedFilename(Thread, GuestRIP);
  if (Filename.empty()) {
    return false; // code with no file stays at 80 bits
  }
  {
    std::lock_guard lk(X87FileModesMutex);
    auto It = X87FileModes.find(Filename);
    if (It != X87FileModes.end()) {
      return It->second;
    }
  }
  const bool Reduced = X87FileComputesInDouble(Filename);
  std::lock_guard lk(X87FileModesMutex);
  return X87FileModes.emplace(Filename, Reduced).first->second;
}

ContextImpl::GenerateIRResult
ContextImpl::GenerateIR(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP, bool ExtendedDebugInfo, uint64_t MaxInst) {
  FEXCORE_PROFILE_SCOPED("GenerateIR");

  Thread->OpDispatcher->ResetWorkingList();
  // 80 bits unless the decoder finds the block's file computes x87 in double, at the block's first x87 instruction.
  Thread->OpDispatcher->SetX87Reduced(false);

  uint64_t TotalInstructions {0};
  uint64_t TotalInstructionsLength {0};

  bool HasCustomIR {};
  bool SpeculativeNoLow4G {false};

  if (HasCustomIRHandlers.load(std::memory_order_relaxed)) {
    std::shared_lock lk(CustomIRMutex);
    auto Handler = CustomIRHandlers.find(GuestRIP);
    if (Handler != CustomIRHandlers.end()) {
      TotalInstructions = 1;
      TotalInstructionsLength = 1;
      Handler->second.Handler(GuestRIP, Thread->OpDispatcher.get());
      HasCustomIR = true;
    }
  }

  if (!HasCustomIR) {
    const uint8_t* GuestCode {};
    GuestCode = reinterpret_cast<const uint8_t*>(GuestRIP);

    bool HadDispatchError {false};
    bool HadInvalidInst {false};

    Thread->FrontendDecoder->DecodeInstructionsAtEntry(Thread, GuestCode, GuestRIP, MaxInst);
    Thread->OpDispatcher->SetX87Reduced(Thread->FrontendDecoder->X87BlockReduced());

    auto BlockInfo = Thread->FrontendDecoder->GetDecodedBlockInfo();
    auto CodeBlocks = &BlockInfo->Blocks;

    SpeculativeNoLow4G = Config.Is64BitMode && BlockInfo->Is64BitMode && MaxInst != 1 &&
                         FEXCore::JITMemory::LowBase() != 0 && GuestRIP >= (1ULL << 32) && !NeedsLow4G(GuestRIP);
    if (SpeculativeNoLow4G) {
      for (auto CodePage : BlockInfo->CodePages) {
        if (CodePage < (1ULL << 32) || NeedsLow4G(CodePage)) {
          SpeculativeNoLow4G = false;
          break;
        }
      }
    }

    Thread->OpDispatcher->BeginFunction(GuestRIP, CodeBlocks, BlockInfo->TotalInstructionCount, BlockInfo->Is64BitMode,
                                        AreMonoHacksActive() && MonoBackpatcherBlock.load(std::memory_order_relaxed) == GuestRIP);

    const auto GPRSize = Thread->OpDispatcher->GetGPROpSize();

#ifdef ZYDIS_DISASSEMBLER
    const auto ZydisMachineMode = Config.Is64BitMode ? ZYDIS_MACHINE_MODE_LONG_64 : ZYDIS_MACHINE_MODE_LEGACY_32;
    if (FEXCore::Config::Get_X86DISASSEMBLE()) {
      const uint64_t DecodedMin = Thread->FrontendDecoder->DecodedMinAddress;
      const uint64_t DecodedMax = Thread->FrontendDecoder->DecodedMaxAddress;
      LogMan::Msg::IFmt("Guest x86 Begin (RIP={:#x}, {:#x}-{:#x})", GuestRIP, DecodedMin, DecodedMax);
    }
#endif

    std::optional<std::shared_lock<FEXCore::Utils::WritePriorityMutex::Mutex>> ForceTSOLk;
    const bool UseForceTSO = HasForceTSOInfo.load(std::memory_order_acquire);
    if (UseForceTSO) {
      ForceTSOLk.emplace(ForceTSOMutex);
    }

    for (size_t j = 0; j < CodeBlocks->size(); ++j) {
      const FEXCore::Frontend::Decoder::DecodedBlocks& Block = CodeBlocks->at(j);

#ifdef ZYDIS_DISASSEMBLER
      if (FEXCore::Config::Get_X86DISASSEMBLE() && CodeBlocks->size() > 1) {
        LogMan::Msg::IFmt("  Block {} Entry={:#x} NumInsts={}", j, Block.Entry, Block.NumInstructions);
      }
#endif

      bool BlockInForceTSOValidRange = false;
      auto InstForceTSOIt = ForceTSOInstructions.end();
      if (UseForceTSO && ForceTSOValidRanges.Contains({Block.Entry, Block.Entry + Block.Size})) {
        if (auto It = ForceTSOInstructions.lower_bound(Block.Entry); It != ForceTSOInstructions.end() && *It < Block.Entry + Block.Size) {
          InstForceTSOIt = It;
          BlockInForceTSOValidRange = true;
        }
      }

      // Set the block entry point
      Thread->OpDispatcher->SetNewBlockIfChanged(Block.Entry);

      uint64_t BlockInstructionsLength {};

      // Reset any block-specific state
      Thread->OpDispatcher->StartNewBlock();

      uint64_t InstsInBlock = Block.NumInstructions;

      if (InstsInBlock == 0) {
        // Special case for an empty instruction block.
        Thread->OpDispatcher->ExitFunction(Thread->OpDispatcher->_InlineEntrypointOffset(GPRSize, Block.Entry - GuestRIP));
      }

      for (size_t i = 0; i < InstsInBlock; ++i) {
        uint64_t InstAddress = Block.Entry + BlockInstructionsLength;
        const FEXCore::X86Tables::X86InstInfo* TableInfo {nullptr};
        const FEXCore::X86Tables::DecodedInst* DecodedInfo {nullptr};

        TableInfo = Block.DecodedInstructions[i].TableInfo;
        DecodedInfo = &Block.DecodedInstructions[i];

#ifdef ZYDIS_DISASSEMBLER
        if (FEXCore::Config::Get_X86DISASSEMBLE()) {
          const uint8_t* InstBytes = FEXCore::JITMemory::LowToHostPtr<const uint8_t>(InstAddress);
          ZydisDisassembledInstruction ZydisInst;
          if (ZYAN_SUCCESS(ZydisDisassembleIntel(ZydisMachineMode, InstAddress, InstBytes, DecodedInfo->InstSize, &ZydisInst))) {
            LogMan::Msg::IFmt("    {:#x}: {}", InstAddress, ZydisInst.text);
          } else {
            LogMan::Msg::IFmt("    {:#x}: (decode failed, {} bytes)", InstAddress, DecodedInfo->InstSize);
          }
        }
#endif

        bool IsLocked = DecodedInfo->Flags & FEXCore::X86Tables::DecodeFlags::FLAG_LOCK;

        // Do a partial register cache flush before every instruction. This
        // prevents cross-instruction static register caching, while allowing
        // context load/stores to be optimized within a block. Theoretically,
        // this flush is not required for correctness, all mandatory flushes are
        // included in instruction-specific handlers. Instead, this is a blunt
        // heuristic to make the register cache less aggressive, as the current
        // RA generates bad code in common cases with tied registers otherwise.
        //
        // However, it makes our exception handling behaviour more predictable.
        // It is potentially correctness bearing in that sense, but that is a
        // side effect here and (if that behaviour is required) we should handle
        // that more explicitly later.
        const bool HasSideEffects = ExtendedDebugInfo || Thread->OpDispatcher->CanHaveSideEffects(TableInfo, DecodedInfo);
        if (SpeculativeNoLow4G && Thread->OpDispatcher->NeedsLow4GForOp(TableInfo, DecodedInfo)) {
          SpeculativeNoLow4G = false;
        }
        // Speculative blocks may fault and recompile from any memory-accessing instruction:
        // flush canonical CF polarity and non-SRA cached state before side-effecting ops.
        Thread->OpDispatcher->FlushRegisterCache(!(SpeculativeNoLow4G && HasSideEffects));

        if (HasSideEffects) {
          Thread->OpDispatcher->_GuestOpcode(InstAddress - GuestRIP);
        }

        if (Config.SMCChecks == FEXCore::Config::CONFIG_SMC_FULL || Block.ForceFullSMCDetection) {
          auto ExistingCodePtr = FEXCore::JITMemory::LowToHostPtr<uint8_t>(Block.Entry + BlockInstructionsLength);
          auto InstAddressReg = Thread->OpDispatcher->_EntrypointOffset(GPRSize, InstAddress - GuestRIP);
          std::array<uint8_t, 0x10> CodeOriginal;
          memcpy(CodeOriginal.data(), ExistingCodePtr, DecodedInfo->InstSize);
          auto CodeChanged = Thread->OpDispatcher->_ValidateCode(CodeOriginal, InstAddressReg, DecodedInfo->InstSize);

          auto InvalidateCodeCond = Thread->OpDispatcher->CondJump(CodeChanged);

          auto CurrentBlock = Thread->OpDispatcher->GetCurrentBlock();
          auto CodeWasChangedBlock = Thread->OpDispatcher->CreateNewCodeBlockAtEnd();
          Thread->OpDispatcher->SetTrueJumpTarget(InvalidateCodeCond, CodeWasChangedBlock);

          Thread->OpDispatcher->SetCurrentCodeBlock(CodeWasChangedBlock);
          Thread->OpDispatcher->StartNewBlock();
          Thread->OpDispatcher->_ThreadRemoveCodeEntry();
          Thread->OpDispatcher->ExitFunction(Thread->OpDispatcher->_InlineEntrypointOffset(GPRSize, InstAddress - GuestRIP));

          auto NextOpBlock = Thread->OpDispatcher->CreateNewCodeBlockAfter(CurrentBlock);

          Thread->OpDispatcher->SetFalseJumpTarget(InvalidateCodeCond, NextOpBlock);
          Thread->OpDispatcher->SetCurrentCodeBlock(NextOpBlock);
          Thread->OpDispatcher->StartNewBlock();
        }

        const bool IsPause = DecodedInfo->OP == 0x90 && (DecodedInfo->Flags & X86Tables::DecodeFlags::FLAG_REP_PREFIX);
        Thread->OpDispatcher->SetPauseWatch(IsPause ? PauseWatchedAccess(*CodeBlocks, j, i) : nullptr);

        if (TableInfo && TableInfo->OpcodeDispatcher.OpDispatch) {
          auto Fn = TableInfo->OpcodeDispatcher.OpDispatch;
          Thread->OpDispatcher->ResetHandledLock();
          Thread->OpDispatcher->ResetDecodeFailure();
          IR::ForceTSOMode ForceTSO = IR::ForceTSOMode::NoOverride;
          if (BlockInForceTSOValidRange) {
            if (InstForceTSOIt != ForceTSOInstructions.end() && *InstForceTSOIt == InstAddress) {
              ForceTSO = IR::ForceTSOMode::ForceEnabled;
            } else {
              ForceTSO = IR::ForceTSOMode::ForceDisabled;
            }
          } else if (DecodedInfo->Flags & X86Tables::DecodeFlags::FLAG_FORCE_TSO) {
            ForceTSO = IR::ForceTSOMode::ForceEnabled;
          }

          Thread->OpDispatcher->SetForceTSO(ForceTSO);
          std::invoke(Fn, Thread->OpDispatcher, DecodedInfo);
          if (Thread->OpDispatcher->HadDecodeFailure()) {
            HadDispatchError = true;
          } else {
            if (Thread->OpDispatcher->HasHandledLock() != IsLocked) {
              HadDispatchError = true;
              LogMan::Msg::EFmt("Missing LOCK HANDLER at 0x{:x}{{'{}'}}", InstAddress, TableInfo->Name ?: "UND");
            }
            BlockInstructionsLength += DecodedInfo->InstSize;
            TotalInstructionsLength += DecodedInfo->InstSize;
            ++TotalInstructions;

            // Walk InstForceTSOIt forward past the handled instruction
            InstForceTSOIt =
              std::find_if(InstForceTSOIt, ForceTSOInstructions.end(), [&](auto Val) { return Val >= Block.Entry + BlockInstructionsLength; });
          }
        } else {
          // Invalid instruction
          if (!BlockInstructionsLength) {
            // SMC can modify block contents and patch invalid instructions to valid ones inline.
            // End blocks upon encountering them and only emit an invalid opcode exception if there are no prior instructions in the block (that could have modified it to be valid).

            if (TableInfo) {
              LogMan::Msg::EFmt("Invalid or Unknown instruction: {} 0x{:x}", TableInfo->Name ?: "UND", Block.Entry - GuestRIP);
            }

            if (Block.BlockStatus == Frontend::Decoder::DecodedBlockStatus::INVALID_INST ||
                Block.BlockStatus == Frontend::Decoder::DecodedBlockStatus::BAD_RELOCATION) {
              Thread->OpDispatcher->InvalidOp(DecodedInfo);
            } else if (Block.BlockStatus == Frontend::Decoder::DecodedBlockStatus::UNIMPLEMENTED_INST) {
              Thread->OpDispatcher->UnimplementedOp(DecodedInfo);
            } else {
              Thread->OpDispatcher->NoExecOp(DecodedInfo);
            }
          }

          HadInvalidInst = true;
        }

        const bool NeedsBlockEnd = (HadDispatchError && TotalInstructions > 0) ||
                                   (Thread->OpDispatcher->NeedsBlockEnder() && i + 1 == InstsInBlock) || HadInvalidInst;

        // If we had a dispatch error then leave early
        if (HadDispatchError && TotalInstructions == 0) {
          // Couldn't handle any instruction in op dispatcher
          Thread->OpDispatcher->DelayedDisownBuffer();
          return {std::nullopt, 0, 0, 0, 0, false, false};
        }

        if (NeedsBlockEnd) {
          // We had some instructions. Early exit
          Thread->OpDispatcher->ExitFunction(
            Thread->OpDispatcher->_InlineEntrypointOffset(GPRSize, Block.Entry + BlockInstructionsLength - GuestRIP));
          break;
        }


        if (Thread->OpDispatcher->FinishOp(DecodedInfo->PC + DecodedInfo->InstSize, i + 1 == InstsInBlock)) {
          break;
        }
      }
    }

#ifdef ZYDIS_DISASSEMBLER
    if (FEXCore::Config::Get_X86DISASSEMBLE()) {
      LogMan::Msg::IFmt("Guest x86 End");
    }
#endif

    Thread->OpDispatcher->Finalize();

    Thread->FrontendDecoder->DelayedDisownBuffer();
  }

  IR::IREmitter* IREmitter = Thread->OpDispatcher.get();

  auto ShouldDump = Thread->OpDispatcher->ShouldDumpIR();
  // Debug
  if (ShouldDump) {
    IRDumper(Thread, IREmitter, GuestRIP);
  }

  // Run the passmanager over the IR from the dispatcher
  Thread->PassManager->Run(IREmitter);

  // Debug
  if (ShouldDump) {
    IRDumper(Thread, IREmitter, GuestRIP);
  }

  auto View = IREmitter->ViewIR();
  if (View.GetHeader()->HasX87) {
    SpeculativeNoLow4G = false;
  }

  return {
    .IRView = View,
    .TotalInstructions = TotalInstructions,
    .TotalInstructionsLength = TotalInstructionsLength,
    .StartAddr = Thread->FrontendDecoder->DecodedMinAddress,
    .Length = Thread->FrontendDecoder->DecodedMaxAddress - Thread->FrontendDecoder->DecodedMinAddress,
    .NeedsAddGuestCodeRanges = !HasCustomIR,
    .SpeculativeNoLow4G = SpeculativeNoLow4G,
  };
}

ContextImpl::CompileCodeResult ContextImpl::CompileCode(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP, uint64_t MaxInst,
                                                        UnlockedCompileState* Unlocked) {
  if (SourcecodeResolver && Config.GDBSymbols()) {
    auto MappedSection = SyscallHandler->LookupExecutableFileSection(Thread, GuestRIP);
    if (MappedSection) {
      MappedSection->FileInfo.SourcecodeMap =
        SourcecodeResolver->GenerateMap(MappedSection->FileInfo.Filename, CodeMap::GetBaseFilename(MappedSection->FileInfo, false));
    }
  }

  // Generate IR + Meta Info
  //
  // With mtrack, a page is write-protected once it holds translated code, and a write to it then invalidates that code.
  // That protection used to come only after the block had been decoded and compiled, so a write landing between the
  // decoder's read and the protection went unseen and the block ran stale code from then on (HotSpot writes a `jmp $`
  // while it patches compiled code and the real instruction a moment later). A decode is therefore kept only when every
  // page it read was protected before it was read: the entry page is protected (then marked as holding code, so a page
  // marked by another thread is always protected already) before decoding, and when the block turns out to read other
  // pages that were not, those are protected too and the block is decoded again.
  //
  // When Unlocked is provided, CodeInvalidationMutex is released across GenerateIR and ARM64 temporary codegen so SMC
  // write faults on other threads do not stall waiting for every in-flight compile. Before decoding, the pages are
  // write-protected and InvalidationEpoch is recorded under shared_lock; right before migrating the compiled block into
  // the shared CodeBuffer, shared_lock is re-acquired and the block is committed only if no invalidation overlapped its
  // CodePages since EpochBefore.
  const bool ProtectBeforeDecode = !CodeCache.IsGeneratingCache && Config.SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK;
  const bool ReleaseInvalLock = Unlocked && Unlocked->InvalLock && ProtectBeforeDecode;
  uint64_t EpochBefore = 0;
  fextl::vector<uint64_t> ProtectedPages;
  auto ProtectPage = [&](uint64_t Page) {
    if (!Thread->LookupCache->HasCodePage(Page)) {
      SyscallHandler->MarkGuestExecutableRange(Thread, Page, FEXCore::Utils::FEX_PAGE_SIZE);
      const fextl::set<uint64_t> Entry {GuestRIP};
      Thread->LookupCache->AddBlockExecutableRange(Thread, Entry, Page, FEXCore::Utils::FEX_PAGE_SIZE);
    }
    ProtectedPages.push_back(Page);
  };
  auto GenerateProtectedIR = [&]() {
    if (ProtectBeforeDecode) {
      ProtectPage(GuestRIP & FEXCore::Utils::FEX_PAGE_MASK);
      if (ReleaseInvalLock) {
        EpochBefore = InvalidationEpoch.load(std::memory_order_acquire);
        Unlocked->InvalLock->unlock();
      }
    }
    for (int Attempt = 0;; ++Attempt) {
      auto Result = GenerateIR(Thread, GuestRIP, Config.GDBSymbols(), MaxInst);
      if (!ProtectBeforeDecode || !Result.IRView || !Result.NeedsAddGuestCodeRanges) {
        return Result;
      }

      fextl::vector<uint64_t> MissingPages;
      auto BlockInfo = Thread->FrontendDecoder->GetDecodedBlockInfo();
      for (auto CodePage : BlockInfo->CodePages) {
        if (std::find(ProtectedPages.begin(), ProtectedPages.end(), CodePage) == ProtectedPages.end()) {
          MissingPages.push_back(CodePage);
        }
      }
      if (MissingPages.empty()) {
        return Result;
      }
      if (Attempt == 63) {
        if (ReleaseInvalLock) {
          Unlocked->InvalLock->lock();
          Unlocked->Invalidated = true;
          Thread->OpDispatcher->DelayedDisownBuffer();
          return GenerateIRResult {{}, 0, 0, 0, 0, false, false};
        }
        return Result;
      }

      if (ReleaseInvalLock) {
        Unlocked->InvalLock->lock();
      }
      for (auto CodePage : MissingPages) {
        ProtectPage(CodePage);
      }
      if (ReleaseInvalLock) {
        // EpochBefore stays where the entry page was protected: a write to a page read so far (which also lifts its
        // protection) while the lock was released must still fail the commit.
        Unlocked->InvalLock->unlock();
      }

      // Decode again from the now protected pages.
      Thread->OpDispatcher->DelayedDisownBuffer();
    }
  };

  auto [IRView, TotalInstructions, TotalInstructionsLength, StartAddr, Length, NeedsAddGuestCodeRanges, SpeculativeNoLow4G] = GenerateProtectedIR();
  if (!IRView) {
    // OpDispatcher IR already released in this case.
    if (ReleaseInvalLock && !Unlocked->InvalLock->owns_lock()) {
      Unlocked->InvalLock->lock();
    }
    return {{}, nullptr, 0, 0, false};
  }

  // Attempt to get the CPU backend to compile this code
  // Re-check if another thread raced us in compiling this block.
  // When CodeInvalidationMutex is released, defer this check to BeforeCommit under shared_lock.
  if (!ReleaseInvalLock && MaxInst != 1) {
    if (auto Block = Thread->LookupCache->FindBlock(Thread, GuestRIP)) {
      // Raced to compile, release the OpDispatcher IR.
      Thread->OpDispatcher->DelayedDisownBuffer();
      return {.CompiledCode = {.BlockBegin = reinterpret_cast<uint8_t*>(Block), .EntryPoints = {{GuestRIP, reinterpret_cast<uint8_t*>(Block)}}},
              .DebugData = nullptr,
              .StartAddr = 0,
              .Length = 0,
              .NeedsAddGuestCodeRanges = false};
    }
  }

  auto DebugData = fextl::make_unique<FEXCore::Core::DebugData>();

  // If the trap flag is set we generate single instruction blocks that each check to generate a single step exception.
  bool TFSet = Thread->CurrentFrame->State.flags[X86State::RFLAG_TF_RAW_LOC];

  struct CommitCtx {
    ContextImpl* CTX;
    FEXCore::Core::InternalThreadState* Thread;
    uint64_t GuestRIP;
    uint64_t MaxInst;
    uint64_t EpochBefore;
    bool NeedsAddGuestCodeRanges;
    UnlockedCompileState* Unlocked;
  } Ctx {this, Thread, GuestRIP, MaxInst, EpochBefore, NeedsAddGuestCodeRanges, Unlocked};

  CPU::CPUBackend::BeforeCommitFn BeforeCommit = nullptr;
  if (ReleaseInvalLock) {
    BeforeCommit = [](void* Raw) -> bool {
      auto* C = static_cast<CommitCtx*>(Raw);
      C->Unlocked->InvalLock->lock();
      if (C->NeedsAddGuestCodeRanges) {
        auto BlockInfo = C->Thread->FrontendDecoder->GetDecodedBlockInfo();
        if (C->CTX->HasOverlappingInvalidation(C->EpochBefore, BlockInfo->CodePages)) {
          C->Unlocked->Invalidated = true;
          return false;
        }
      }
      if (C->MaxInst != 1) {
        if (auto Block = C->Thread->LookupCache->FindBlock(C->Thread, C->GuestRIP)) {
          C->Unlocked->RacedHostCode = Block;
          return false;
        }
      }
      return true;
    };
  }

  auto CompiledCode = Thread->CPUBackend->CompileCode(GuestRIP, Length, TotalInstructions == 1, &*IRView, DebugData.get(), TFSet,
                                                      BeforeCommit, ReleaseInvalLock ? &Ctx : nullptr, SpeculativeNoLow4G);

  // Release the IR
  Thread->OpDispatcher->DelayedDisownBuffer();

  return {
    .CompiledCode = std::move(CompiledCode),
    .DebugData = std::move(DebugData),
    .StartAddr = StartAddr,
    .Length = Length,
    .NeedsAddGuestCodeRanges = NeedsAddGuestCodeRanges,
  };
}

// Hash of the x86 bytes in the ranges, as they are in memory now.
static uint64_t HashBlockSource(const fextl::vector<std::pair<uint64_t, uint64_t>>& Ranges) {
  uint64_t Hash = 0;
  for (const auto& [Start, Size] : Ranges) {
    Hash = XXH3_64bits_withSeed(JITMemory::LowToHostPtr<const void>(Start), Size, Hash);
  }
  return Hash;
}

// The RIP and source hash of the last block compiled in each slot, to count compiles of a RIP compiled before
// (CompilerStats::Recompiled). A collision only loses a count.
static struct {
  std::atomic<uint64_t> RIP, Hash;
} LastCompiled[1 << 16];

static void CountCompile(uint64_t GuestRIP, uint64_t Hash, bool Hashed) {
  auto& Slot = LastCompiled[(GuestRIP ^ (GuestRIP >> 16)) & ((1 << 16) - 1)];
  if (Slot.RIP.load(std::memory_order_relaxed) == GuestRIP) {
    JITMemory::Stats.Recompiled.fetch_add(1, std::memory_order_relaxed);
    if (Hashed && Slot.Hash.load(std::memory_order_relaxed) == Hash) {
      JITMemory::Stats.RecompiledSame.fetch_add(1, std::memory_order_relaxed);
    }
  }
  Slot.RIP.store(GuestRIP, std::memory_order_relaxed);
  Slot.Hash.store(Hashed ? Hash : 0, std::memory_order_relaxed);
}

uintptr_t ContextImpl::CompileBlock(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestRIP, uint64_t MaxInst) {
  if constexpr (BLOCK_DEBUGGING) {
    // Block debugging logic is hand-written and needs to be handled with care.
    // Force MaxInst to only be one in this case.
    MaxInst = 1;

    // If the entrypoint is part of the single step targets then single step it.
    if (BlockDebuggerTracker.IsSingleStepTarget(GuestRIP)) {
      return CompileSingleStep(Frame, GuestRIP);
    }
  }

  auto Thread = Frame->Thread;
  if (Thread->LeaveOldCodeBuffers) {
    Thread->LeaveOldCodeBuffers = false;
    // Every block of every buffer is dropped, with its links, and every thread's caches are cleared: threads come
    // back here, compile into the newest buffer and let go of the older ones, which return to the host.
    SyscallHandler->InvalidateGuestCodeRange(Thread, 0, Config.VirtualMemSize);
    JITMemory::Stats.Spare.fetch_add(1, std::memory_order_relaxed);
    // Threads asleep in a syscall do not come back by themselves.
    SyscallHandler->ReleaseSleepersCodeBuffers(Thread);
  } else if (OldCodeBufferHeld.load(std::memory_order_relaxed) && OldCodeBufferHeld.exchange(false, std::memory_order_relaxed)) {
    SyscallHandler->ReleaseSleepersCodeBuffers(Thread);
  }
  FEXCORE_PROFILE_SCOPED("CompileBlock");
  FEXCORE_PROFILE_ACCUMULATION(Thread, AccumulatedJITTime);

  static_cast<ContextImpl*>(Thread->CTX)->SyscallHandler->PreCompile();

  // Keep signals deferred and prevent fork() mid-compile even while CodeInvalidationMutex is released.
  auto fork_lk = GuardSignalDeferringSection<std::shared_lock>(ForkCompileMutex, Thread);
  std::shared_lock<FEXCore::Utils::WritePriorityMutex::Mutex> lk(CodeInvalidationMutex);

  const bool AllowUnlocked = !CodeCache.IsGeneratingCache && MaxInst != 1 && Config.SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK;
  CompileCodeResult Compiled {};
  for (int CompileAttempt = 0;; ++CompileAttempt) {
    // Is the code in the cache?
    // The backends only check L1 and L2, not L3
    if (auto HostCode = Thread->LookupCache->FindBlock(Thread, GuestRIP)) {
      return HostCode;
    }

    // Dropped after a write to its page but compiled from the same bytes as are there now: used again. Its pages are
    // write-protected again first, so a write from here on faults (and waits for CodeInvalidationMutex, held shared).
    if (MaxInst != 1 && Config.SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK && !NeedsLow4G(GuestRIP)) {
      if (auto Retired = Thread->LookupCache->TakeRetired(GuestRIP)) {
        const fextl::set<uint64_t> Entry {GuestRIP};
        for (auto CodePage : Retired->CodePages) {
          if (Thread->LookupCache->AddBlockExecutableRange(Thread, Entry, CodePage, FEXCore::Utils::FEX_PAGE_SIZE)) {
            SyscallHandler->MarkGuestExecutableRange(Thread, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
          }
        }
        if (HashBlockSource(Retired->Source->Ranges) == Retired->Source->Hash) {
          Thread->LookupCache->AddBlockMapping(Thread, GuestRIP, Retired->CodePages, reinterpret_cast<void*>(Retired->HostCode),
                                               Retired->Source);
          JITMemory::Stats.Reused.fetch_add(1, std::memory_order_relaxed);
          return Retired->HostCode;
        }
      }
    }

    // Accumulate a JIT count now, as even if another thread raced us, it should count as a compile.
    FEXCORE_PROFILE_INSTANT_INCREMENT(Thread, AccumulatedJITCount, 1);

    UnlockedCompileState Unlocked {.InvalLock = &lk};
    const bool UseUnlocked = AllowUnlocked && CompileAttempt < 3;
    timespec CompileStart {}, CompileEnd {};
    clock_gettime(CLOCK_MONOTONIC, &CompileStart);
    Compiled = CompileCode(Thread, GuestRIP, MaxInst, UseUnlocked ? &Unlocked : nullptr);
    clock_gettime(CLOCK_MONOTONIC, &CompileEnd);
    JITMemory::Stats.CompileNs.fetch_add((CompileEnd.tv_sec - CompileStart.tv_sec) * 1000000000ull + CompileEnd.tv_nsec -
                                           CompileStart.tv_nsec,
                                         std::memory_order_relaxed);
    if (UseUnlocked && !lk.owns_lock()) {
      // Every way out of an unlocked compile takes the lock back; a path that did not can't be trusted to commit.
      lk.lock();
      continue;
    }
    if (Unlocked.RacedHostCode) {
      return Unlocked.RacedHostCode;
    }
    if (Unlocked.Invalidated) {
      continue;
    }
    break;
  }

  auto& [CompiledCode, DebugData, StartAddr, Length, NeedsAddGuestCodeRanges] = Compiled;
  if (DebugData) {
    JITMemory::Stats.Compiled.fetch_add(1, std::memory_order_relaxed);
    JITMemory::Stats.CodeBytes.fetch_add(CompiledCode.Size, std::memory_order_relaxed);
  }
  auto CodePtr = CompiledCode.EntryPoints[GuestRIP];
  if (CodePtr == nullptr) {
    return 0;
  } else if (!DebugData) {
    // DebugData wasn't populated, indicating another thread raced us for compiling this block
    return reinterpret_cast<uintptr_t>(CodePtr);
  }

  // The core managed to compile the code.
  if (Config.BlockJITNaming()) {
    auto FragmentBasePtr = CompiledCode.BlockBegin;

    auto GuestRIPLookup = SyscallHandler->LookupExecutableFileSection(Thread, GuestRIP);

    if (DebugData->Subblocks.size()) {
      for (auto& Subblock : DebugData->Subblocks) {
        auto BlockBasePtr = FragmentBasePtr + Subblock.HostCodeOffset;
        if (GuestRIPLookup) {
          Symbols.Register(Thread->SymbolBuffer.get(), BlockBasePtr, CompiledCode.Size, GuestRIPLookup->FileInfo.Filename,
                           GuestRIP - GuestRIPLookup->FileStartVA);
        } else {
          Symbols.Register(Thread->SymbolBuffer.get(), BlockBasePtr, GuestRIP, Subblock.HostCodeSize);
        }
      }
    } else {
      if (GuestRIPLookup) {
        Symbols.Register(Thread->SymbolBuffer.get(), FragmentBasePtr, CompiledCode.Size, GuestRIPLookup->FileInfo.Filename,
                         GuestRIP - GuestRIPLookup->FileStartVA);
      } else {
        Symbols.Register(Thread->SymbolBuffer.get(), FragmentBasePtr, GuestRIP, CompiledCode.Size);
      }
    }
  }

  if (Config.LibraryJITNaming() || Config.GDBSymbols()) {
    auto MappedSection = SyscallHandler->LookupExecutableFileSection(Thread, GuestRIP);
    if (MappedSection) {
      if (Config.LibraryJITNaming()) {
        Symbols.RegisterNamedRegion(Thread->SymbolBuffer.get(), CodePtr, DebugData->HostCodeSize, MappedSection->FileInfo.Filename);
      }

      if (Config.GDBSymbols()) {
        GDBJITRegister(MappedSection->FileInfo, MappedSection->FileStartVA, GuestRIP, (uintptr_t)CodePtr, *DebugData);
      }
    }
  }

  // Clear any relocations that might have been generated
  if (!CodeCache.IsGeneratingCache) {
    Thread->CPUBackend->ClearRelocations();
  }

  fextl::vector<uint64_t> CodePages;
  fextl::shared_ptr<const GuestToHostMap::BlockSource> Source;

  if (NeedsAddGuestCodeRanges) {
    // Track in the guest to host map all entrypoints for all pages the compiled block touches, if any page didn't previously
    // contain code, inform the frontend so it can setup SMC detection.
    auto BlockInfo = Thread->FrontendDecoder->GetDecodedBlockInfo();
    if (Config.SMCChecks == FEXCore::Config::CONFIG_SMC_MTRACK && MaxInst != 1) {
      // The bytes are those decoded: the pages were write-protected before the decode, and a write since then waits for
      // CodeInvalidationMutex, held shared here.
      fextl::vector<std::pair<uint64_t, uint64_t>> Ranges;
      for (const auto& Block : BlockInfo->Blocks) {
        if (Block.Size) {
          Ranges.emplace_back(Block.Entry, Block.Size);
        }
      }
      const auto Hash = HashBlockSource(Ranges);
      CountCompile(GuestRIP, Hash, true);
      Source = fextl::make_shared<const GuestToHostMap::BlockSource>(GuestToHostMap::BlockSource {std::move(Ranges), Hash});
    } else {
      CountCompile(GuestRIP, 0, false);
    }
    CodePages.reserve(BlockInfo->CodePages.size());
    CodePages.insert(CodePages.end(), BlockInfo->CodePages.begin(), BlockInfo->CodePages.end());
    for (auto CodePage : BlockInfo->CodePages) {
      if (Thread->LookupCache->AddBlockExecutableRange(Thread, BlockInfo->EntryPoints, CodePage, FEXCore::Utils::FEX_PAGE_SIZE)) {
        SyscallHandler->MarkGuestExecutableRange(Thread, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
      }
    }
  }

  // Insert to lookup cache

  for (auto [GuestAddr, HostAddr] : CompiledCode.EntryPoints) {
    Thread->LookupCache->AddBlockMapping(Thread, GuestAddr, CodePages, HostAddr, Source);
  }

  if (CodeMapWriter) {
    auto Region = SyscallHandler->LookupExecutableFileSection(Thread, GuestRIP);
    if (Region && Region->FileStartVA != 0) {
      CodeMapWriter->AppendBlock(*Region, GuestRIP);
    }
  }

  return (uintptr_t)CodePtr;
}

uintptr_t ContextImpl::CompileSingleStep(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestRIP) {
  FEXCORE_PROFILE_SCOPED("CompileSingleStep");
  auto Thread = Frame->Thread;

  static_cast<ContextImpl*>(Thread->CTX)->SyscallHandler->PreCompile();

  // Invalidate might take a unique lock on this, to guarantee that during invalidation no code gets compiled
  auto lk = GuardSignalDeferringSection<std::shared_lock>(CodeInvalidationMutex, Thread);

  auto [CompiledCode, DebugData, StartAddr, Length, _] = CompileCode(Thread, GuestRIP, 1);
  auto CodePtr = CompiledCode.EntryPoints[GuestRIP];
  if (CodePtr == nullptr) {
    return 0;
  }

  // Clear any relocations that might have been generated
  Thread->CPUBackend->ClearRelocations();

  return (uintptr_t)CodePtr;
}

void ContextImpl::RetireCodeBuffersCodeRange(uint64_t Start, uint64_t Length) {
  FEXCORE_PROFILE_SCOPED("RetireCodeBuffersCodeRange");

  LOGMAN_THROW_A_FMT(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");
  RecordInvalidation(Start, Length);
  std::scoped_lock lk {CodeBufferListLock};
  auto it = CodeBufferList.begin();
  while (it != CodeBufferList.end()) {
    if (auto Strong = it->lock()) {
      Strong->LookupCache->InvalidateRange(Start, Length, true);
      it++;
    } else {
      it = CodeBufferList.erase(it);
    }
  }
}

void ContextImpl::InvalidateCodeBuffersCodeRange(uint64_t Start, uint64_t Length) {
  FEXCORE_PROFILE_SCOPED("InvalidateCodeBuffersCodeRange");

  LOGMAN_THROW_A_FMT(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");
  RecordInvalidation(Start, Length);
  std::scoped_lock lk {CodeBufferListLock};
  auto it = CodeBufferList.begin();
  while (it != CodeBufferList.end()) {
    if (auto Strong = it->lock()) {
      Strong->LookupCache->InvalidateRange(Start, Length);
      it++;
    } else {
      it = CodeBufferList.erase(it);
    }
  }
}

void ContextImpl::InvalidateThreadCachedCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) {
  LOGMAN_THROW_A_FMT(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");

  // Ensures now-modified mappings aren't cached as being in their previous non-executable state.
  // Accessing FrontendDecoder is safe as the thread's code invalidation mutex must be locked here.
  Thread->FrontendDecoder->ResetExecutableRangeCache();

  if (Thread->LookupCache->InvalidateCacheRange(Start, Length)) {
    FEXCORE_PROFILE_SCOPED("InvalidateCallRet");

    FEXCore::Core::InternalThreadState::ClearCallRetStack(Thread->CallRetStackBase);
  }
}

void ContextImpl::ReleaseSleepersCodeBuffers(const fextl::vector<FEXCore::Core::InternalThreadState*>& Threads) {
  LOGMAN_THROW_A_FMT(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");

  // Only syscalls the dispatcher makes return outside the blocks (the JIT's Syscall op).
  if (!Config.DisableVixlIndirectCalls || SyscallHandler->GetOSABI() == FEXCore::HLE::SyscallOSABI::OS_GENERIC) {
    return;
  }

  // In a syscall the dispatcher made, and in no signal handler: such a thread runs no code until it comes back to the
  // top of the dispatcher, and looks for its next block there.
  const auto Asleep = [](FEXCore::Core::InternalThreadState* Thread) {
    const auto Frame = Thread->CurrentFrame;
    return (__atomic_load_n(&Frame->InSyscallInfo, __ATOMIC_RELAXED) & FEXCore::Core::CpuStateFrame::DISPATCHER_SYSCALL) != 0 &&
           __atomic_load_n(&Frame->SignalHandlerRefCounter, __ATOMIC_RELAXED) == 0;
  };

  const auto Latest = GetLatest();
  std::scoped_lock lk {CodeBufferListLock};
  for (auto& Weak : CodeBufferList) {
    auto Buffer = Weak.lock();
    if (!Buffer || Buffer == Latest || Buffer->MemoryReleased) {
      continue;
    }

    fextl::vector<FEXCore::Core::InternalThreadState*> Sleepers;
    bool MayRun = false;
    for (auto Thread : Threads) {
      if (!Thread || !Thread->CPUBackend || !Thread->CurrentFrame) {
        continue;
      }
      if (Thread->CPUBackend->KeepsForSignalHandler(Buffer.get())) {
        MayRun = true;
        break;
      }
      if (Thread->CPUBackend->GetCurrentCodeBuffer() != Buffer.get()) {
        continue;
      }
      if (!Asleep(Thread)) {
        MayRun = true;
        break;
      }
      Sleepers.push_back(Thread);
    }
    // Anyone else holding it (a thread linking the block it came from) may still run it.
    if (MayRun || Buffer.use_count() != static_cast<long>(Sleepers.size()) + 1) {
      continue;
    }

    // Nothing of the buffer stays where a sleeper looks for code when it wakes: its caches, the buffer's blocks.
    for (auto Thread : Sleepers) {
      auto lk = Thread->LookupCache->AcquireWriteLock();
      Thread->LookupCache->ClearCache(lk);
    }
    // Pairs with the barrier after the dispatcher's syscall: a thread still seen in its syscall now sees its caches
    // cleared when it comes back. One that came back meanwhile keeps the buffer, until it compiles.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!std::all_of(Sleepers.begin(), Sleepers.end(), Asleep)) {
      continue;
    }

    // Nor on its return stack.
    for (auto Thread : Sleepers) {
      FEXCore::Core::InternalThreadState::ClearCallRetStack(Thread->CallRetStackBase);
    }
    Buffer->ReleaseMemory();
  }
}

void ContextImpl::ThreadRemoveCodeEntryFromJit(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestRIP) {
  static_cast<ContextImpl*>(Frame->Thread->CTX)->SyscallHandler->InvalidateGuestCodeRange(Frame->Thread, GuestRIP, 1);
}

std::optional<CustomIRResult>
ContextImpl::AddCustomIREntrypoint(uintptr_t Entrypoint, CustomIREntrypointHandler Handler, void* Creator, void* Data) {
  LOGMAN_THROW_A_FMT(Config.Is64BitMode || !(Entrypoint >> 32), "64-bit Entrypoint in 32-bit mode {:x}", Entrypoint);

  std::unique_lock lk(CustomIRMutex);

  auto InsertedIterator = CustomIRHandlers.emplace(Entrypoint, CustomIRHandlerEntry {Handler, Creator, Data});
  HasCustomIRHandlers = true;

  if (!InsertedIterator.second) {
    const auto& [fn, Creator, Data] = InsertedIterator.first->second;
    return CustomIRResult(Creator, Data);
  }

  return std::nullopt;
}

void ContextImpl::AddThunkTrampolineIRHandler(uintptr_t Entrypoint, uintptr_t GuestThunkEntrypoint) {
  LOGMAN_THROW_A_FMT(Entrypoint, "Tried to link null pointer address to guest function");
  LOGMAN_THROW_A_FMT(GuestThunkEntrypoint, "Tried to link address to null pointer guest function");
  if (!Config.Is64BitMode) {
    LOGMAN_THROW_A_FMT((Entrypoint >> 32) == 0, "Tried to link 64-bit address in 32-bit mode");
    LOGMAN_THROW_A_FMT((GuestThunkEntrypoint >> 32) == 0, "Tried to link 64-bit address in 32-bit mode");
  }

  LogMan::Msg::DFmt("Thunks: Adding guest trampoline from address {:#x} to guest function {:#x}", Entrypoint, GuestThunkEntrypoint);

  auto Result = AddCustomIREntrypoint(
    Entrypoint,
    [this, GuestThunkEntrypoint](uintptr_t Entrypoint, FEXCore::IR::IREmitter* emit) {
      auto IRHeader = emit->_IRHeader(emit->Invalid(), Entrypoint, 0, 0, 0, 0);
      auto Block = emit->CreateCodeNode(true, 0);
      IRHeader.first->Blocks = emit->WrapNode(Block);
      emit->SetCurrentCodeBlock(Block);

      const auto GPRSize = this->Config.Is64BitMode ? IR::OpSize::i64Bit : IR::OpSize::i32Bit;

      // Thunk entry-points don't get cached, don't need to be padded.
      if (GPRSize == IR::OpSize::i64Bit) {
        IR::Ref R = emit->_StoreRegister(emit->Constant(Entrypoint), GPRSize);
        R->Reg = IR::PhysicalRegister(IR::RegClass::GPRFixed, X86State::REG_R11).Raw;
      } else {
        emit->_StoreContextFPR(GPRSize, emit->_VCastFromGPR(IR::OpSize::i64Bit, IR::OpSize::i64Bit, emit->Constant(Entrypoint)),
                               offsetof(Core::CPUState, mm[0][0]));
      }
      emit->_ExitFunction(IR::OpSize::i64Bit, emit->Constant(GuestThunkEntrypoint), IR::BranchHint::None, emit->Invalid(), emit->Invalid());
    },
    ThunkHandler, (void*)GuestThunkEntrypoint);

  if (Result.has_value()) {
    if (Result->Creator != ThunkHandler) {
      ERROR_AND_DIE_FMT("Input address for AddThunkTrampoline is already linked by another module");
    }
    if (Result->Data != (void*)GuestThunkEntrypoint) {
      // NOTE: This may happen in Vulkan thunks if the Vulkan driver resolves two different symbols
      //       to the same function (e.g. vkGetPhysicalDeviceFeatures2/vkGetPhysicalDeviceFeatures2KHR)
      LogMan::Msg::EFmt("Input address for AddThunkTrampoline is already linked elsewhere");
    }
  }
}

void ContextImpl::AddForceTSOInformation(const IntervalList<uint64_t>& ValidRanges, fextl::set<uint64_t>&& Instructions) {
  LogMan::Throw::AFmt(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");
  std::unique_lock lk(ForceTSOMutex);
  ForceTSOValidRanges.Insert(ValidRanges);
  ForceTSOInstructions.merge(std::move(Instructions));
  HasForceTSOInfo.store(!ForceTSOValidRanges.Empty(), std::memory_order_release);
}

void ContextImpl::RemoveForceTSOInformation(uint64_t Address, uint64_t Size) {
  LogMan::Throw::AFmt(CodeInvalidationMutex.try_lock() == false, "CodeInvalidationMutex needs to be unique_locked here");
  std::unique_lock lk(ForceTSOMutex);
  ForceTSOValidRanges.Remove({Address, Address + Size});
  ForceTSOInstructions.erase(ForceTSOInstructions.lower_bound(Address), ForceTSOInstructions.upper_bound(Address + Size));
  HasForceTSOInfo.store(!ForceTSOValidRanges.Empty(), std::memory_order_release);
}

void ContextImpl::MarkMonoBackpatcherBlock(uint64_t BlockEntry) {
  MonoBackpatcherBlock.store(BlockEntry, std::memory_order_relaxed);
}

void ContextImpl::RemoveCustomIREntrypoint(FEXCore::Core::InternalThreadState* Thread, uintptr_t Entrypoint) {
  LOGMAN_THROW_A_FMT(Config.Is64BitMode || !(Entrypoint >> 32), "64-bit Entrypoint in 32-bit mode {:x}", Entrypoint);

  std::scoped_lock lk(CustomIRMutex);

  CustomIRHandlers.erase(Entrypoint);
  HasCustomIRHandlers = !CustomIRHandlers.empty();
  SyscallHandler->InvalidateGuestCodeRange(Thread, Entrypoint, 1);
}

void ContextImpl::MonoBackpatcherWrite(FEXCore::Core::CpuStateFrame* Frame, uint8_t Size, uint64_t Address, uint64_t Value) {
  auto Thread = Frame->Thread;
  auto CTX = static_cast<ContextImpl*>(Thread->CTX);
  {
    auto lk = GuardSignalDeferringSection(CTX->CodeInvalidationMutex, Thread);

    if (Size == 8) {
      *FEXCore::JITMemory::LowToHostPtr<uint64_t>(Address) = Value;
    } else if (Size == 4) {
      *FEXCore::JITMemory::LowToHostPtr<uint32_t>(Address) = Value;
    } else {
      ERROR_AND_DIE_FMT("Unexpected write size for backpatcher: {}", Size);
    }
  }

  CTX->SyscallHandler->InvalidateGuestCodeRange(Thread, Address, Size);
}

void ContextImpl::ConfigureAOTGen(FEXCore::Core::InternalThreadState* Thread, fextl::set<uint64_t>* ExternalBranches, uint64_t SectionMaxAddress) {
  Thread->FrontendDecoder->SetExternalBranches(ExternalBranches);
}
} // namespace FEXCore::Context
