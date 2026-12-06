# Digitalis engine for Linux (x86_64 → arm64)

Linux port of Digitalis's Berberis lightweight translator (lite path) and the
arm64 interpreter, wrapped in the `phx::Engine` interface.  Derived from the
Windows adapter in `../axrb/direct/digitalis/`; the berberis sources themselves
are used unmodified from `../../berberis`.

## Build

    cmake -S . -B build-dig -G Ninja -DCMAKE_BUILD_TYPE=Release \
          -DPHX_ENGINE_DYNARMIC=OFF -DPHX_PLATFORM=OFF -DPHX_ENGINE_DIGITALIS=ON
    cmake --build build-dig -j6 --target phx_engine_digitalis digitalis_selftest
    ./build-dig/engine/digitalis/digitalis_selftest

`libphx_engine_digitalis.a` is what `phx_core` links.  `digitalis_selftest` is a
standalone executable that links only this library, so it runs even though the
rest of `host/src` is still stubs.

## Files

| file | what it is |
| --- | --- |
| `engine.cpp` | the engine: code arena, dispatch caches, compile/install/invalidate, `run()`, and the `namespace berberis` runtime hooks the translator links against |
| `entry.S` | SysV replacement for axrb's `entry.asm`: `digitalis_enter`, `digitalis_dispatch`, `digitalis_leave` |
| `digitalis_engine.cpp` | the `phx::Engine` subclass and `CreateDigitalisEngine`, translating `phx::CpuContext` ↔ `axrb::digitalis::Registers` |
| `builtins.cpp` | `berberis::host_platform::kPlatformCapabilities` via GCC `<cpuid.h>` |
| `digitalis.h` | the C API (`Registers`, `Callbacks`, `Stop`, `Result`, `create`/`run`/…) |
| `compat/` | the 9 Android-shim headers (logging, macros, page size, arena, CPUState, …) |
| `tests/selftest.cpp` | hand-encoded arm64 cases |

Source units compiled: `engine.cpp`, `builtins.cpp`, `digitalis_engine.cpp`,
`entry.S`, plus berberis's `lite_translate_region.cc`, `lite_translator.cc`,
`assembler/machine_code.cc`.  The generated assembler headers come from
`berberis/assembler/gen_asm.py`, run by CMake.  The heavy optimiser
(`AXRB_DIGITALIS_HEAVY`) is not built, matching the Windows lite configuration.

## entry.S design

`int64_t digitalis_enter(void* thread_state /*rdi*/, const void* code /*rsi*/, void* context /*rdx*/)`

Pushes the six SysV callee-saved registers (`rbx`, `rbp`, `r12`–`r15`), then
`subq $24, %rsp` so that:

* `[rsp+0..15]` is the translator's scratch area — it needs 8 bytes for
  `stmxcsr` in `EmitMxcsrToFpsrMirror` and 16 in `ExitRegionIndirect`;
* `[rsp+16]` holds the `DispatchContext*`;
* `%rsp` stays 16-byte aligned for the `call` in `EmitSyscall`'s fast path,
  which requires 8 bytes of padding under SysV (Win64 needed 32 of shadow space).

`%rbp` becomes the `ThreadState*`, `%rax` the guest pc, and the generated code is
entered by `jmp`.  `digitalis_dispatch` re-checks the block budget, the done flag
and the interrupt flag, then looks the guest pc up in the final table and then
the counting table before chaining.  `digitalis_leave` undoes the frame.  All
three labels share one CFI region, because dispatch and leave are reached by
direct jumps with the stack layout `digitalis_enter` established.

**No XMM registers are spilled.**  Under SysV all 16 vector registers are
caller-saved, so the Windows 184-byte frame with `xmm6`–`xmm15` is unnecessary —
the translator may clobber every XMM register and nothing has to be preserved.

## Differences from the Windows adapter

1. **Exception faults → POSIX signals.**  axrb used `AddVectoredExceptionHandler`
   plus `__try`/`__except`.  Here a `sigaction` handler for `SIGSEGV`/`SIGBUS`
   reads `si_addr`, asks `callbacks.fault` first (host may map the page and the
   instruction is simply retried), then looks up the faulting `REG_RIP` in the
   engine's `berberis::RecoveryMap` — filled by `MachineCode::InstallUnsafe` from
   the translator's recovery points — and redirects `REG_RIP` to the recovery
   stub.  For faults taken inside the interpreter it `siglongjmp`s back to
   `safe_interpret`.  Anything else is handed to the previous handler.
