// phx::Engine on top of Dynarmic's A64 JIT (x86_64 host).
//
// This is the bring-up engine: it favours correctness over speed.  Guest
// memory is identity mapped (DESIGN.md invariant 1), so every access goes
// through the host address space helpers in host/src/memory.cpp, which
// validate the range against the guest VMA map before touching it.  A range
// that is not mapped is reported to host/src/cpu.cpp as Stop::MemoryFault
// (which then tries AddressSpace::HandleFault and retries the instruction).
//
// Contract with host/src/cpu.cpp (see cpu.cpp:RunGuestThread):
//   * Stop::Svc        -> thread.cpu.pc still points at the SVC instruction;
//                         result.immediate is the SVC immediate (0 = syscall,
//                         3 = hostcall).  cpu.cpp advances pc by 4 itself.
//   * Stop::MemoryFault-> result.address is the faulting byte address and pc
//                         is the faulting instruction, so the host can repair
//                         the mapping and retry.
//   * Stop::Yield      -> block budget exhausted (or a cache/interrupt halt).
//
// Relevant Dynarmic behaviour this file relies on (Dynarmic a41c3802):
//   * CallSVC is invoked after the translator already stored pc+4 into
//     jit_state.pc (frontend/A64/translate/impl/a64_exception_generating.cpp),
//     so the SVC address has to be recovered (see SvcAddress()).
//   * With check_halt_on_memory_access = true, Dynarmic emits a check after
//     every data access and, when HaltReason::MemoryAbort is set, restores
//     jit_state.pc to the faulting instruction before returning to the host
//     (backend/x64/a64_emit_x64_memory.cpp: EmitCheckMemoryAbort).
//   * GetTicksRemaining() returning N makes the dispatcher return to the host
//     after roughly N instructions (backend/x64/block_of_code.cpp).
//   * halt_reason is cleared atomically when Run() returns, so a JIT object is
//     reusable across calls and never has to be rebuilt.

#include "phx/engine.h"

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/halt_reason.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <vector>

#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "vmm_internal.h"

namespace phx {
namespace {

using Dynarmic::HaltReason;
using Dynarmic::A64::Exception;
using Dynarmic::A64::VAddr;
using Dynarmic::A64::Vector;

// Halt reasons reserved for this engine.  MemoryAbort is Dynarmic's own and is
// used for data faults; the rest are ours.
constexpr HaltReason kHaltSvc = HaltReason::UserDefined1;
constexpr HaltReason kHaltInterrupt = HaltReason::UserDefined2;
constexpr HaltReason kHaltException = HaltReason::UserDefined3;

// The arm64 SVC encoding, used to recover the SVC address after Dynarmic has
// already advanced pc (see the file comment).
constexpr uint32_t kSvcMask = 0xFFE0'001F;
constexpr uint32_t kSvcPattern = 0xD400'0001;

// Dynarmic calls GetTicksRemaining() once per Run() to seed the cycle counter.
// A value that does not fit in the cached dispatcher word is fine; 20000 is
// what host/src/cpu.cpp asks for.
constexpr uint64_t kDefaultBudget = 20000;

// Every guest thread is a separate Dynarmic "processor" for the exclusive
// monitor (LDXR/STXR).  The monitor is process wide and outlives the engines.
constexpr size_t kMaxProcessors = 64;

Dynarmic::ExclusiveMonitor& GlobalMonitor() {
  static Dynarmic::ExclusiveMonitor monitor(kMaxProcessors);
  return monitor;
}

size_t AllocateProcessorId() {
  static std::atomic<size_t> next{0};
  // Wrap instead of overflowing: a recycled id only loses exclusivity for a
  // thread that is long gone.
  return next.fetch_add(1) % kMaxProcessors;
}

// Diagnostics are opt in: PHX_DYNARMIC_DEBUG prints stop/fault/exception
// events, PHX_DYNARMIC_TRACE additionally traces every memory access (very
// noisy, one line per load/store).
bool DebugEnabled() {
  static const bool enabled = std::getenv("PHX_DYNARMIC_DEBUG") != nullptr;
  return enabled;
}

bool TraceEnabled() {
  static const bool enabled = std::getenv("PHX_DYNARMIC_TRACE") != nullptr;
  return enabled;
}

class DynarmicEngine final : public Engine, private Dynarmic::A64::UserCallbacks {
 public:
  explicit DynarmicEngine(GuestThread& thread);
  ~DynarmicEngine() override;

