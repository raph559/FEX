// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|arm64
$end_info$
*/

#ifndef _WIN32
#include <FEXCore/Utils/JITMemory.h>
#include <syscall.h>
#endif

#include "Interface/Context/Context.h"
#include "Interface/Core/JIT/DebugData.h"
#include "Interface/Core/JIT/JITClass.h"

#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/EnumUtils.h>
#include <FEXCore/Utils/SpinWaitLock.h>

#include <algorithm>

namespace FEXCore::CPU {

DEF_OP(WFET) {
  auto Op = IROp->C<IR::IROp_WFET>();
  const auto Lower = GetReg(Op->Lower);
  const auto Upper = GetReg(Op->Upper);

  // Combine registers.
  mov(ARMEmitter::Size::i64Bit, TMP1, Lower);
  bfi(ARMEmitter::Size::i64Bit, TMP1, Upper, 32, 32);
  if (CTX->Config.TSCScale) {
    // Scale back to ARM64 TSC scale if necessary
    lsr(ARMEmitter::Size::i64Bit, TMP1, TMP1, CTX->Config.TSCScale);
  }

  // Clear the exclusive monitor so it can't spuriously wake up with that event.
  clrex();

  // Execute wfet to wait until the TSC.
  wfet(TMP1);
}

DEF_OP(GuestOpcode) {
  auto Op = IROp->C<IR::IROp_GuestOpcode>();
  // metadata
  DebugData->GuestOpcodes.push_back({Op->GuestEntryOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
}

DEF_OP(Fence) {
  auto Op = IROp->C<IR::IROp_Fence>();
  switch (Op->Fence) {
  case IR::FenceType::Load: dmb(ARMEmitter::BarrierScope::LD); break;
  case IR::FenceType::LoadStore: dmb(ARMEmitter::BarrierScope::SY); break;
  case IR::FenceType::Store: dmb(ARMEmitter::BarrierScope::ST); break;
  case IR::FenceType::Inst: isb(); break;
  default: LOGMAN_MSG_A_FMT("Unknown Fence: {}", Op->Fence); break;
  }
}

DEF_OP(Break) {
  auto Op = IROp->C<IR::IROp_Break>();

  // First we must reset the stack
  ResetStack();

  Core::CpuStateFrame::SynchronousFaultDataStruct State = {
    .FaultToTopAndGeneratedException = 1,
    .Signal = Op->Reason.Signal,
    .TrapNo = Op->Reason.TrapNumber,
    .si_code = Op->Reason.si_code,
    .err_code = Op->Reason.ErrorRegister,
  };

  uint64_t Constant {};
  memcpy(&Constant, &State, sizeof(State));

  LoadConstant(ARMEmitter::Size::i64Bit, TMP1, Constant);
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData));

  switch (Op->Reason.Signal) {
  case Core::FAULT_SIGILL:
    ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestSignal_SIGILL));
    br(TMP1);
    break;
  case Core::FAULT_SIGTRAP:
    ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestSignal_SIGTRAP));
    br(TMP1);
    break;
  case Core::FAULT_SIGSEGV:
    ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestSignal_SIGSEGV));
    br(TMP1);
    break;
  default:
    ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestSignal_SIGTRAP));
    br(TMP1);
    break;
  }
}

DEF_OP(GetRoundingMode) {
  auto Dst = GetReg(Node);
  mrs(Dst, ARMEmitter::SystemRegister::FPCR);
  ubfx(ARMEmitter::Size::i64Bit, Dst, Dst, 22, 3);

  // FTZ is already in the correct location
  // Rounding mode is different
  //
  // Need to remap rounding mode from order nearest, pos inf, neg inf, toward
  // zero. Just swapping 01 and 10. That's a bitfield reverse. Round mode is in
  // bottom two bits. After reversing as a 32-bit operation, it'll be in [31:30]
  // and ripe for reinsertion back at 0.
  static_assert(FEXCore::ToUnderlying(IR::RoundMode::Nearest) == 0);
  static_assert(FEXCore::ToUnderlying(IR::RoundMode::NegInfinity) == 1);
  static_assert(FEXCore::ToUnderlying(IR::RoundMode::PosInfinity) == 2);
  static_assert(FEXCore::ToUnderlying(IR::RoundMode::TowardsZero) == 3);

  rbit(ARMEmitter::Size::i32Bit, TMP1, Dst);
  bfi(ARMEmitter::Size::i64Bit, Dst, TMP1, 30, 2);
}

