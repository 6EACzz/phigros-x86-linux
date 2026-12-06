# Dynarmic engine (`phx_engine_dynarmic`)

`phx::Engine` backed by [Dynarmic](https://github.com/merryhime/dynarmic) (A64
JIT). This directory owns the wrapper, the third-party build recipe and the
self test; nothing here touches `host/`.

```
engine/dynarmic/
├── dynarmic_engine.cpp   phx::Engine implementation (Dynarmic::A64::Jit + callbacks)
├── CMakeLists.txt        static library target, links the prebuilt Dynarmic
├── README.md             this file
└── tests/selftest.cpp    hand-assembled arm64 test programs, no external deps
```

## 1. Building Dynarmic itself

Dynarmic lives **outside** the repo at `../dynarmic` (commit `a41c3802`); its
`externals/` submodules (biscuit, fmt, mcl, oaknut, robin-map, xbyak, zycore,
zydis) are already vendored in the tree, so no network access is needed.

Two wrinkles on a plain Ubuntu host:

* `dynarmic/CMakeLists.txt:143` does an unconditional `find_package(Boost 1.57
  REQUIRED)` even though only headers are used. Either install
  `libboost-dev`, or unpack the headers anywhere and point `Boost_INCLUDE_DIR`
  at them.
* `externals/robin-map/CMakeLists.txt:1` declares `cmake_minimum_required`
  below 3.5, which CMake ≥ 3.27 rejects. `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`
  silences it.

```sh
cd /static/Dev/Temp/phigros-x86-20261202/dynarmic

cmake -S . -B build-linux -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DDYNARMIC_TESTS=OFF \
  -DDYNARMIC_FRONTENDS=A64 \
  -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON \
  -DDYNARMIC_ENABLE_CPU_FEATURE_DETECTION=ON \
  -DBoost_INCLUDE_DIR=<boost header root> \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5

cmake --build build-linux -j6
```

* Wall time: **35 s** (`-j6`, 170 ninja targets, 2m8s CPU).
* `-DDYNARMIC_FRONTENDS=A64` drops the A32 backend; the Linux port only ever
  executes arm64.
* Artifacts (all static, all needed at link time):

| file | size |
| --- | --- |
| `build-linux/src/dynarmic/libdynarmic.a` | 13,021,170 B |
| `build-linux/externals/fmt/libfmt.a` | 270,792 B |
| `build-linux/externals/mcl/src/libmcl.a` | 2,416 B |
| `build-linux/externals/zydis/libZydis.a` | 684,040 B |
| `build-linux/externals/zydis/zycore/libZycore.a` | 76,440 B |

`engine/dynarmic/CMakeLists.txt` links those `.a` files directly instead of
`add_subdirectory(../dynarmic)`: that keeps Boost and the CMake policy override
out of every configure of the main project, and lets a clean checkout configure
without the submodule tree. The three locations are cache variables, so a
differently-placed build works too:

```
-DPHX_DYNARMIC_ROOT=<dir containing dynarmic/src>
-DPHX_DYNARMIC_BUILD_DIR=<dynarmic build dir>
-DPHX_DYNARMIC_INCLUDE_DIR=<dir containing dynarmic/interface/...>
```

Missing artifacts fail the configure with a `FATAL_ERROR` naming the file and
the variable to set.

## 2. The wrapper

`class DynarmicEngine final : public Engine, private Dynarmic::A64::UserCallbacks`
in `dynarmic_engine.cpp`.

### Memory

No fastmem and no page table: every guest access goes through
`UserCallbacks::MemoryRead*/MemoryWrite*`, which map to the identity-mapped
arena via `vmm::GuestRead` / `vmm::GuestWrite`
(`dynarmic_engine.cpp:240`, `:249`). Identity mapping is what `docs/DESIGN.md`
guarantees, so this is a straight `memcpy` plus a VMA check.

An unmapped access is turned into `Stop::MemoryFault` like this:

1. the callback records the address and calls
   `jit_.HaltExecution(HaltReason::MemoryAbort)`;