  EngineResult Run(GuestThread& thread, uint32_t block_budget) override;
  void Invalidate(uint64_t addr, uint64_t size) override;
  void Interrupt() override;
  void ClearInterrupt() override;
  const char* Name() const override { return "dynarmic"; }

  DynarmicEngine(const DynarmicEngine&) = delete;
  DynarmicEngine& operator=(const DynarmicEngine&) = delete;

 private:
  // --- Dynarmic::A64::UserCallbacks ---------------------------------------
  std::optional<uint32_t> MemoryReadCode(VAddr vaddr) override;
  uint8_t MemoryRead8(VAddr vaddr) override;
  uint16_t MemoryRead16(VAddr vaddr) override;
  uint32_t MemoryRead32(VAddr vaddr) override;
  uint64_t MemoryRead64(VAddr vaddr) override;
  Vector MemoryRead128(VAddr vaddr) override;
  void MemoryWrite8(VAddr vaddr, uint8_t value) override;
  void MemoryWrite16(VAddr vaddr, uint16_t value) override;
  void MemoryWrite32(VAddr vaddr, uint32_t value) override;
  void MemoryWrite64(VAddr vaddr, uint64_t value) override;
  void MemoryWrite128(VAddr vaddr, Vector value) override;
  bool MemoryWriteExclusive8(VAddr vaddr, uint8_t value, uint8_t expected) override;
  bool MemoryWriteExclusive16(VAddr vaddr, uint16_t value, uint16_t expected) override;
  bool MemoryWriteExclusive32(VAddr vaddr, uint32_t value, uint32_t expected) override;
  bool MemoryWriteExclusive64(VAddr vaddr, uint64_t value, uint64_t expected) override;
  bool MemoryWriteExclusive128(VAddr vaddr, Vector value, Vector expected) override;
  void InterpreterFallback(VAddr pc, size_t num_instructions) override;
  void CallSVC(uint32_t swi) override;
  void ExceptionRaised(VAddr pc, Exception exception) override;
  void DataCacheOperationRaised(Dynarmic::A64::DataCacheOperation op, VAddr value) override;
  void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, VAddr value) override;
  void AddTicks(uint64_t ticks) override;
  uint64_t GetTicksRemaining() override;
  uint64_t GetCNTPCT() override;

  // --- helpers ------------------------------------------------------------
  template <typename T>
  bool ReadGuest(VAddr vaddr, T* out);
  template <typename T>
  void WriteGuest(VAddr vaddr, T value);
  template <typename T>
  bool WriteGuestExclusive(VAddr vaddr, T value, T expected);
  void RaiseMemoryFault(VAddr vaddr);
  void LoadState(CpuContext& cpu);
  void SaveState(CpuContext& cpu);

  GuestThread& thread_;
  uint64_t tpidrro_el0_ = 0;  // address is handed to Dynarmic, must stay put
  size_t processor_id_ = 0;
  Dynarmic::A64::Jit jit_;