DEF_OP(SetRoundingMode) {
  auto Op = IROp->C<IR::IROp_SetRoundingMode>();
  auto Src = GetReg(Op->RoundMode);
  auto MXCSR = GetReg(Op->MXCSR);

  // As above, setup the rounding flags in [31:30]
  rbit(ARMEmitter::Size::i32Bit, TMP2, Src);
  // and extract
  lsr(ARMEmitter::Size::i32Bit, TMP2, TMP2, 30);

  mrs(TMP1, ARMEmitter::SystemRegister::FPCR);

  // vixl simulator doesn't support anything beyond ties-to-even rounding
  if (CTX->Config.DisableVixlIndirectCalls) [[likely]] {
    // Insert the rounding flags
    bfi(ARMEmitter::Size::i64Bit, TMP1, TMP2, 22, 2);
  }

  // Insert the FTZ flag
  lsr(ARMEmitter::Size::i64Bit, TMP2, Src, 2);
  bfi(ARMEmitter::Size::i64Bit, TMP1, TMP2, 24, 1);

  if (Op->SetDAZ && HostSupportsAFP) {
    // Extract DAZ from MXCSR and insert to in FPCR.FIZ
    bfxil(ARMEmitter::Size::i64Bit, TMP1, MXCSR, 6, 1);
  }

  // Now save the new FPCR
  msr(ARMEmitter::SystemRegister::FPCR, TMP1);
}

DEF_OP(PushRoundingMode) {
  auto Op = IROp->C<IR::IROp_PushRoundingMode>();
  auto Dest = GetReg(Node);

  // Save the old rounding mode
  mrs(Dest, ARMEmitter::SystemRegister::FPCR);

  // vixl simulator doesn't support anything beyond ties-to-even rounding
  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    return;
  }

  // Insert the rounding flags, reversing the mode bits as above
  if (Op->RoundMode == 3) {
    orr(ARMEmitter::Size::i64Bit, TMP1, Dest, 3 << 22);
  } else if (Op->RoundMode == 0) {
    and_(ARMEmitter::Size::i64Bit, TMP1, Dest, ~(3 << 22));
  } else {
    LOGMAN_THROW_A_FMT(Op->RoundMode == 1 || Op->RoundMode == 2, "expect a valid round mode");

    and_(ARMEmitter::Size::i64Bit, TMP1, Dest, ~(Op->RoundMode << 22));
    orr(ARMEmitter::Size::i64Bit, TMP1, TMP1, (Op->RoundMode == 2 ? 1 : 2) << 22);
  }

  // Now save the new FPCR
  msr(ARMEmitter::SystemRegister::FPCR, TMP1);
}

DEF_OP(PopRoundingMode) {
  auto Op = IROp->C<IR::IROp_PopRoundingMode>();
  msr(ARMEmitter::SystemRegister::FPCR, GetReg(Op->FPCR));
}

DEF_OP(Print) {
  auto Op = IROp->C<IR::IROp_Print>();

  PushDynamicRegs(TMP1);
  SpillStaticRegs(TMP1);

  if (IsGPR(Op->Value)) {
    mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, GetReg(Op->Value));
    ldr(ARMEmitter::XReg::x3, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.PrintValue));
  } else {
    fmov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, GetVReg(Op->Value), false);
    fmov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r1, GetVReg(Op->Value), true);
    ldr(ARMEmitter::XReg::x3, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.PrintVectorValue));
  }

  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    if (IsGPR(Op->Value)) {
      GenerateIndirectRuntimeCall<void, uint64_t>(ARMEmitter::Reg::r3);
    } else {
      GenerateIndirectRuntimeCall<void, uint64_t, uint64_t>(ARMEmitter::Reg::r3);
    }
  } else {
    blr(ARMEmitter::Reg::r3);
  }

  FillStaticRegs();
  PopDynamicRegs();
}

DEF_OP(PrintMsg) {
  auto Op = IROp->C<IR::IROp_PrintMsg>();

  PushDynamicRegs(TMP1);
  SpillStaticRegs(TMP1);

  LoadConstant(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, reinterpret_cast<uintptr_t>(Op->Value));
  ldr(ARMEmitter::XReg::x1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.PrintMsgValue));

  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    GenerateIndirectRuntimeCall<void, uint64_t>(ARMEmitter::Reg::r1);
  } else {
    blr(ARMEmitter::Reg::r1);
  }

  FillStaticRegs();
  PopDynamicRegs();
}

