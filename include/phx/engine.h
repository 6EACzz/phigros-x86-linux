#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "phx/runtime.h"

namespace phx {

enum class Stop : uint32_t {
  Yield = 0,       // block budget exhausted / normal halt
  Svc = 1,         // guest executed SVC; immediate says which
  MemoryFault = 2, // guest touched an unmapped address and the engine faulted
  Undefined = 3,   // undefined instruction
  Breakpoint = 4,
};

struct EngineResult {
  Stop reason = Stop::Yield;
  uint32_t immediate = 0;
  uint64_t address = 0;
};

// A per-thread arm64 execution engine.  The engine owns no state outside the
// GuestThread it was created for; it reads and writes thread->cpu.
class Engine {
 public:
  virtual ~Engine() = default;

  // Runs until the block budget is exhausted or the guest stops.  The register
  // state is written back to thread->cpu before returning.
  virtual EngineResult Run(GuestThread& thread, uint32_t block_budget) = 0;

  // Guest code was overwritten (mmap/mprotect/munmap/protect changes).
  virtual void Invalidate(uint64_t addr, uint64_t size) = 0;

  // Ask a running engine (possibly another host thread) to stop soon.
  virtual void Interrupt() = 0;
  virtual void ClearInterrupt() = 0;

  virtual const char* Name() const = 0;
};

// engine/dynarmic/dynarmic_engine.cpp
std::unique_ptr<Engine> CreateDynarmicEngine(GuestThread& thread);
// engine/digitalis/digitalis_engine.cpp  (returns nullptr when not built in)
std::unique_ptr<Engine> CreateDigitalisEngine(GuestThread& thread);

}  // namespace phx