  // Per-Run bookkeeping, read by the callbacks.
  uint64_t ticks_remaining_ = 0;
  uint64_t ticks_used_ = 0;
  uint64_t fault_address_ = 0;
  uint64_t exception_pc_ = 0;
  Exception exception_kind_ = Exception::UnallocatedEncoding;
  uint32_t svc_immediate_ = 0;
  uint64_t svc_pc_ = 0;
  bool interrupted_ = false;
};

// ---------------------------------------------------------------------------
// Construction

DynarmicEngine::DynarmicEngine(GuestThread& thread)
    : thread_(thread),
      processor_id_(AllocateProcessorId()),
      jit_([this] {
        Dynarmic::A64::UserConfig config{};
        config.callbacks = this;
        config.processor_id = processor_id_;
        config.global_monitor = &GlobalMonitor();

        // No fastmem and no page table for now: every access takes the
        // callback path, which can validate the address and raise a fault.
        config.fastmem_pointer = std::nullopt;
        config.page_table = nullptr;
        config.check_halt_on_memory_access = true;

        // TPIDR_EL0 is TLS on arm64 Linux; bionic and the guest linker read it
        // constantly.  Dynarmic reads/writes the pointee, so point it at the
        // saved context.  GuestThread outlives this engine.
        config.tpidr_el0 = &thread_.cpu.tpidr;

        // Timing: let the dispatcher account cycles so that a Run() returns
        // after roughly block_budget instructions.
        config.enable_cycle_counting = true;
        config.wall_clock_cntpct = false;
        config.cntfrq_el0 = 1000000000;  // 1 GHz virtual counter

        config.ctr_el0 = 0x8444c004;
        config.dczid_el0 = 0x14;
        config.hook_data_cache_operations = true;
        config.hook_isb = false;
        config.hook_hint_instructions = false;
        config.define_unpredictable_behaviour = true;
        config.unsafe_optimizations = false;
        config.code_cache_size = 128ull * 1024 * 1024;
        return config;
      }()) {}

DynarmicEngine::~DynarmicEngine() = default;

// ---------------------------------------------------------------------------
// Memory

void DynarmicEngine::RaiseMemoryFault(VAddr vaddr) {
  fault_address_ = vmm::Untag(vaddr);
  if (DebugEnabled()) {
    std::fprintf(stderr, "[dbg] fault vaddr=0x%llx jit_pc=0x%llx\n",
                 static_cast<unsigned long long>(fault_address_),
                 static_cast<unsigned long long>(jit_.GetPC()));
  }
  // With check_halt_on_memory_access Dynarmic checks this after the access and
  // rewinds jit_state.pc to the faulting instruction, so the host can repair
  // the mapping and resume.
  jit_.HaltExecution(HaltReason::MemoryAbort);
}

template <typename T>
bool DynarmicEngine::ReadGuest(VAddr vaddr, T* out) {
  *out = T{};
  if (TraceEnabled()) {
    std::fprintf(stderr, "[dbg] read%zu 0x%llx pc=0x%llx\n", sizeof(T),
                 static_cast<unsigned long long>(vaddr),
                 static_cast<unsigned long long>(jit_.GetPC()));
  }
  if (!vmm::GuestRead(vaddr, out, sizeof(T))) {
    RaiseMemoryFault(vaddr);
    return false;
  }
  return true;
}

template <typename T>
void DynarmicEngine::WriteGuest(VAddr vaddr, T value) {
  if (!vmm::GuestWrite(vaddr, &value, sizeof(T))) RaiseMemoryFault(vaddr);
}

template <typename T>
bool DynarmicEngine::WriteGuestExclusive(VAddr vaddr, T value, T expected) {
  // The exclusive monitor already told Dynarmic that this processor still
  // holds the reservation; all that is left is the value check (and the
  // access validation) that a real STXR performs.
  T current{};
  if (!vmm::GuestRead(vaddr, &current, sizeof(T))) {
    RaiseMemoryFault(vaddr);
    return false;
  }
  if (std::memcmp(&current, &expected, sizeof(T)) != 0) return false;
  if (!vmm::GuestWrite(vaddr, &value, sizeof(T))) {
    RaiseMemoryFault(vaddr);
    return false;
  }
  return true;
}

std::optional<uint32_t> DynarmicEngine::MemoryReadCode(VAddr vaddr) {
  const uint64_t pc = vmm::Untag(vaddr);
  // arm64 instruction fetch is aligned to 4 bytes by definition; Dynarmic
  // guarantees it asks for aligned addresses.
  if (TraceEnabled()) {
    std::fprintf(stderr, "[dbg] fetch 0x%llx\n", static_cast<unsigned long long>(pc));
  }
  if (!vmm::Check(pc, sizeof(uint32_t), abi::PROT_READ_ | abi::PROT_EXEC_)) {
    if (DebugEnabled()) {
      std::fprintf(stderr, "[dbg] fetch-fault 0x%llx read=%d exec=%d anymapped=%d\n",
                   static_cast<unsigned long long>(pc),
                   static_cast<int>(vmm::Check(pc, 4, abi::PROT_READ_)),
                   static_cast<int>(vmm::Check(pc, 4, abi::PROT_EXEC_)),
                   static_cast<int>(phx::AddressSpace::Get().AnyMapped(pc, 4)));
    }
    // Signal a fetch fault.  Dynarmic turns a nullopt here into
    // ExceptionRaised(pc, NoExecuteFault) at translation time, which
    // ExceptionRaised() below forwards as Stop::MemoryFault.
    RaiseMemoryFault(pc);
    return std::nullopt;
  }
  uint32_t instruction = 0;
  std::memcpy(&instruction, reinterpret_cast<const void*>(pc), sizeof instruction);
  return instruction;
}

// Data accesses may be unaligned, so every callback is one fixed-width memcpy.
uint8_t DynarmicEngine::MemoryRead8(VAddr vaddr) {
  uint8_t value = 0;
  ReadGuest(vaddr, &value);
  return value;
}

uint16_t DynarmicEngine::MemoryRead16(VAddr vaddr) {
  uint16_t value = 0;
  ReadGuest(vaddr, &value);
  return value;
}

uint32_t DynarmicEngine::MemoryRead32(VAddr vaddr) {
  uint32_t value = 0;
  ReadGuest(vaddr, &value);
  return value;
}

uint64_t DynarmicEngine::MemoryRead64(VAddr vaddr) {
  uint64_t value = 0;
  ReadGuest(vaddr, &value);
  return value;
}

Vector DynarmicEngine::MemoryRead128(VAddr vaddr) {
  Vector value{};
  ReadGuest(vaddr, &value);
  return value;
}

void DynarmicEngine::MemoryWrite8(VAddr vaddr, uint8_t value) { WriteGuest(vaddr, value); }
void DynarmicEngine::MemoryWrite16(VAddr vaddr, uint16_t value) { WriteGuest(vaddr, value); }
void DynarmicEngine::MemoryWrite32(VAddr vaddr, uint32_t value) { WriteGuest(vaddr, value); }
void DynarmicEngine::MemoryWrite64(VAddr vaddr, uint64_t value) { WriteGuest(vaddr, value); }
void DynarmicEngine::MemoryWrite128(VAddr vaddr, Vector value) { WriteGuest(vaddr, value); }

bool DynarmicEngine::MemoryWriteExclusive8(VAddr vaddr, uint8_t value, uint8_t expected) {
  return WriteGuestExclusive(vaddr, value, expected);
}
bool DynarmicEngine::MemoryWriteExclusive16(VAddr vaddr, uint16_t value, uint16_t expected) {
  return WriteGuestExclusive(vaddr, value, expected);
}
bool DynarmicEngine::MemoryWriteExclusive32(VAddr vaddr, uint32_t value, uint32_t expected) {
  return WriteGuestExclusive(vaddr, value, expected);
}
bool DynarmicEngine::MemoryWriteExclusive64(VAddr vaddr, uint64_t value, uint64_t expected) {
  return WriteGuestExclusive(vaddr, value, expected);
}
bool DynarmicEngine::MemoryWriteExclusive128(VAddr vaddr, Vector value, Vector expected) {
  return WriteGuestExclusive(vaddr, value, expected);
}

// ---------------------------------------------------------------------------
// Stops

void DynarmicEngine::CallSVC(uint32_t swi) {
  svc_immediate_ = swi;
  svc_pc_ = jit_.GetPC();
  // Dynarmic stores pc+4 before calling us (the IR does SetPC(pc+4) then
  // CallSupervisor).  Verify against the encoded instruction so a translator
  // that optimised the SetPC away is handled too.
  const uint64_t candidate = svc_pc_ >= 4 ? svc_pc_ - 4 : 0;
  uint32_t word = 0;
  if (candidate && vmm::Check(candidate, sizeof(uint32_t), abi::PROT_READ_ | abi::PROT_EXEC_)) {
    std::memcpy(&word, reinterpret_cast<const void*>(candidate), sizeof word);
    if ((word & kSvcMask) == kSvcPattern && ((word >> 5) & 0xFFFF) == (swi & 0xFFFF)) svc_pc_ = candidate;
  }
  jit_.HaltExecution(kHaltSvc);
}

void DynarmicEngine::ExceptionRaised(VAddr pc, Exception exception) {
  if (DebugEnabled()) {
    std::fprintf(stderr, "[dbg] exception pc=0x%llx kind=%d jit_pc=0x%llx\n",
                 static_cast<unsigned long long>(pc), static_cast<int>(exception),
                 static_cast<unsigned long long>(jit_.GetPC()));
  }
  exception_pc_ = vmm::Untag(pc);
  exception_kind_ = exception;
  // NoExecuteFault means MemoryReadCode refused the fetch; both it and the
  // data-fault path surface as MemoryFault because that is what the host can
  // repair (HandleFault) or report.
  jit_.HaltExecution(exception == Exception::NoExecuteFault ? HaltReason::MemoryAbort : kHaltException);
}

void DynarmicEngine::InterpreterFallback(VAddr pc, size_t num_instructions) {
  // Should not happen with the default optimisation flags, but if it does the
  // honest answer is "we cannot execute this": stop with Undefined.
  std::fprintf(stderr, "[phx] dynarmic: interpreter fallback at 0x%llx (%zu instructions)\n",
               static_cast<unsigned long long>(pc), num_instructions);
  exception_pc_ = vmm::Untag(pc);
  exception_kind_ = Exception::UnallocatedEncoding;
  jit_.HaltExecution(kHaltException);
}

void DynarmicEngine::DataCacheOperationRaised(Dynarmic::A64::DataCacheOperation op, VAddr value) {
  if (op == Dynarmic::A64::DataCacheOperation::ZeroByVA) {
    // DC ZVA: zero one DCZID block (64 bytes with dczid_el0 = 0x14).
    const uint64_t base = vmm::Untag(value) & ~static_cast<uint64_t>(63);
    const Vector zero{};
    for (uint64_t offset = 0; offset < 64; offset += sizeof(Vector)) WriteGuest(base + offset, zero);
  }
  // Clean/invalidate by VA is a no-op for a translator with a coherent view.
}

void DynarmicEngine::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, VAddr value) {
  if (op == Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU) {
    const uint64_t base = vmm::Untag(value) & ~static_cast<uint64_t>(63);
    Invalidate(base, 64);
  } else {
    jit_.ClearCache();
  }
}