2. `conf.check_halt_on_memory_access = true` makes Dynarmic test that flag after
   each access and rewind `jit_state.pc` to the faulting instruction
   (`a64_emit_x64_memory.cpp:410`, `EmitCheckMemoryAbort`), so the host can map
   the page and retry the same instruction;
3. `Run()` maps `MemoryAbort` to `Stop::MemoryFault` with
   `result.address = fault_address_` (`dynarmic_engine.cpp:495`).

Instruction fetch is different: `MemoryReadCode` returns `std::nullopt` when
`vmm::Check(pc, 4, PROT_READ|PROT_EXEC)` fails, which the translator turns into
`ExceptionRaised(pc, NoExecuteFault)` (`a64_translate.cpp:33`). `ExceptionRaised`
halts with `MemoryAbort` too, but reports the *exception* pc, so a fetch fault
comes back as `Stop::MemoryFault` with `address == pc`.

### SVC (syscall / hostcall)

`host/src/cpu.cpp` expects `thread.cpu.pc` to still point at the `svc`
instruction and advances it by 4 itself. Dynarmic, however, executes
`SetPC(pc + 4)` *before* `CallSupervisor` (`a64_exception_generating.cpp:14`),
so `jit_.GetPC()` inside `CallSVC` is already `svc + 4`.

`CallSVC` therefore subtracts 4 and validates the result by decoding the word it
finds there (`(word & 0xFFE0_001F) == 0xD400_0001` and the imm16 matching), so a
future Dynarmic that folds the `SetPC` away still works
(`dynarmic_engine.cpp:352`). `result.immediate = swi` (0 = syscall, 3 =
hostcall), and `Run()` writes `cpu.pc = svc_pc_`.

### Block budget

`GetTicksRemaining()` returns the budget and `AddTicks()` accumulates what was
spent; `conf.enable_cycle_counting = true`. The dispatcher subtracts each
compiled block's cycle count and returns to the host once the counter reaches
zero (`block_of_code.cpp:308`), which is exactly "run at most N instructions,
then `Stop::Yield`". `result.immediate` reports the ticks actually used.

### Interrupt

There is no `Jit::Interrupt()` in this Dynarmic revision. `Interrupt()` uses
`HaltExecution(HaltReason::UserDefined2)`, `ClearInterrupt()` uses
`ClearHalt(...)`; `Run()` reports the halt as a plain `Stop::Yield` so the host
loop simply re-enters. `halt_reason` is cleared atomically on every `Run()`
return (`block_of_code.cpp:396`), so **the JIT is never rebuilt** — an engine
instance lives as long as its `GuestThread`.

### Invalidate

`Invalidate()` forwards to `Jit::InvalidateCacheRange()` (size 0 is ignored,
overflow falls back to `ClearCache()`). Both are safe to call from another
thread: they record the range under a mutex and halt, and the dispatcher applies
the invalidation on the way out (`a64_interface.cpp:121`). A guest that rewrites
code must call this — the JIT has no idea the bytes changed.

### Registers

`LoadState`/`SaveState` copy `CpuContext` in and out of the JIT:
`SetRegisters(std::array<u64,31>)`, `SetSP`, `SetPC`, `SetPstate(pstate &
0xF000_0000)` (Dynarmic keeps NZCV in the top nibble, see
`backend/x64/a64_jitstate.h:35`), `SetFpcr`, `SetFpsr`, `SetVectors` (32
`std::array<u64,2>`, layout-compatible with `phx::Vec128`). `TPIDR_EL0` is not
part of the JIT state: `conf.tpidr_el0 = &thread.cpu.tpidr` makes `mrs/msr`
operate on the guest thread directly, so it survives across runs.

### Other callbacks

* `BRK` → `Exception::Breakpoint` → `Stop::Breakpoint`.
* Anything else `ExceptionRaised` reports (unallocated/unpredictable encodings,
  `YIELD`, `WFI`, …) → `Stop::Undefined` with the exception code in
  `result.immediate`.
* `DC ZVA` zeroes one 64-byte block (`dczid_el0 = 0x14`); `IC IVAU` invalidates
  the 64-byte block; other cache ops are no-ops, since there is no separate data
  cache to maintain.