DEF_OP(ProcessorID) {
  if (CTX->HostFeatures.SupportsCPUIndexInTPIDRRO) {
    mrs(GetReg(Node), ARMEmitter::SystemRegister::TPIDRRO_EL0);
    return;
  }
#ifdef _WIN32
  else {
    // If on Windows and TPIDRRO isn't supported (like in wine), then this is a programming error.
    ERROR_AND_DIE_FMT("Unsupported");
  }
#else
  if (JITMemory::RunsNative()) {
    mov(ARMEmitter::Size::i64Bit, GetReg(Node), ARMEmitter::Reg::zr);
    return;
  }
  // We always need to spill x8 since we can't know if it is live at this SSA location
  uint32_t SpillMask = 1U << 8;

  // Ordering is incredibly important here
  // We must spill any overlapping registers first THEN claim we are in a syscall without invalidating state at all
  // Only spill the registers that intersect with our usage
  SpillStaticRegs(TMP1, {
                          .GPRSpillMask = SpillMask,
                          .FPRs = false,
                        });

  // Now that we are spilled, store in the state that we are in a syscall
  // Still without overwriting registers that matter
  // 16bit LoadConstant to be a single instruction
  // We must always spill at least one register (x8) so this value always has a bit set
  // This gives the signal handler a value to check to see if we are in a syscall at all
  LoadConstant(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, SpillMask & 0xFFFF);
  str(ARMEmitter::XReg::x0, STATE, offsetof(FEXCore::Core::CpuStateFrame, InSyscallInfo));

  // Allocate some temporary space for storing the uint32_t CPU and Node IDs
  sub(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::rsp, ARMEmitter::Reg::rsp, 16);

  // Load the getcpu syscall number
#if defined(ARCHITECTURE_x86_64)
  // Just to ensure the syscall number doesn't change if compiled for an x86_64 host.
  constexpr auto GetCPUSyscallNum = 0xa8;
#else
  constexpr auto GetCPUSyscallNum = SYS_getcpu;
#endif
  LoadConstant(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r8, GetCPUSyscallNum);

  // CPU pointer in x0
  add(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, ARMEmitter::Reg::rsp, 0);
  // Node in x1
  add(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r1, ARMEmitter::Reg::rsp, 4);

  svc(0);
  // On updated signal mask we can receive a signal RIGHT HERE

  // Load the values returned by the kernel
  ldp<ARMEmitter::IndexType::OFFSET>(ARMEmitter::WReg::w0, ARMEmitter::WReg::w1, ARMEmitter::Reg::rsp);
  // Deallocate stack space
  sub(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::rsp, ARMEmitter::Reg::rsp, 16);

  // Now that we are done in the syscall we need to carefully peel back the state
  // First unspill the registers from before

  FillStaticRegs({
    .OptionalReg = ARMEmitter::Reg::r8,
    .OptionalReg2 = ARMEmitter::Reg::r2,
    .GPRFillMask = SpillMask,
    .FPRs = false,
  });

  // Now the registers we've spilled are back in their original host registers
  // We can safely claim we are no longer in a syscall
  str(ARMEmitter::XReg::zr, STATE, offsetof(FEXCore::Core::CpuStateFrame, InSyscallInfo));

  // Now store the result in the destination in the expected format
  // uint32_t Res = (node << 12) | cpu;
  // CPU is in w0
  // Node is in w1
  orr(ARMEmitter::Size::i64Bit, GetReg(Node), ARMEmitter::Reg::r0, ARMEmitter::Reg::r1, ARMEmitter::ShiftType::LSL, 12);
#endif
}

DEF_OP(RDRAND) {
  auto Op = IROp->C<IR::IROp_RDRAND>();

  mrs(GetReg(Node), Op->GetReseeded ? ARMEmitter::SystemRegister::RNDRRS : ARMEmitter::SystemRegister::RNDR);
}

DEF_OP(Yield) {
  yield();
}

