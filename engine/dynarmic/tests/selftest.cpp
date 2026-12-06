// Self test for the Dynarmic engine wrapper (engine/dynarmic/dynarmic_engine.cpp).
//
// There is no aarch64 assembler on the x86_64 build host, so every test program
// is written as explicit arm64 machine code: the small a64:: namespace below
// encodes the handful of instructions the tests need, and each test loads its
// words into a guest arena page and runs them through phx::Engine.
//
// What is covered (mirrors the acceptance list):
//   * movz/movk immediate building
//   * add/sub
//   * ldr/str (64- and 32-bit) against a data page in the guest arena
//   * b / bl / ret
//   * conditional branches (cbz, cmp + b.eq/b.ne)
//   * svc #0 -> Stop::Svc, pc left on the SVC (host advances by 4)
//   * svc #3 -> Stop::Svc with immediate 3 (hostcall)
//   * unmapped data address -> Stop::MemoryFault with the faulting address,
//     pc left on the faulting instruction so the host can retry
//   * fetching from an unmapped page -> Stop::MemoryFault
//   * TPIDR_EL0 read (mrs) and write (msr)
//   * undefined instruction -> Stop::Undefined, brk -> Stop::Breakpoint
//   * block budget -> Stop::Yield after roughly `budget` instructions
//   * Invalidate() on rewritten code
//   * ldxr/stxr through the exclusive monitor
//
// Run: ./phx_engine_dynarmic_selftest      (exits 0 when everything passes)

#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "phx/engine.h"
#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "vmm_internal.h"

// ---------------------------------------------------------------------------
// arm64 encoders for the instructions the tests use.  Each returns the 32-bit
// little-endian instruction word.

