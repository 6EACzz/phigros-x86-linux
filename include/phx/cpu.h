#pragma once

#include "phx/engine.h"

namespace phx {

// Creates the execution engine for a guest thread.  Honours PHX_ENGINE
// ("digitalis" or "dynarmic"); by default tries Digitalis and falls back to
// Dynarmic.  The returned engine is owned by the calling thread.
Engine* CreateEngineForThread(GuestThread& thread);

// Runs the guest thread to completion.  Never returns for the main thread.
int RunGuestThread(GuestThread& thread);

// Terminates the calling guest thread (implemented by kernel.cpp's exit
// syscall path).  Main thread -> _exit(code).
[[noreturn]] void GuestThreadExit(GuestThread& thread, int code);

// The engine of the calling host/guest thread, if any.
Engine* CurrentEngine();

// Implemented in signals.cpp: delivers thread->pending_signals before the next
// guest instruction; honours the guest's signal mask and handlers.
void DeliverPendingSignals(GuestThread& thread);

}  // namespace phx
