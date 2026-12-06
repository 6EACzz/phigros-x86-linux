// Guest -> host calls.
//
// Guest arm64 code executes `svc #3` with x17 pointing at a NUL-terminated
// function name in guest memory.  The CPU loop decodes the name and calls the
// registered host function with the AAPCS64 argument registers unchanged:
// integer/pointer args in x0..x7, FP args in v0..v7, further args on the guest
// stack (already readable through the identity mapping).  The host function
// writes its result into x[0] (and v[0] for FP returns).
#pragma once

#include <cstdint>
#include <string>

#include "phx/runtime.h"

namespace phx {

// x: the 8 integer argument registers (x0..x7), writable for the result.
// v: the 8 SIMD/FP argument registers (v0..v7), writable for the result.
using HostFn = void (*)(uint64_t* x, Vec128* v);

void RegisterHostFn(const std::string& name, HostFn fn);
HostFn FindHostFn(const std::string& name);

// Dispatches an SVC #3 stop.  Returns false if the name is unknown.
bool InvokeHostFn(GuestThread& thread, uint64_t name_addr);

// Implemented by the CPU loop: register all built-in host functions.
void RegisterPlatformHostFns();

}  // namespace phx
