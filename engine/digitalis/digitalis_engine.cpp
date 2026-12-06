// phx::Engine backed by Digitalis's Berberis lite translator.
//
// The engine below is a thin adapter: axrb::digitalis::run() already speaks in
// guest registers and stop reasons, so this file only translates between
// phx::CpuContext / phx::Stop and axrb::digitalis::Registers / its Stop enum,
// and wires the memory callbacks to the host address space.
//
// Two contracts differ from the Windows adapter and are worth stating:
//
//   * An SVC leaves the pc ON the svc instruction.  phx::RunGuestThread()
//     (host/src/cpu.cpp) computes next_pc = thread.cpu.pc + 4 itself, so the
//     engine must not pre-advance; axrb's driver used to add 4 here.
//   * Signed integer syscall results are already returned in x0 by the host
//     layer, so the engine passes x0 through untouched.
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include "digitalis.h"
#include "phx/engine.h"
#include "phx/runtime.h"

namespace phx {
namespace {

using axrb::digitalis::Callbacks;
using axrb::digitalis::Registers;
using axrb::digitalis::Result;

// ---------------------------------------------------------------------------
// Memory callbacks.
//
// Guest memory is identity mapped (DESIGN.md invariant 1), so a valid guest
// address is a valid host address and the copy needs no translation.  An
// invalid one faults: inside the interpreter the engine's SIGSEGV handler
// turns that into Stop::MemoryFault through FaultyLoad/FaultyStore, which is
// exactly the semantics the interpreter expects, so no extra validation is
// done on these paths.

bool ReadBytes(void*, uint64_t address, void* out, size_t bytes) {
  if (!bytes) return true;
  std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
  return true;
}

bool WriteBytes(void*, uint64_t address, const void* data, size_t bytes) {
  if (!bytes) return true;
  std::memcpy(reinterpret_cast<void*>(address), data, bytes);
  return true;
}

// Code fetch happens once per translated region, so paying for the address
// space lookup here keeps the common path (already-mapped pages) free of it
// while still populating a lazily-backed file mapping before we read it.
bool FetchBytes(void*, uint64_t address, void* out, size_t bytes) {
  if (!bytes) return true;
  AddressSpace::Get().HandleFault(address, /*write=*/false, /*execute=*/true);
  std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
  return true;
}

// Called from the engine's SIGSEGV handler, i.e. while generated code is
// running.  A true result makes the handler return and the instruction retry
// natively, which is what a first-touch commit needs.
bool Faulted(void*, uint64_t address, bool write) {
  return AddressSpace::Get().HandleFault(address, write, /*execute=*/false);
}

// ---------------------------------------------------------------------------

class DigitalisEngine final : public Engine {
 public:
  explicit DigitalisEngine(GuestThread& thread) : thread_(&thread) {}
  ~DigitalisEngine() override {
    if (engine_) axrb::digitalis::destroy(engine_);
  }

  bool Create() {
    Callbacks callbacks{};
    callbacks.opaque = this;
    callbacks.read = &ReadBytes;
    callbacks.write = &WriteBytes;
    callbacks.fetch = &FetchBytes;
    callbacks.fault = &Faulted;
    callbacks.invalidate = &InvalidateThunk;
    // No `syscall` fast path: a syscall must reach the host layer, which owns
    // errno mapping and the guest-visible side effects.  Leaving it null makes
    // every SVC exit to the caller instead.
    callbacks.syscall = nullptr;
    try {
      engine_ = axrb::digitalis::create(callbacks);
    } catch (const std::exception& error) {
      std::fprintf(stderr, "[phx] digitalis: engine creation failed: %s\n", error.what());
      return false;
    }
    return engine_ != nullptr;
  }

  EngineResult Run(GuestThread& thread, uint32_t block_budget) override {
    thread_ = &thread;
    ToRegisters(thread.cpu, registers_);
    if (std::getenv("PHX_DBG_FAULT"))
      std::fprintf(stderr, "[dbg] run cpu.pc=%llx regs.pc=%llx sp=%llx\n",
                   (unsigned long long)thread.cpu.pc, (unsigned long long)registers_.pc,
                   (unsigned long long)registers_.sp);
    Result result = axrb::digitalis::run(engine_, &registers_, block_budget);
    FromRegisters(registers_, thread.cpu);
    EngineResult out;
    switch (result.reason) {
      case axrb::digitalis::Stop::Yield: out.reason = Stop::Yield; break;
      case axrb::digitalis::Stop::Svc: out.reason = Stop::Svc; break;
      case axrb::digitalis::Stop::MemoryFault: out.reason = Stop::MemoryFault; break;
      case axrb::digitalis::Stop::Undefined: out.reason = Stop::Undefined; break;
      case axrb::digitalis::Stop::Breakpoint: out.reason = Stop::Breakpoint; break;
    }
    out.immediate = result.immediate;
    out.address = result.address;
    return out;
  }

  void Invalidate(uint64_t addr, uint64_t size) override {
    if (engine_) axrb::digitalis::invalidate_cache(engine_, addr, size);
  }

  void Interrupt() override {
    if (!engine_) return;
    // The engine only observes `interrupted` when it returns to the
    // dispatcher, so also collapse the loop budget: a run that is executing a
    // long chained region then stops at its next block boundary instead of at
    // the end of the budget.
    axrb::digitalis::interrupt(engine_);
  }

  void ClearInterrupt() override {
    if (engine_) axrb::digitalis::clear_interrupt(engine_);
  }

  const char* Name() const override { return "digitalis"; }

  uint64_t TranslatedBlocks() const { return axrb::digitalis::translated_blocks(engine_); }
  uint64_t InterpretedInstructions() const { return axrb::digitalis::interpreted_instructions(engine_); }

 private:
  static void InvalidateThunk(void* opaque, uint64_t address, uint64_t size) {
    static_cast<DigitalisEngine*>(opaque)->Invalidate(address, size);
  }

  static void ToRegisters(const CpuContext& cpu, Registers& regs) {
    std::memcpy(regs.x, cpu.x, sizeof regs.x);
    std::memcpy(regs.v, cpu.v, sizeof regs.v);
    regs.sp = cpu.sp;
    regs.pc = cpu.pc;
    regs.tls = cpu.tpidr;
    regs.pstate = cpu.pstate;
    regs.fpcr = cpu.fpcr;
    regs.fpsr = cpu.fpsr;
  }

  static void FromRegisters(const Registers& regs, CpuContext& cpu) {
    std::memcpy(cpu.x, regs.x, sizeof cpu.x);
    std::memcpy(cpu.v, regs.v, sizeof cpu.v);
    cpu.sp = regs.sp;
    cpu.pc = regs.pc;
    cpu.tpidr = regs.tls;
    cpu.pstate = regs.pstate;
    cpu.fpcr = regs.fpcr;
    cpu.fpsr = regs.fpsr;
  }

  GuestThread* thread_ = nullptr;
  axrb::digitalis::Engine* engine_ = nullptr;
  Registers registers_{};
};

}  // namespace

std::unique_ptr<Engine> CreateDigitalisEngine(GuestThread& thread) {
  auto engine = std::unique_ptr<DigitalisEngine>(new (std::nothrow) DigitalisEngine(thread));
  if (!engine) return nullptr;
  if (!engine->Create()) return nullptr;
  return engine;
}

}  // namespace phx