* `LDXR/STXR` go through a process-wide `Dynarmic::ExclusiveMonitor` with a
  unique `processor_id` per engine; `MemoryWriteExclusive*` performs the
  compare-and-store that `STXR` promises.
* `InterpreterFallback` should never fire (it is only reached for encodings
  Dynarmic has no translator for); if it does, it is reported as `Stop::Undefined`
  rather than silently mis-executing.

## 3. Building and running the self test

```sh
cd phigros-linux
cmake -S . -B build-dyn -G Ninja -DPHX_ENGINE_DIGITALIS=OFF -DPHX_PLATFORM=OFF
cmake --build build-dyn -j6 --target phx_engine_dynarmic_selftest
./build-dyn/engine/dynarmic/phx_engine_dynarmic_selftest
```

There is no arm64 assembler on the x86_64 host, so the test writes raw
instruction words (`namespace a64` in `tests/selftest.cpp:43`) into a page of a
private 64 MiB guest arena and executes them through the real engine.

```
PASS   movz/movk + add/sub/mov          x0=123456789abcdef0
PASS   ldr/str 64-bit + 32-bit          mem[0]=fedcba9876543210
PASS   b/bl/ret + cbz/cmp+b.cond        x0=1 x6=0x77 lr=code+40
PASS   svc #0 -> Stop::Svc, pc on the svc
PASS   svc #3 -> Stop::Svc imm=3
PASS   unmapped ldr -> Stop::MemoryFault
PASS   unmapped fetch -> Stop::MemoryFault
PASS   tpidr_el0 read/write
PASS   udf -> Stop::Undefined
PASS   brk -> Stop::Breakpoint
PASS   block budget -> Stop::Yield      ticks=1000
PASS   Invalidate() picks up rewritten code
PASS   ldxr/stxr exclusive monitor      status=0 mem=105
PASS   Interrupt() breaks a run

14 passed, 0 failed, 14 total
```

Exit code is 0 only when all tests pass. Two behaviours worth knowing when
writing new cases:

* **Rewritten code needs `Invalidate()`.** The JIT caches compiled blocks by
  address; a test that reloads a page at the same address must invalidate, or it
  will keep executing the previous program (this is exactly what the
  `Invalidate()` case checks).
* **Zero-fill matters.** `0x0000_0000` has no decoder entry, so Dynarmic treats
  it as an interpreter term and keeps translating; a lone UDF in a zeroed page
  runs off the end of the mapping and surfaces as a fetch fault. Terminate such
  programs with `svc #0` (that is what the UDF test does).

Debug output is opt-in: `PHX_DYNARMIC_DEBUG=1` logs stops, faults and
exceptions, `PHX_DYNARMIC_TRACE=1` additionally logs every memory access.

## 4. Known limitations

* **No fastmem.** Correctness first: every access is a VMA check plus a
  `memcpy`. `fastmem_pointer` / `page_table` stay null, which also means
  Dynarmic cannot inline accesses and every load/store is a callback. Expect
  this to be the first thing to optimise if the port is too slow.
* **No misaligned-access detection.** With no page table, Dynarmic cannot
  report `SCTLR.A`-style alignment faults; the guest gets a working access.
* **Exclusive monitor is per-process and 64 slots wide.** `processor_id` values
  wrap after 64 engines; a recycled id only matters for a thread that is long
  gone. `LDXR`/`STXR` outside the arena fault normally.
* **`AddTicks` is not used for timing.** `wall_clock_cntpct = false` and
  `cntfrq_el0` is a constant, so guest-visible time comes from the host's
  `clock_gettime` in `CNTPCT`. Cycle counts are only a budget.
* **No SIGSEGV-driven lazy mapping.** The engine never lets a raw access escape:
  it checks first and reports `Stop::MemoryFault`. The host's `HandleFault` then
  decides whether the page can be repaired; if not, the thread exits.
* **A32/T32 not built.** `DYNARMIC_FRONTENDS=A64`; the port only needs arm64.
* **`PHX_DYNARMIC_BUILD_DIR` must exist at configure time** (the `.a` files are
  linked by absolute path). Building Dynarmic as part of the project is
  deliberately not wired up, see §1.