namespace a64 {

// movz Xd, #imm16, lsl #shift  (shift is 0, 16, 32 or 48)
constexpr uint32_t Movz(uint32_t rd, uint16_t imm, int shift = 0) {
  return 0xD280'0000u | (static_cast<uint32_t>(shift / 16) << 21) | (static_cast<uint32_t>(imm) << 5) | rd;
}
// movk Xd, #imm16, lsl #shift
constexpr uint32_t Movk(uint32_t rd, uint16_t imm, int shift = 0) {
  return 0xF280'0000u | (static_cast<uint32_t>(shift / 16) << 21) | (static_cast<uint32_t>(imm) << 5) | rd;
}
// add Xd, Xn, Xm
constexpr uint32_t Add(uint32_t rd, uint32_t rn, uint32_t rm) {
  return 0x8B00'0000u | (rm << 16) | (rn << 5) | rd;
}
// sub Xd, Xn, Xm
constexpr uint32_t Sub(uint32_t rd, uint32_t rn, uint32_t rm) {
  return 0xCB00'0000u | (rm << 16) | (rn << 5) | rd;
}
// mov Xd, Xm  (orr Xd, xzr, Xm)
constexpr uint32_t Mov(uint32_t rd, uint32_t rm) { return 0xAA00'0000u | (rm << 16) | (31 << 5) | rd; }
// cmp Xn, Xm  (subs xzr, Xn, Xm)
constexpr uint32_t Cmp(uint32_t rn, uint32_t rm) { return 0xEB00'0000u | (rm << 16) | (rn << 5) | 31; }
// str Xt, [Xn, #byte_offset]  (unsigned, scaled by 8)
constexpr uint32_t Str64(uint32_t rt, uint32_t rn, uint32_t byte_offset) {
  return 0xF900'0000u | ((byte_offset / 8) << 10) | (rn << 5) | rt;
}
// ldr Xt, [Xn, #byte_offset]
constexpr uint32_t Ldr64(uint32_t rt, uint32_t rn, uint32_t byte_offset) {
  return 0xF940'0000u | ((byte_offset / 8) << 10) | (rn << 5) | rt;
}
// str Wt, [Xn, #byte_offset]  (scaled by 4)
constexpr uint32_t Str32(uint32_t rt, uint32_t rn, uint32_t byte_offset) {
  return 0xB900'0000u | ((byte_offset / 4) << 10) | (rn << 5) | rt;
}
// ldr Wt, [Xn, #byte_offset]
constexpr uint32_t Ldr32(uint32_t rt, uint32_t rn, uint32_t byte_offset) {
  return 0xB940'0000u | ((byte_offset / 4) << 10) | (rn << 5) | rt;
}
// b .+offset   (offset in bytes, signed, pc-relative)
constexpr uint32_t B(int32_t offset) { return 0x1400'0000u | (static_cast<uint32_t>(offset / 4) & 0x03FF'FFFFu); }
// bl .+offset
constexpr uint32_t Bl(int32_t offset) { return 0x9400'0000u | (static_cast<uint32_t>(offset / 4) & 0x03FF'FFFFu); }
// ret  (ret x30)
constexpr uint32_t Ret() { return 0xD65F'03C0u; }
// cbz Xt, .+offset
constexpr uint32_t Cbz(uint32_t rt, int32_t offset) {
  return 0xB400'0000u | ((static_cast<uint32_t>(offset / 4) & 0x7FFFF) << 5) | rt;
}
// cbnz Xt, .+offset
constexpr uint32_t Cbnz(uint32_t rt, int32_t offset) {
  return 0xB500'0000u | ((static_cast<uint32_t>(offset / 4) & 0x7FFFF) << 5) | rt;
}
// b.<cond> .+offset
constexpr uint32_t BCond(uint32_t cond, int32_t offset) {
  return 0x5400'0000u | ((static_cast<uint32_t>(offset / 4) & 0x7FFFF) << 5) | cond;
}
constexpr uint32_t kCondEq = 0;
constexpr uint32_t kCondNe = 1;
// svc #imm16
constexpr uint32_t Svc(uint16_t imm) { return 0xD400'0001u | (static_cast<uint32_t>(imm) << 5); }
// brk #imm16
constexpr uint32_t Brk(uint16_t imm) { return 0xD420'0000u | (static_cast<uint32_t>(imm) << 5); }
// udf #0 -- permanently undefined
constexpr uint32_t Udf() { return 0x0000'0000u; }
constexpr uint32_t Nop() { return 0xD503'201Fu; }
// mrs Xt, tpidr_el0 / msr tpidr_el0, Xt
constexpr uint32_t MrsTpidrEl0(uint32_t rt) { return 0xD53B'D040u | rt; }
constexpr uint32_t MsrTpidrEl0(uint32_t rt) { return 0xD51B'D040u | rt; }
// add Xd, Xn, #imm12
constexpr uint32_t AddImm(uint32_t rd, uint32_t rn, uint32_t imm12) {
  return 0x9100'0000u | (imm12 << 10) | (rn << 5) | rd;
}
// ldxr Xt, [Xn] / stxr Ws, Xt, [Xn]
constexpr uint32_t Ldxr64(uint32_t rt, uint32_t rn) {
  return 0xC85F'7C00u | (rn << 5) | rt;
}
constexpr uint32_t Stxr64(uint32_t rs, uint32_t rt, uint32_t rn) {
  return 0xC800'7C00u | (rs << 16) | (rn << 5) | rt;
}

}  // namespace a64

// ---------------------------------------------------------------------------
// Tiny test bookkeeping.

namespace {

int g_passed = 0;
int g_failed = 0;

void Report(bool ok, const char* name, const char* detail) {
  std::printf("%-6s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail && *detail ? "  -- " : "",
              detail ? detail : "");
  if (ok) {
    ++g_passed;
  } else {
    ++g_failed;
  }
}

// Each test adds code words + up to 4 argument words to be stored in the data
// page; the convention is that x28 holds the data page address after setup.
struct Program {
  std::vector<uint32_t> code;
  std::vector<uint64_t> data;
};

void EmitLoadImm64(std::vector<uint32_t>& code, uint32_t rd, uint64_t value) {
  code.push_back(a64::Movz(rd, static_cast<uint16_t>(value & 0xFFFF), 0));
  for (int shift = 16; shift < 64; shift += 16) {
    const uint16_t part = static_cast<uint16_t>((value >> shift) & 0xFFFF);
    if (part != 0) code.push_back(a64::Movk(rd, part, shift));
  }
}

// ---------------------------------------------------------------------------
// Guest machine: one arena, one code page, one data page, one guest thread.

constexpr uint64_t kArenaBase = 0x10'0000'0000ull;  // 64 GiB, clear of host mappings
constexpr uint64_t kArenaSize = 64ull << 20;        // 64 MiB

class Guest {
 public:
  Guest() {
    phx::AddressSpace::Get().Init(kArenaBase, kArenaSize);
    phx::AddressSpace& space = phx::AddressSpace::Get();
    const uint32_t prot = phx::abi::PROT_READ_ | phx::abi::PROT_WRITE_ | phx::abi::PROT_EXEC_;
    const uint32_t flags = phx::abi::MAP_PRIVATE_ | phx::abi::MAP_ANONYMOUS_;
    code_ = static_cast<uint64_t>(space.Mmap(0, kCodeSize, prot, flags, nullptr, 0));
    data_ = static_cast<uint64_t>(space.Mmap(0, kDataSize, prot, flags, nullptr, 0));
    if (static_cast<int64_t>(code_) < 0 || static_cast<int64_t>(data_) < 0) {
      std::fprintf(stderr, "[selftest] cannot map guest pages in the arena\n");
      return;
    }
    thread_.cpu.sp = data_ + kDataSize - 0x100;  // a stack, in case a test needs one
    engine_ = phx::CreateDynarmicEngine(thread_);
  }

  bool ok() const { return engine_ != nullptr && code_ != 0 && data_ != 0; }
  uint64_t code_address() const { return code_; }
  uint64_t data_address() const { return data_; }
  phx::GuestThread& thread() { return thread_; }
  phx::Engine* engine() { return engine_.get(); }

  // Writes `code` at the start of the code page (zeroed otherwise) and resets
  // the register file.  x28 is set to the data page by the caller when needed.
  void Load(const std::vector<uint32_t>& code) {
    std::memset(reinterpret_cast<void*>(code_), 0, kCodePage);
    std::memcpy(reinterpret_cast<void*>(code_), code.data(), code.size() * sizeof(uint32_t));
    std::memset(reinterpret_cast<void*>(data_), 0, kDataPage);
    thread_.cpu = phx::CpuContext{};
    thread_.cpu.pc = code_;
    // Rewriting guest code is only visible to the JIT after a cache invalidation
    // (that is what the host's mmap/mprotect hook is for, see DESIGN.md); every
    // test program here is written behind the engine's back.
    if (engine_) engine_->Invalidate(code_, code.size() * sizeof(uint32_t));
  }

  void ResetRegisters() {
    const uint64_t sp = thread_.cpu.sp;
    const uint64_t tpidr = thread_.cpu.tpidr;
    thread_.cpu = phx::CpuContext{};
    thread_.cpu.pc = code_;
    thread_.cpu.sp = sp;
    thread_.cpu.tpidr = tpidr;
  }

  // Runs the current program, following Stop::Yield until something else
  // happens or `max_calls` Run() calls were made.
  phx::EngineResult RunUntilStop(uint32_t budget = 20000, int max_calls = 64) {
    phx::EngineResult result;
    for (int call = 0; call < max_calls; ++call) {
      result = engine_->Run(thread_, budget);
      if (result.reason != phx::Stop::Yield) break;
    }
    return result;
  }

  uint64_t LoadWord(uint64_t offset) const {
    uint64_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(data_ + offset), sizeof value);
    return value;
  }

 private:
  static constexpr uint64_t kCodePage = 4096;
  static constexpr uint64_t kDataPage = 4096;
  static constexpr uint64_t kCodeSize = kCodePage * 4;
  static constexpr uint64_t kDataSize = kDataPage * 4;

  uint64_t code_ = 0;
  uint64_t data_ = 0;
  phx::GuestThread thread_;
  std::unique_ptr<phx::Engine> engine_;
};

char g_detail[512];

const char* Detail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
const char* Detail(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(g_detail, sizeof g_detail, fmt, args);
  va_end(args);
  return g_detail;
}

// ---------------------------------------------------------------------------
// The tests.

// movz/movk build a 64-bit immediate from 16-bit halves; add and sub then
// operate on it.
void TestImmediatesAndArithmetic(Guest& guest) {
  Program p;
  EmitLoadImm64(p.code, 0, 0x1234'5678'9ABC'DEF0ull);
  p.code.push_back(a64::Movz(1, 0x0102));
  p.code.push_back(a64::Movk(1, 0x0304, 16));
  p.code.push_back(a64::Add(2, 0, 1));  // x2 = x0 + x1
  p.code.push_back(a64::Sub(3, 0, 1));  // x3 = x0 - x1
  p.code.push_back(a64::Mov(4, 3));     // x4 = x3
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  const phx::CpuContext& cpu = guest.thread().cpu;
  const uint64_t x0 = 0x1234'5678'9ABC'DEF0ull;
  const uint64_t x1 = 0x0000'0000'0304'0102ull;
  const bool ok = result.reason == phx::Stop::Svc && cpu.x[0] == x0 && cpu.x[1] == x1 &&
                  cpu.x[2] == x0 + x1 && cpu.x[3] == x0 - x1 && cpu.x[4] == x0 - x1;
  Report(ok, "movz/movk + add/sub/mov",
         ok ? Detail("x0=%016" PRIx64 " x2=x0+x1 x3=x0-x1", cpu.x[0])
            : Detail("reason=%u x0=%016" PRIx64 " x1=%016" PRIx64 " x2=%016" PRIx64 " x3=%016" PRIx64,
                     static_cast<unsigned>(result.reason), cpu.x[0], cpu.x[1], cpu.x[2], cpu.x[3]));
}

// str/ldr round-trip through the data page, 64-bit and 32-bit.
void TestLoadStore(Guest& guest) {
  Program p;
  EmitLoadImm64(p.code, 28, guest.data_address());
  EmitLoadImm64(p.code, 0, 0xFEDC'BA98'7654'3210ull);
  p.code.push_back(a64::Str64(0, 28, 0));
  p.code.push_back(a64::Ldr64(2, 28, 0));
  p.code.push_back(a64::Str32(0, 28, 8));   // only the low 32 bits
  p.code.push_back(a64::Ldr32(3, 28, 8));
  p.code.push_back(a64::Ldr64(4, 28, 8));   // zero extended by the 32-bit store
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  const phx::CpuContext& cpu = guest.thread().cpu;
  const bool ok = result.reason == phx::Stop::Svc && guest.LoadWord(0) == 0xFEDC'BA98'7654'3210ull &&
                  cpu.x[2] == 0xFEDC'BA98'7654'3210ull && cpu.x[3] == 0x7654'3210u &&
                  cpu.x[4] == 0x7654'3210ull;
  Report(ok, "ldr/str 64-bit + 32-bit",
         ok ? Detail("mem[0]=%016" PRIx64 " x2=%016" PRIx64 " x3=%08" PRIx32,
                     guest.LoadWord(0), cpu.x[2], static_cast<uint32_t>(cpu.x[3]))
            : Detail("reason=%u mem[0]=%016" PRIx64 " x2=%016" PRIx64 " x3=%016" PRIx64,
                     static_cast<unsigned>(result.reason), guest.LoadWord(0), cpu.x[2], cpu.x[3]));
}

// b over an instruction, bl into a leaf that returns with ret, and both
// conditional branches.
void TestBranches(Guest& guest) {
  Program p;
  // 0: movz x0, #0
  p.code.push_back(a64::Movz(0, 0));
  // 1: b +8  -> skip instruction 2
  p.code.push_back(a64::B(8));
  // 2: movz x0, #0xBAD (skipped)
  p.code.push_back(a64::Movz(0, 0xBAD));
  // 3: cbz x0, +8  (taken: x0 == 0, jumps over instruction 4)
  p.code.push_back(a64::Cbz(0, 8));
  // 4: movz x0, #0xBAD (skipped)
  p.code.push_back(a64::Movz(0, 0xBAD));
  // 5: movz x0, #1
  p.code.push_back(a64::Movz(0, 1));
  // 6: cmp x0, #? -- compare against a register: setup x5 = 1
  p.code.push_back(a64::Movz(5, 1));
  // 7: cmp x0, x5
  p.code.push_back(a64::Cmp(0, 5));
  // 8: b.ne +8 (not taken when equal)
  p.code.push_back(a64::BCond(a64::kCondNe, 8));
  // 9: bl +16 -> instruction 13 (leaf)
  p.code.push_back(a64::Bl(16));
  // 10: b +20 -> instruction 15 (past the leaf's ret at 14)
  p.code.push_back(a64::B(20));
  // 11: movz x0, #0xBAD (skipped by both branches)
  p.code.push_back(a64::Movz(0, 0xBAD));
  // 12: movz x0, #0xBAD (skipped)
  p.code.push_back(a64::Movz(0, 0xBAD));
  // 13: leaf: movz x6, #0x77 ; ret
  p.code.push_back(a64::Movz(6, 0x77));
  p.code.push_back(a64::Ret());
  // 15: svc #0
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  const phx::CpuContext& cpu = guest.thread().cpu;
  const bool ok = result.reason == phx::Stop::Svc && cpu.x[0] == 1 && cpu.x[6] == 0x77 &&
                  cpu.x[30] == guest.code_address() + 10 * 4;
  Report(ok, "b/bl/ret + cbz/cmp+b.cond",
         ok ? Detail("x0=%" PRIu64 " x6=%" PRIu64 " lr=code+%d", cpu.x[0], cpu.x[6],
                     static_cast<int>(cpu.x[30] - guest.code_address()))
            : Detail("reason=%u x0=%016" PRIx64 " x6=%016" PRIx64 " lr=%016" PRIx64,
                     static_cast<unsigned>(result.reason), cpu.x[0], cpu.x[6], cpu.x[30]));
}

// svc #0 must leave pc on the svc instruction so the host can do pc+4.
void TestSvcStops(Guest& guest) {
  Program p;
  p.code.push_back(a64::Movz(0, 0x5A));  // x0 = 0x5a, the "syscall number" slot is x8 in the host
  p.code.push_back(a64::Svc(0));
  p.code.push_back(a64::Movz(0, 0xBAD));
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  const uint64_t svc_pc = guest.code_address() + 4;
  bool ok = result.reason == phx::Stop::Svc && result.immediate == 0 && guest.thread().cpu.pc == svc_pc &&
            guest.thread().cpu.x[0] == 0x5A;
  // Resuming from the reported pc must execute the following instruction, which
  // is exactly what host/src/cpu.cpp does (pc += 4 before continuing).
  if (ok) {
    guest.thread().cpu.pc = svc_pc + 4;
    const phx::EngineResult second = guest.RunUntilStop();
    ok = second.reason == phx::Stop::Svc && second.immediate == 0 &&
         guest.thread().cpu.pc == guest.code_address() + 3 * 4 && guest.thread().cpu.x[0] == 0xBAD;
  }
  Report(ok, "svc #0 -> Stop::Svc, pc on the svc",
         Detail("reason=%u imm=%u pc=code+%" PRIu64, static_cast<unsigned>(result.reason), result.immediate,
                guest.thread().cpu.pc - guest.code_address()));
}

// svc #3 is the hostcall gate; the engine only has to report the immediate.
void TestSvcHostcall(Guest& guest) {
  Program p;
  p.code.push_back(a64::Movz(17, 0x42));  // x17 = hostcall name pointer
  p.code.push_back(a64::Svc(3));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  const bool ok = result.reason == phx::Stop::Svc && result.immediate == 3 &&
                  guest.thread().cpu.pc == guest.code_address() + 4 && guest.thread().cpu.x[17] == 0x42;
  Report(ok, "svc #3 -> Stop::Svc imm=3",
         Detail("reason=%u imm=%u pc=code+%" PRIu64, static_cast<unsigned>(result.reason), result.immediate,
                guest.thread().cpu.pc - guest.code_address()));
}

// A load from an address outside the guest arena must come back as
// Stop::MemoryFault with that address, and pc must be left on the load so the
// host can map the page and retry.
void TestUnmappedDataFault(Guest& guest) {
  Program p;
  EmitLoadImm64(p.code, 1, kArenaBase + kArenaSize + 0x1000);  // outside the arena
  p.code.push_back(a64::Ldr64(0, 1, 0));
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  const phx::EngineResult result = guest.RunUntilStop();
  // EmitLoadImm64 emits 1..4 movz/movk words, so the load is always the
  // second-to-last instruction of the program.
  const uint64_t faulting_instruction = guest.code_address() + (p.code.size() - 2) * 4;
  const bool ok = result.reason == phx::Stop::MemoryFault && result.address == kArenaBase + kArenaSize + 0x1000 &&
                  guest.thread().cpu.pc == faulting_instruction;
  Report(ok, "unmapped ldr -> Stop::MemoryFault",
         Detail("reason=%u exc=%u addr=%016" PRIx64 " pc=code+%" PRIu64, static_cast<unsigned>(result.reason),
                result.immediate, result.address, guest.thread().cpu.pc - guest.code_address()));
}

// Fetching from an unmapped page is the same stop, reported at the pc.
void TestUnmappedFetchFault(Guest& guest) {
  Program p;
  p.code.push_back(a64::Nop());
  guest.Load(p.code);
  const uint64_t bad_pc = kArenaBase + kArenaSize + 0x8000;
  guest.thread().cpu.pc = bad_pc;

  const phx::EngineResult result = guest.RunUntilStop();
  const bool ok = result.reason == phx::Stop::MemoryFault && result.address == bad_pc &&
                  guest.thread().cpu.pc == bad_pc;
  Report(ok, "unmapped fetch -> Stop::MemoryFault",
         Detail("reason=%u addr=%016" PRIx64 " pc=%016" PRIx64, static_cast<unsigned>(result.reason),
                result.address, guest.thread().cpu.pc));
}

// TPIDR_EL0 is the guest TLS pointer; the JIT reads and writes it through the
// UserConfig pointer, i.e. straight into CpuContext::tpidr.
void TestTpidr(Guest& guest) {
  Program p;
  p.code.push_back(a64::MrsTpidrEl0(0));  // x0 = tpidr_el0
  EmitLoadImm64(p.code, 1, 0x00C0'FFEE'1234'5678ull);
  p.code.push_back(a64::MsrTpidrEl0(1));  // tpidr_el0 = x1
  p.code.push_back(a64::MrsTpidrEl0(2));  // x2 = tpidr_el0
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);
  guest.thread().cpu.tpidr = 0x0000'FFFF'DEAD'BEEFull;

  const phx::EngineResult result = guest.RunUntilStop();
  const phx::CpuContext& cpu = guest.thread().cpu;
  const bool ok = result.reason == phx::Stop::Svc && cpu.x[0] == 0x0000'FFFF'DEAD'BEEFull &&
                  cpu.x[2] == 0x00C0'FFEE'1234'5678ull && cpu.tpidr == 0x00C0'FFEE'1234'5678ull;
  Report(ok, "tpidr_el0 read/write",
         Detail("x0=%016" PRIx64 " x2=%016" PRIx64 " tpidr=%016" PRIx64, cpu.x[0], cpu.x[2], cpu.tpidr));
}

// Undefined encodings and brk must be distinguishable stops.
void TestUndefinedAndBreakpoint(Guest& guest) {
  Program undefined;
  undefined.code.push_back(a64::Udf());
  // The UDF word has no decoder entry in Dynarmic's A64 table, so it becomes an
  // interpreter term. The trailing svc keeps the block from translating onwards
  // into the zero-filled tail of the page (which would run off the mapping and
  // surface as a fetch fault instead).
  undefined.code.push_back(a64::Svc(0));
  guest.Load(undefined.code);
  const phx::EngineResult udf = guest.RunUntilStop();
  const bool udf_ok = udf.reason == phx::Stop::Undefined && guest.thread().cpu.pc == guest.code_address();
  Report(udf_ok, "udf -> Stop::Undefined",
         Detail("reason=%u exc=%u addr=%016" PRIx64 " pc=code+%" PRIu64, static_cast<unsigned>(udf.reason),
                udf.immediate, udf.address, guest.thread().cpu.pc - guest.code_address()));

  Program brk;
  brk.code.push_back(a64::Brk(0x1234));
  guest.Load(brk.code);
  const phx::EngineResult bp = guest.RunUntilStop();
  const bool brk_ok = bp.reason == phx::Stop::Breakpoint && guest.thread().cpu.pc == guest.code_address();
  Report(brk_ok, "brk -> Stop::Breakpoint",
         Detail("reason=%u pc=code+%" PRIu64, static_cast<unsigned>(bp.reason),
                guest.thread().cpu.pc - guest.code_address()));
}

// A guest that never stops must still return to the host after roughly the
// block budget, otherwise the host loop (and signal delivery) would starve.
void TestBlockBudget(Guest& guest) {
  Program p;
  p.code.push_back(a64::B(0));  // branch to self
  guest.Load(p.code);

  const phx::EngineResult result = guest.engine()->Run(guest.thread(), 1000);
  const bool ok = result.reason == phx::Stop::Yield && result.immediate >= 900 && result.immediate <= 1200 &&
                  guest.thread().cpu.pc == guest.code_address();
  Report(ok, "block budget -> Stop::Yield",
         Detail("reason=%u ticks=%u pc=code+%" PRIu64, static_cast<unsigned>(result.reason), result.immediate,
                guest.thread().cpu.pc - guest.code_address()));
}

// Code rewritten at run time is only visible after Invalidate().
void TestInvalidate(Guest& guest) {
  Program p;
  p.code.push_back(a64::Movz(0, 1));
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);

  phx::EngineResult first = guest.RunUntilStop();
  const bool first_ok = first.reason == phx::Stop::Svc && guest.thread().cpu.x[0] == 1;

  guest.ResetRegisters();
  const uint32_t patched = a64::Movz(0, 2);
  std::memcpy(reinterpret_cast<void*>(guest.code_address()), &patched, sizeof patched);
  guest.engine()->Invalidate(guest.code_address(), sizeof patched);

  const phx::EngineResult second = guest.RunUntilStop();
  const bool ok = first_ok && second.reason == phx::Stop::Svc && guest.thread().cpu.x[0] == 2;
  Report(ok, "Invalidate() picks up rewritten code",
         Detail("first stop ok=%d, x0 after=%016" PRIx64, first_ok ? 1 : 0, guest.thread().cpu.x[0]));
}

// LDXR/STXR must go through the exclusive monitor and perform a real
// compare-and-swap: stxr reports 0 (success) and the store lands.
void TestExclusiveMonitor(Guest& guest) {
  Program p;
  // x1 = data page
  EmitLoadImm64(p.code, 1, guest.data_address());
  p.code.push_back(a64::Ldxr64(0, 1));
  p.code.push_back(a64::AddImm(0, 0, 5));
  p.code.push_back(a64::Stxr64(2, 0, 1));
  p.code.push_back(a64::Svc(0));
  guest.Load(p.code);
  *reinterpret_cast<uint64_t*>(guest.data_address()) = 100;

  const phx::EngineResult result = guest.RunUntilStop();
  const phx::CpuContext& cpu = guest.thread().cpu;
  const uint64_t stored = *reinterpret_cast<uint64_t*>(guest.data_address());
  const bool ok = result.reason == phx::Stop::Svc && cpu.x[2] == 0 && stored == 105;
  Report(ok, "ldxr/stxr exclusive monitor",
         Detail("status=%" PRIu64 " mem=%" PRIu64 " x0=%" PRIu64, cpu.x[2], stored, cpu.x[0]));
}

// Interrupt() has to break out of a running guest and read as a plain yield.
void TestInterrupt(Guest& guest) {
  Program p;
  p.code.push_back(a64::B(0));
  guest.Load(p.code);
  guest.engine()->Interrupt();
  const phx::EngineResult result = guest.engine()->Run(guest.thread(), 20000);
  guest.engine()->ClearInterrupt();
  const phx::EngineResult after = guest.engine()->Run(guest.thread(), 100);
  const bool ok = result.reason == phx::Stop::Yield && after.reason == phx::Stop::Yield;
  Report(ok, "Interrupt() breaks a run",
         Detail("first=%u (ticks %u) after clear=%u", static_cast<unsigned>(result.reason), result.immediate,
                static_cast<unsigned>(after.reason)));
}

}  // namespace

int main() {
  std::printf("phx dynarmic engine self test\n");
  std::printf("-----------------------------\n");

  Guest guest;
  if (!guest.ok()) {
    std::printf("FAIL   guest machine setup\n");
    return 1;
  }
  std::printf("guest arena %016" PRIx64 "-%016" PRIx64 ", code %016" PRIx64 ", data %016" PRIx64 "\n\n",
              kArenaBase, kArenaBase + kArenaSize, guest.code_address(), guest.data_address());

  TestImmediatesAndArithmetic(guest);
  TestLoadStore(guest);
  TestBranches(guest);
  TestSvcStops(guest);
  TestSvcHostcall(guest);
  TestUnmappedDataFault(guest);
  TestUnmappedFetchFault(guest);
  TestTpidr(guest);
  TestUndefinedAndBreakpoint(guest);
  TestBlockBudget(guest);
  TestInvalidate(guest);
  TestExclusiveMonitor(guest);
  TestInterrupt(guest);

  std::printf("\n%d passed, %d failed, %d total\n", g_passed, g_failed, g_passed + g_failed);
  return g_failed == 0 ? 0 : 1;
}