2. **`VirtualAlloc` → `mmap`.**  The code arena is one `PROT_READ|WRITE|EXEC`
   `MAP_NORESERVE` mapping whose base is aligned to a 4 GiB boundary (the branch
   predictors only use the low half of the target, so all code must share one
   4 GiB block).  There is no reserve/commit split on Linux, so
   `CodeArena::commit` is an empty hook; `reset()` uses `MADV_DONTNEED`, which
   returns the physical pages while keeping the addresses the generated code
   already baked in.  The dispatch caches use the same helpers.
3. **`Stop::Svc` leaves the pc ON the `svc`.**  The Windows adapter advanced
   `insn_addr` by 4 before returning; `host/src/cpu.cpp` adds the 4 itself, so on
   this side both the block-syscall path and `EmitSyscall` keep the pc on the
   instruction.  Getting this wrong would silently skip an instruction.
4. **Non-canonical fault detection.**  Windows reports the null-page case as
   address `~0`; Linux `si_addr` carries the real address, so the fallback is a
   `non_canonical()` test.
5. **`-fno-exceptions` dropped.**  The compat `LOG_ALWAYS_FATAL` throws, and the
   engine throws on translation failure; only `-fno-rtti` remains.
6. **`__cpuid`/`__cpuidex` → `<cpuid.h>`**, `GetEnvironmentVariableA` → `getenv`
   (with an empty value treated as unset, as Windows did),
   `GlobalMemoryStatusEx` → `sysconf`, `GetCurrentThreadId` → `gettid`.
7. **`builtins.cpp` is not the Windows file.**  axrb's version only supplied
   `__udivti3`, `__extendhfsf2` and `__truncsfhf2` for MSVC's missing compiler
   runtime.  On Linux those come from libgcc, so defining them would collide;
   the file instead provides the platform capability table.

## ARM64 instruction coverage

The translator is upstream's lite tier, not a hand-written subset: 95 handler
methods over 15 translation tables (~24k lines) compiled into the library.

**Translated:** add/sub (immediate, shifted register, extended register, with
carry), logical (immediate, shifted register), move wide, bitfield, extract,
conditional select/compare, data processing 1/2/3 source, add/sub immediate with
tags, pc-relative addressing, all branches (immediate, conditional, register),
compare-and-branch, test-and-branch, exception generation (svc/brk), msr/mrs,
barriers, load/store (imm, reg, literal, pair), load/store exclusive, atomics,
sign/zero extension and `apply offset`, all NEON three-same / three-different /
two-register-misc / scalar variants / shift-by-immediate / modified-immediate /
copy / permute / table lookup / indexed element / struct load-store, scalar and
vector FP (data processing 1/2/3, compare, conditional compare/select, int↔fp
conversion, fixed-point conversion, mov immediate), and the crypto family (AES,
SHA1/2, SHA3, SHA512, SM3, SM4).

**Bail to the interpreter** (`success_ = false`, so `TryLiteTranslateRegion`
narrows the region and the engine reinterprets that instruction): `Brk`,
`IcIvau`, `MteDataProc`, `MteLoadStore`, and the conditional ones — half-precision
ops when the host lacks F16C, `FpCondSelect`/`FpFixedPointConversion` with an
unsupported ftype, and any handler that runs out of temp registers.  The
interpreter executes these correctly; only speed differs.

**Not modelled at all:** `Bcax` and `Rax1` (pointer authentication) call
`Undefined()`, so they report `Stop::Undefined` rather than crashing.  Not
supported anywhere in this tier: big-endian instruction fetch, MTE allocation
tags (the load/store forms bail, the tag-checking semantics are not emulated),
and the heavy optimiser's region splitting.

## Known gaps

* `phx_core` cannot link yet (`host/src/signals.cpp` and `kernel.cpp` are still
  stubs), so `RunGuestThread`/syscall delivery has not been exercised end to end;
  the engine API itself is covered by the selftest.
* No `Svc #3` host-call fast path was wired: `callbacks.syscall` is left null so
  every SVC exits to the host layer, which owns errno mapping and guest side
  effects.  Wiring it is a performance change, not a functional one.
* `AXRB_DIGITALIS_HEAVY` (the optimiser tier) is not built.
* The 4 GiB arena alignment is best effort: if the aligned `MAP_FIXED` fails the
  arena falls back to an unaligned mapping, which is correct but loses the
  branch-predictor addressing assumption (it would then need the masking path).