DEF_OP(SpinPause) {
  auto Op = IROp->C<IR::IROp_SpinPause>();
  // An x86 PAUSE in a spin loop, which a thread runs while it waits for another one. While the spin is young it is a
  // yield, as a lone PAUSE is, so a handoff that comes within microseconds is seen as soon as before. Once the spin has
  // gone on for SpinTicks, each PAUSE loads the byte the loop reads next with an exclusive load and waits for an event
  // (WFE), unless the byte changed since the last look: another core's store to it, the event stream or an interrupt
  // ends the wait, and the loop reads the memory again as it would have. A thread that waits for a whole frame (Feral's
  // GL ring) then leaves its core in a low-power state instead of spinning at full speed. A PAUSE more than GapTicks
  // after the last one starts a new spin.
  // Once the byte has stayed the same for SleepTicks, a PAUSE sleeps on the host instead (Pointers.SpinPauseSleep, 50
  // to 100 microseconds): a thread in WFE still runs as far as the scheduler knows, and the event stream ends each wait
  // within microseconds, so a thread that waited for a whole frame kept its core all the same (Tomb Raider's main
  // thread, 89-99% of a core with the WFE alone). Two threads that hand a turn back and forth make one long spin each,
  // their PAUSEs microseconds apart, but the byte they watch changes at every turn: they never sleep. The way back
  // from a sleep to the next PAUSE is not a gap that starts a new spin, up to AfterSleepTicks: under qemu it took 20 to
  // 44 microseconds after one sleep in twenty, more than GapTicks, and each such sleep was then followed by 220
  // microseconds of spinning. A byte that changed during the sleep ends the spin, so a wait that starts right after it
  // is a new spin.
  const uint64_t Frequency = FEXCore::Utils::SpinWaitLock::CycleCounterFrequency;
  const uint64_t GapTicks = std::max<uint64_t>(1, Frequency / 200000); // 5 microseconds
  const uint64_t SpinTicks = std::max<uint64_t>(1, Frequency / 50000); // 20 microseconds
  const uint64_t SleepTicks = std::max<uint64_t>(1, Frequency / 5000); // 200 microseconds
  const uint64_t AfterSleepTicks = std::max<uint64_t>(1, Frequency / 10000); // 100 microseconds
  ARMEmitter::ForwardLabel Gap;
  ARMEmitter::BackwardLabel SameSpin;
  ARMEmitter::ForwardLabel NewSpin;
  ARMEmitter::ForwardLabel Young;
  ARMEmitter::ForwardLabel Sleep;
  ARMEmitter::ForwardLabel Changed;
  ARMEmitter::ForwardLabel Done;

  mrs(TMP1, ARMEmitter::SystemRegister::CNTVCT_EL0);
  ldr(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseLastTick));
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseLastTick));
  sub(ARMEmitter::Size::i64Bit, TMP2, TMP1, TMP2);
  LoadConstant(ARMEmitter::Size::i64Bit, TMP3, GapTicks);
  cmp(ARMEmitter::Size::i64Bit, TMP2, TMP3);
  (void)b(ARMEmitter::Condition::CC_HI, &Gap);
  (void)Bind(&SameSpin);
  ldr(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpinStart));
  sub(ARMEmitter::Size::i64Bit, TMP2, TMP1, TMP2);
  LoadConstant(ARMEmitter::Size::i64Bit, TMP3, SpinTicks);
  cmp(ARMEmitter::Size::i64Bit, TMP2, TMP3);
  (void)b(ARMEmitter::Condition::CC_LO, &Young);

  // A long spin: watch the byte.
  auto Memory = TranslateGuestAddress(GetReg(Op->Addr), TMP3, TMP4);
  ldaxr(ARMEmitter::SubRegSize::i8Bit, TMP2, Memory);
  ldr(TMP3, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseWatched));
  str(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseWatched));
  cmp(ARMEmitter::Size::i64Bit, TMP3, TMP2);
  (void)b(ARMEmitter::Condition::CC_NE, &Changed);
  ldr(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseUnchangedSince));
  sub(ARMEmitter::Size::i64Bit, TMP2, TMP1, TMP2);
  LoadConstant(ARMEmitter::Size::i64Bit, TMP3, SleepTicks);
  cmp(ARMEmitter::Size::i64Bit, TMP2, TMP3);
  (void)b(ARMEmitter::Condition::CC_HS, &Sleep);
  wfe();
  clrex();
  (void)b(&Done);

  (void)Bind(&Changed);
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseUnchangedSince));
  clrex();
  (void)b(&Done);

  // The byte has stayed the same for SleepTicks: sleep.
  (void)Bind(&Sleep);
  clrex();
  PushDynamicRegs(TMP1);
  SpillStaticRegs(TMP1);
  mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, STATE.R());
  ldr(ARMEmitter::XReg::x1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.SpinPauseSleep));
  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    GenerateIndirectRuntimeCall<void, void*>(ARMEmitter::Reg::r1);
  } else {
    blr(ARMEmitter::Reg::r1);
  }
  FillStaticRegs();
  PopDynamicRegs();
  // The byte changed while the thread slept: the spin is about to end, and its way out is no way back from a sleep.
  auto Again = TranslateGuestAddress(GetReg(Op->Addr), TMP3, TMP4);
  ldrb(TMP2.R(), Again.X(), 0);
  ldr(TMP3, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseWatched));
  cmp(ARMEmitter::Size::i64Bit, TMP3, TMP2);
  (void)b(ARMEmitter::Condition::CC_EQ, &Done);
  mrs(TMP1, ARMEmitter::SystemRegister::CNTVCT_EL0);
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseUnchangedSince));
  str(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseWatched));
  str(ARMEmitter::XReg::zr, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSleptAt));
  (void)b(&Done);

  // A gap since the last PAUSE (TMP2): a new spin, unless the last PAUSE slept and the gap is within AfterSleepTicks.
  (void)Bind(&Gap);
  sub(ARMEmitter::Size::i64Bit, TMP3, TMP1, TMP2);
  ldr(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSleptAt));
  cmp(ARMEmitter::Size::i64Bit, TMP3, TMP4);
  (void)b(ARMEmitter::Condition::CC_NE, &NewSpin);
  LoadConstant(ARMEmitter::Size::i64Bit, TMP3, AfterSleepTicks);
  cmp(ARMEmitter::Size::i64Bit, TMP2, TMP3);
  (void)b(ARMEmitter::Condition::CC_LS, &SameSpin);

  (void)Bind(&NewSpin);
  // The spin that ended at the last PAUSE (this one less the gap, TMP2) is counted; every 16 begun, the counts go to
  // the host's (Pointers.SpinPauseCount), which reports how many spins a second and how long they last.
  sub(ARMEmitter::Size::i64Bit, TMP3, TMP1, TMP2);
  ldr(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpinStart));
  sub(ARMEmitter::Size::i64Bit, TMP3, TMP3, TMP4);
  ldr(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpinTicks));
  add(ARMEmitter::Size::i64Bit, TMP4, TMP4, TMP3);
  str(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpinTicks));
  ldr(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpins));
  add(ARMEmitter::Size::i64Bit, TMP4, TMP4, 1);
  str(TMP4, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpins));
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseSpinStart));
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, PauseUnchangedSince));
  and_(ARMEmitter::Size::i64Bit, TMP4, TMP4, 15);
  (void)cbnz(ARMEmitter::Size::i64Bit, TMP4, &Young);
  PushDynamicRegs(TMP1);
  SpillStaticRegs(TMP1);
  mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, STATE.R());
  ldr(ARMEmitter::XReg::x1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.SpinPauseCount));
  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    GenerateIndirectRuntimeCall<void, void*>(ARMEmitter::Reg::r1);
  } else {
    blr(ARMEmitter::Reg::r1);
  }
  FillStaticRegs();
  PopDynamicRegs();
  (void)Bind(&Young);
  yield();
  (void)Bind(&Done);
}