// ---------------------------------------------------------------------------
// Ticks

void DynarmicEngine::AddTicks(uint64_t ticks) { ticks_used_ += ticks; }

uint64_t DynarmicEngine::GetTicksRemaining() {
  // Called once per Run() entry (and again by UpdateTicks, which never
  // happens on this path).  The dispatcher returns to the host once the
  // counter drops to zero, which is exactly the block budget.
  return ticks_remaining_;
}

uint64_t DynarmicEngine::GetCNTPCT() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
}

// ---------------------------------------------------------------------------
// State transfer

void DynarmicEngine::LoadState(CpuContext& cpu) {
  std::array<uint64_t, 31> regs{};
  std::memcpy(regs.data(), cpu.x, sizeof(cpu.x));
  jit_.SetRegisters(regs);
  jit_.SetSP(cpu.sp);
  jit_.SetPC(cpu.pc);
  // Dynarmic's PSTATE carries NZCV in bits 31..28, same as arm64.
  jit_.SetPstate(cpu.pstate & 0xF000'0000u);
  jit_.SetFpcr(cpu.fpcr);
  jit_.SetFpsr(cpu.fpsr);
  // phx::Vec128 and Dynarmic::A64::Vector are both {lo, hi}; copy field-wise
  // so no layout assumption beyond that is made.
  static_assert(sizeof(Vector) == sizeof(cpu.v[0]), "Vec128 must match Dynarmic's Vector");
  std::array<Vector, 32> vectors{};
  for (size_t i = 0; i < vectors.size(); ++i) vectors[i] = Vector{cpu.v[i].lo, cpu.v[i].hi};
  jit_.SetVectors(vectors);
}

void DynarmicEngine::SaveState(CpuContext& cpu) {
  const std::array<uint64_t, 31> regs = jit_.GetRegisters();
  std::memcpy(cpu.x, regs.data(), sizeof(cpu.x));
  cpu.sp = jit_.GetSP();
  cpu.pc = jit_.GetPC();
  cpu.pstate = (cpu.pstate & 0x0FFF'FFFFu) | (jit_.GetPstate() & 0xF000'0000u);
  cpu.fpcr = jit_.GetFpcr();
  cpu.fpsr = jit_.GetFpsr();
  const std::array<Vector, 32> vectors = jit_.GetVectors();
  for (size_t i = 0; i < vectors.size(); ++i) cpu.v[i] = Vec128{vectors[i][0], vectors[i][1]};
  // TPIDR_EL0 is written through the config pointer straight into cpu.tpidr.
}

// ---------------------------------------------------------------------------
// Run

EngineResult DynarmicEngine::Run(GuestThread& thread, uint32_t block_budget) {
  // Clear the per-run records before any callback can see them.
  fault_address_ = 0;
  exception_pc_ = 0;
  exception_kind_ = Exception::UnallocatedEncoding;
  svc_immediate_ = 0;
  svc_pc_ = 0;
  ticks_used_ = 0;
  ticks_remaining_ = block_budget ? block_budget : kDefaultBudget;
  interrupted_ = false;

  CpuContext& cpu = thread.cpu;
  LoadState(cpu);

  HaltReason reason = jit_.Run();
  // A cache flush in the middle of a run is not a guest-visible stop: the
  // dispatcher just needs to be re-entered.  Every other reason terminates.
  while (reason == HaltReason::CacheInvalidation) reason = jit_.Run();

  SaveState(cpu);
  if (DebugEnabled()) {
    std::fprintf(stderr, "[dbg] run halt=0x%x pc=0x%llx fencexc=%d fa=0x%llx ea=0x%llx ticks=%llu\n",
                 static_cast<unsigned>(reason), static_cast<unsigned long long>(cpu.pc),
                 static_cast<int>(exception_kind_), static_cast<unsigned long long>(fault_address_),
                 static_cast<unsigned long long>(exception_pc_),
                 static_cast<unsigned long long>(ticks_used_));
  }

  EngineResult result;
  if (Dynarmic::Has(reason, HaltReason::MemoryAbort)) {
    result.reason = Stop::MemoryFault;
    // A data fault rewinds pc for us; a fetch fault reported by
    // ExceptionRaised carries the faulting instruction address.
    if (exception_kind_ == Exception::NoExecuteFault && exception_pc_ != 0) {
      cpu.pc = exception_pc_;
      result.address = exception_pc_;
    } else {
      result.address = fault_address_;
    }
    return result;
  }

  if (Dynarmic::Has(reason, kHaltSvc)) {
    result.reason = Stop::Svc;
    result.immediate = svc_immediate_;
    cpu.pc = svc_pc_;  // cpu.cpp adds 4 and dispatches the syscall/hostcall
    result.address = svc_pc_;
    return result;
  }

  if (Dynarmic::Has(reason, kHaltException)) {
    if (exception_kind_ == Exception::Breakpoint) {
      result.reason = Stop::Breakpoint;
    } else {
      result.reason = Stop::Undefined;
    }
    if (exception_pc_ != 0) cpu.pc = exception_pc_;
    result.address = exception_pc_;
    result.immediate = static_cast<uint32_t>(exception_kind_);
    return result;
  }

  // Interrupt() uses UserDefined2; like the budget running out it is just a
  // yield, the host loop re-enters us.
  if (Dynarmic::Has(reason, kHaltInterrupt)) interrupted_ = true;

  result.reason = Stop::Yield;
  result.immediate = static_cast<uint32_t>(std::min<uint64_t>(ticks_used_, 0xFFFF'FFFFull));
  return result;
}

// ---------------------------------------------------------------------------
// Control

void DynarmicEngine::Invalidate(uint64_t addr, uint64_t size) {
  if (size == 0) return;
  // InvalidateCacheRange is designed to be called from anywhere; it records
  // the range and halts so the dispatcher drops the blocks on the way out.
  const uint64_t end = addr + size;
  if (end < addr) {
    jit_.ClearCache();
    return;
  }
  jit_.InvalidateCacheRange(addr, size);
}

void DynarmicEngine::Interrupt() {
  interrupted_ = true;
  jit_.HaltExecution(kHaltInterrupt);
}

void DynarmicEngine::ClearInterrupt() {
  interrupted_ = false;
  jit_.ClearHalt(kHaltInterrupt);
}

}  // namespace

std::unique_ptr<Engine> CreateDynarmicEngine(GuestThread& thread) {
  return std::make_unique<DynarmicEngine>(thread);
}

}  // namespace phx
