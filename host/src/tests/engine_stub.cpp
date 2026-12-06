// Local stand-ins for the CPU engines so phx-run links when neither engine is
// part of the build (-DPHX_ENGINE_DYNARMIC=OFF -DPHX_ENGINE_DIGITALIS=OFF).
// Used by the syscall self-tests only; not part of phx_core.
#include "phx/engine.h"

namespace phx {

std::unique_ptr<Engine> CreateDynarmicEngine(GuestThread&) { return nullptr; }

std::unique_ptr<Engine> CreateDigitalisEngine(GuestThread&) { return nullptr; }

}  // namespace phx