DEF_OP(MonoBackpatcherWrite) {
  auto Op = IROp->C<IR::IROp_MonoBackpatcherWrite>();

  mov(ARMEmitter::Size::i64Bit, TMP3, GetReg(Op->Addr));
  mov(ARMEmitter::Size::i64Bit, TMP4, GetReg(Op->Value));

  PushDynamicRegs(TMP1);
  SpillStaticRegs(TMP1);

  mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r0, STATE.R());
  mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r1, IR::OpSizeToSize(Op->Size));

  if (!TMP_ABIARGS) {
    mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r2, TMP3);
    mov(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::r3, TMP4);
  }

#ifdef ARCHITECTURE_arm64ec
  ldr(TMP2, ARMEmitter::XReg::x18, TEB_CPU_AREA_OFFSET);
  LoadConstant(ARMEmitter::Size::i32Bit, TMP1, 1);
  strb(TMP1.W(), TMP2, CPU_AREA_IN_SYSCALL_CALLBACK_OFFSET);
#endif

  ldr(ARMEmitter::XReg::x4, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite));
  if (!CTX->Config.DisableVixlIndirectCalls) [[unlikely]] {
    GenerateIndirectRuntimeCall<void, void*, uint8_t, uint64_t, uint64_t>(ARMEmitter::Reg::r4);
  } else {
    blr(ARMEmitter::Reg::r4);
  }

#ifdef ARCHITECTURE_arm64ec
  ldr(TMP2, ARMEmitter::XReg::x18, TEB_CPU_AREA_OFFSET);
  strb(ARMEmitter::WReg::zr, TMP2, CPU_AREA_IN_SYSCALL_CALLBACK_OFFSET);
#endif

  FillStaticRegs();
  PopDynamicRegs();
}

} // namespace FEXCore::CPU
