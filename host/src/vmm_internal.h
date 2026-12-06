// Internal helpers shared by the memory / exec / sysroot host layer.
//
// Nothing in include/phx/ is changed by this file: these are host-side
// conveniences (page arithmetic, fault-contained guest memory access, mapping
// introspection for /proc/self/maps) that the public runtime.h deliberately
// does not expose.  Implemented in host/src/memory.cpp unless stated otherwise.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "phx/runtime.h"

namespace phx::vmm {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;

inline uint64_t PageDown(uint64_t v) { return v & ~kPageMask; }
inline uint64_t PageUp(uint64_t v) { return (v + kPageMask) & ~kPageMask; }
inline bool PageAligned(uint64_t v) { return (v & kPageMask) == 0; }
// arm64 Linux ignores the top byte of user data addresses (TBI) and Android's
// allocator tags heap pointers there.
inline uint64_t Untag(uint64_t v) { return v & 0x00ff'ffff'ffff'ffffull; }

// Host access to guest memory.  The range is validated against the address
// space first (so a bad pointer returns false instead of faulting); pages that
// are mapped but not yet filled are populated from their backing file.
bool GuestRead(uint64_t addr, void* out, size_t len);
bool GuestWrite(uint64_t addr, const void* data, size_t len);
bool GuestString(uint64_t addr, std::string& out, size_t max = 65536);

// Makes sure [addr, addr+len) is committed (host code about to touch it in
// bulk).  False when part of the range is not mapped.
bool Populate(uint64_t addr, uint64_t len);
// True when [addr, addr+len) is mapped with at least `prot`.
bool Check(uint64_t addr, uint64_t len, uint32_t prot);
// True when any part of [addr, addr+len) is mapped executable.
bool AnyExec(uint64_t addr, uint64_t len);
// True when [addr, addr+len) overlaps the guest arena.
bool OverlapsGuest(uint64_t addr, uint64_t len);
bool IsInitialized();
uint64_t ArenaBase();
uint64_t ArenaEnd();

// brk() bookkeeping: the host layer that implements the brk syscall only has
// to forward the address.
void SetBrkBase(uint64_t base);
int64_t Brk(uint64_t addr);
uint64_t BrkValue();

// Diagnostic name of a mapping (shows in /proc/self/maps).
void NameRange(uint64_t addr, uint64_t len, const std::string& name);

// /proc/self/maps style text for the guest mappings.
std::string MapsText();
uint64_t MappedBytes();

// Start address of the initial guest stack (what /proc/self/stat field 28 reports).
uint64_t StackStart();

// Top-down allocator cursor: exec lowers it so the initial stack (mapped near
// the top of the arena) is not handed out to later anonymous mmaps.
void LowerAllocationTop(uint64_t addr);

// Called whenever guest code bytes may have changed (mmap/munmap/mprotect).
// The engine host layer uses it to drop translated blocks.
using CodeChangeHook = void (*)(uint64_t addr, uint64_t len);
void SetCodeChangeHook(CodeChangeHook hook);

}  // namespace phx::vmm

namespace phx {

// What ExecProgram() mapped, for the pieces of the host layer that describe
// the process to the guest (/proc/self/exe, getauxval, AT_BASE).
struct StartImage {
  uint64_t entry = 0;             // first instruction executed
  uint64_t sp = 0;                // initial stack pointer
  uint64_t stack_top = 0;         // top of the initial stack
  uint64_t pie_bias = 0;          // load bias of the program image
  uint64_t interpreter_bias = 0;  // load bias of the linker
  std::string exec_path;          // guest path of the program
  std::string interpreter_path;   // guest path of the interpreter
  // The guest vDSO (the Android native-bridge one) when it could be mapped;
  // 0 means the image was absent and AT_SYSINFO_EHDR was reported as 0.
  uint64_t vdso_base = 0;
  std::string vdso_path;
  // The auxv pairs exactly as they were pushed, for /proc/self/auxv and for
  // getauxval() when the guest asks at runtime.
  std::vector<std::pair<uint64_t, uint64_t>> auxv;
};
const StartImage& StartImageInfo();
// Guest path of the running program ("" before the first ExecProgram).
const std::string& ProgramPath();

}  // namespace phx
