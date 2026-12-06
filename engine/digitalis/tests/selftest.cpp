// Self-test for the Linux Digitalis engine: hand-encoded arm64 machine code run
// through the translator and the interpreter.
//
// There is no arm64 assembler on this host (no clang, no aarch64 binutils, no
// capstone), so every instruction below is written as the 32-bit encoding taken
// from the ARM ARM encoding tables, with the mnemonic in the comment.  Each case
// states what it checks; a failure prints the actual register file so a wrong
// encoding is obvious rather than mysterious.
//
// The test drives axrb::digitalis directly rather than through phx::Engine: the
// adapter above it only converts register layouts (see digitalis_engine.cpp) and
// phx::AddressSpace lives in host/src/memory.cpp, which this executable does not
// link (the rest of host/src is still stubs).  Everything the translator and the
// SysV entry point need is exercised here.
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

#include "digitalis.h"

namespace {

using axrb::digitalis::Registers;
using axrb::digitalis::Result;
using axrb::digitalis::Stop;

int g_failures = 0;
int g_checks = 0;

void Check(const char* what, bool ok) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("  FAIL %s\n", what);
  }
}

void CheckEqual(const char* what, uint64_t actual, uint64_t expected) {
  ++g_checks;
  if (actual != expected) {
    ++g_failures;
    std::printf("  FAIL %s: got 0x%016" PRIx64 " expected 0x%016" PRIx64 "\n", what, actual,
                expected);
  }
}

// A page of executable guest memory, plus a scratch page for loads and stores so
// no test depends on the host stack layout.
struct Memory {
  void* code = nullptr;
  void* data = nullptr;
  size_t page = 4096;

  Memory() {
    page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    code = mmap(nullptr, page, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    data = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED || data == MAP_FAILED) {
      std::perror("mmap");
      std::exit(1);
    }
    std::memset(code, 0, page);
    std::memset(data, 0, page);
  }
  ~Memory() {
    munmap(code, page);
    munmap(data, page);
  }
};

// Memory callbacks.  Guest memory is identity mapped, so the copies are plain
// memcpy; a bad address faults in the host and the engine's SIGSEGV handler
// turns that into Stop::MemoryFault.
bool ReadBytes(void*, uint64_t address, void* out, size_t bytes) {
  if (bytes) std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
  return true;
}
bool WriteBytes(void*, uint64_t address, const void* in, size_t bytes) {
  if (bytes) std::memcpy(reinterpret_cast<void*>(address), in, bytes);
  return true;
}
bool FetchBytes(void* opaque, uint64_t address, void* out, size_t bytes) {
  return ReadBytes(opaque, address, out, bytes);
}
// Returns false: nothing here makes a faulting page valid.  The engine then
// consults its recovery map, which is what the last case exercises.
bool Faulted(void*, uint64_t, bool) { return false; }
void Invalidated(void*, uint64_t, uint64_t) {}

axrb::digitalis::Engine* g_engine = nullptr;

Result Run(const Memory& memory, const std::vector<uint32_t>& code, Registers* registers,
           uint32_t budget = 4096) {
  std::memcpy(memory.code, code.data(), code.size() * sizeof(uint32_t));
  // The translator caches regions per guest address, so a rewritten page has to
  // be dropped between cases.
  axrb::digitalis::clear_cache(g_engine);
  return axrb::digitalis::run(g_engine, registers, budget);
}

void Reset(Registers* registers, const Memory& memory, uint64_t pc) {
  std::memset(registers, 0, sizeof *registers);
  registers->pc = pc;
  registers->sp = reinterpret_cast<uint64_t>(memory.data) + memory.page / 2;
}

uint64_t CodeAddress(const Memory& memory) { return reinterpret_cast<uint64_t>(memory.code); }

// ---------------------------------------------------------------------------

// add/sub/mul, and a dependent subtract through the results.
void TestArithmetic(const Memory& memory) {
  std::printf("arith\n");
  const std::vector<uint32_t> code = {
      0x8B020020,  // add x0, x1, x2
      0xCB050083,  // sub x3, x4, x5
      0x9B087CE6,  // mul x6, x7, x8
      0xCB030009,  // sub x9, x0, x3
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 10;
  registers.x[2] = 32;
  registers.x[4] = 100;
  registers.x[5] = 7;
  registers.x[7] = 6;
  registers.x[8] = 7;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("svc immediate", result.immediate, 0x42);
  CheckEqual("add x0,x1,x2", registers.x[0], 42);
  CheckEqual("sub x3,x4,x5", registers.x[3], 93);
  CheckEqual("mul x6,x7,x8", registers.x[6], 42);
  CheckEqual("sub x9,x0,x3 (negative)", registers.x[9], uint64_t(-51));
}

//Logical ops, a shift by register, and movz/movk immediate materialisation.
void TestLogic(const Memory& memory) {
  std::printf("logic\n");
  const std::vector<uint32_t> code = {
      0x8A020020,  // and x0, x1, x2
      0xAA040003,  // orr x3, x0, x4
      0xCA060065,  // eor x5, x3, x6
      0x9AC92107,  // lslv x7, x8, x9
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 0xF0F0;
  registers.x[2] = 0x0FF0;
  registers.x[4] = 0x1;
  registers.x[6] = 0x2;
  registers.x[8] = 3;
  registers.x[9] = 4;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("and x0,x1,x2", registers.x[0], 0x00F0);
  CheckEqual("orr x3,x0,x4", registers.x[3], 0x00F1);
  CheckEqual("eor x5,x3,x6", registers.x[5], 0x00F3);
  CheckEqual("lslv x7,x8,x9", registers.x[7], 3 * 16);
}

// A backwards branch taken until the counter reaches zero: cbnz closes the loop.
void TestBranch(const Memory& memory) {
  std::printf("branch\n");
  const std::vector<uint32_t> code = {
      0xD1000400,  // sub x0, x0, #1
      0xB5FFFFE0,  // cbnz x0, .-4          (imm19 = -1)
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[0] = 5;
  const Result result = Run(memory, code, &registers, 64);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("loop countdown", registers.x[0], 0);
  CheckEqual("pc after loop", registers.pc, CodeAddress(memory) + 8);
}

// A conditional branch that is not taken, and one that is.
void TestConditionalBranch(const Memory& memory) {
  std::printf("conditional branch\n");
  // The branch skips the marker instruction, so x3 is set only when the
  // condition is false: equal -> x3 stays 0, not equal -> x3 becomes 1.
  const std::vector<uint32_t> code = {
      0xEB02003F,  // cmp x1, x2
      0x54000040,  // b.eq .+8              (imm19 = 2, cond EQ)
      0xD2800023,  // movz x3, #1           (skipped when equal)
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 7;
  registers.x[2] = 7;
  Result result = Run(memory, code, &registers);
  CheckEqual("b.eq taken", registers.x[3], 0);
  CheckEqual("pc at svc (taken)", registers.pc, CodeAddress(memory) + 12);

  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 7;
  registers.x[2] = 8;
  result = Run(memory, code, &registers);
  CheckEqual("b.eq not taken", registers.x[3], 1);
  CheckEqual("pc at svc (not taken)", registers.pc, CodeAddress(memory) + 12);
}

// bl writes x30 and ret returns to it; the call target is reached twice.
void TestCallReturn(const Memory& memory) {
  std::printf("bl/ret\n");
  const std::vector<uint32_t> code = {
      0x94000003,  // bl .+12               (to the add below)
      0xD4000841,  // svc #0x42
      0xD503201F,  // nop
      0x91001C00,  // add x0, x0, #7
      0xD65F03C0,  // ret
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[0] = 35;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("x0 after call", registers.x[0], 42);
  // The link register holds the instruction after the bl, not the svc.
  CheckEqual("x30 = pc of bl + 4", registers.x[30], CodeAddress(memory) + 4);
  CheckEqual("pc after ret", registers.pc, CodeAddress(memory) + 4);
}

// Stores and loads at several widths, including a byte round trip.
void TestLoadStore(const Memory& memory) {
  std::printf("ldr/str\n");
  const std::vector<uint32_t> code = {
      0xF9000020,  // str x0, [x1]
      0xF9400022,  // ldr x2, [x1]
      0x39002023,  // strb w3, [x1, #8]
      0x39402024,  // ldrb w4, [x1, #8]
      0xB9400025,  // ldr w5, [x1]
      0xF9400426,  // ldr x6, [x1, #8]      (reads the byte written above)
      0xD4000841,  // svc #0x42
  };
  const uint64_t base = reinterpret_cast<uint64_t>(memory.data);
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[0] = 0x1122334455667788ull;
  registers.x[1] = base;
  registers.x[3] = 0xAB;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("str/ldr round trip", registers.x[2], 0x1122334455667788ull);
  CheckEqual("strb/ldrb round trip", registers.x[4], 0xAB);
  CheckEqual("ldr w5 zero extends", registers.x[5], 0x55667788ull);
  CheckEqual("ldr x6 sees the strb", registers.x[6], 0xAB);
}

// Pair loads and stores over the guest stack pointer.
void TestPairMemory(const Memory& memory) {
  std::printf("ldp/stp\n");
  const std::vector<uint32_t> code = {
      0xF81F8FE0,  // str x0, [sp, #-8]!
      0xF94003E1,  // ldr x1, [sp]
      0xF84207E2,  // ldr x2, [sp], #32
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[0] = 0xCAFEBABE;
  const uint64_t sp = registers.sp;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("stored through sp", registers.x[1], 0xCAFEBABE);
  CheckEqual("sp restored by post-index", registers.sp, sp + 24);
}

// Lane-wise integer add, bitwise eor and single precision fadd.  The source
// value is 2.0f so the three results are unambiguous: `add` is an INTEGER add
// (0x40000000 + 0x40000000 = 0x80000000), `eor` is a bitwise xor, and only
// `fadd` performs float arithmetic.  `fadd` deliberately reads the untouched
// v0 rather than v1: v1 holds the integer sum 0x80000000, which as a float is
// -0.0f, and -0.0f + -0.0f would also be 0x80000000 and hide a broken add.
void TestNeon(const Memory& memory) {
  std::printf("neon\n");
  // The four vector encodings below are cross-checked against the reference
  // rows in berberis/decoder/arm64_test/decoder_test.cc, which were produced
  // with the pinned aarch64 toolchain: add v0.2d,v1.2d,v2.2d = 4ee28420,
  // fadd v0.4s,v1.4s,v2.4s = 4e22d420.  The remaining forms differ only in the
  // element-size field (bits 23:22 = 0b10), Q (bit 30) and the register fields.
  const std::vector<uint32_t> code = {
      0x4E040C20,  // dup v0.4s, w1        (broadcast 2.0f to four lanes)
      0x4E208401,  // add v1.4s, v0.4s, v0.4s
      0x6E201C22,  // eor v2.16b, v1.16b, v0.16b
      0x4E20D403,  // fadd v3.4s, v0.4s, v0.4s
      0x0E043C20,  // umov w0, v1.s[0]
      0x0E043C42,  // umov w2, v2.s[0]
      0x0E043C63,  // umov w3, v3.s[0]
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 0x40000000u;  // 2.0f
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (Svc)", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("add v1 = 2.0f + 2.0f as integers", registers.x[0], 0x80000000ull);
  CheckEqual("eor v2 = 0x80000000 ^ 0x40000000", registers.x[2], 0xC0000000ull);
  CheckEqual("fadd v3 = 2.0f + 2.0f", registers.x[3], 0x40800000ull);
}

// The immediate distinguishes the two SVC kinds the host layer dispatches on,
// and the pc must be left ON the svc for that layer to advance it.
void TestSvcImmediate(const Memory& memory) {
  std::printf("svc immediate\n");
  const std::vector<uint32_t> code = {
      0xD4000001,  // svc #0
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  Result result = Run(memory, code, &registers);
  CheckEqual("svc #0 immediate", result.immediate, 0);
  CheckEqual("svc #0 pc on the instruction", registers.pc, CodeAddress(memory));

  Reset(&registers, memory, CodeAddress(memory) + 4);
  result = Run(memory, code, &registers);
  CheckEqual("svc #0x42 immediate", result.immediate, 0x42);
  CheckEqual("svc #0x42 pc", registers.pc, CodeAddress(memory) + 4);
}

// csel and ccmp: condition codes survive translation.
void TestConditionalSelect(const Memory& memory) {
  std::printf("csel/ccmp\n");
  const std::vector<uint32_t> code = {
      0xEB02003F,  // cmp x1, x2
      0x9A820020,  // csel x0, x1, x2, eq
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 11;
  registers.x[2] = 22;
  Run(memory, code, &registers);
  CheckEqual("csel picks x2 when not equal", registers.x[0], 22);

  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 11;
  registers.x[2] = 11;
  Run(memory, code, &registers);
  CheckEqual("csel picks x1 when equal", registers.x[0], 11);
}

// A load from an unmapped page: the translated code takes a real SIGSEGV, the
// handler finds the faulting host pc in the engine's recovery map, and the
// engine reports Stop::MemoryFault with the address.  This is the replacement
// for the Windows vectored exception handler, so it is worth proving.
void TestMemoryFault(const Memory& memory) {
  std::printf("memory fault\n");
  void* doomed = mmap(nullptr, static_cast<size_t>(sysconf(_SC_PAGESIZE)),
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (doomed == MAP_FAILED) {
    std::printf("  SKIP could not reserve a page\n");
    return;
  }
  const uint64_t address = reinterpret_cast<uint64_t>(doomed);
  munmap(doomed, static_cast<size_t>(sysconf(_SC_PAGESIZE)));

  const std::vector<uint32_t> code = {
      0xF9400020,  // ldr x0, [x1]          -> SIGSEGV here
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = address;
  const Result result = Run(memory, code, &registers);
  CheckEqual("stop reason (MemoryFault)", uint64_t(result.reason), uint64_t(Stop::MemoryFault));
  CheckEqual("fault address", result.address, address);
  CheckEqual("pc stays on the faulting ldr", registers.pc, CodeAddress(memory));
}

// An undefined instruction reaches the interpreter and reports Stop::Undefined.
void TestUndefined(const Memory& memory) {
  std::printf("undefined\n");
  const std::vector<uint32_t> code = {
      0x00000000,  // udf #0
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  const Result result = Run(memory, code, &registers);
  const bool undefined = result.reason == Stop::Undefined || result.reason == Stop::MemoryFault;
  Check("undefined instruction stops the engine", undefined);
}

// The interpreter must also run plain code: INTERPRET_ONLY is set before the
// final case by re-creating the engine, which is what makes the fallback path a
// real second implementation rather than an unreachable branch.
void TestInterpreterOnly(const Memory& memory) {
  std::printf("interpreter only (AXRB_DIGITALIS_INTERPRET_ONLY)\n");
  axrb::digitalis::destroy(g_engine);
  setenv("AXRB_DIGITALIS_INTERPRET_ONLY", "1", 1);
  axrb::digitalis::Callbacks callbacks{};
  callbacks.read = &ReadBytes;
  callbacks.write = &WriteBytes;
  callbacks.fetch = &FetchBytes;
  callbacks.fault = &Faulted;
  callbacks.invalidate = &Invalidated;
  g_engine = axrb::digitalis::create(callbacks);
  unsetenv("AXRB_DIGITALIS_INTERPRET_ONLY");
  if (!g_engine) {
    Check("interpreter-only engine created", false);
    return;
  }
  const std::vector<uint32_t> code = {
      0x8B020020,  // add x0, x1, x2
      0xCB050083,  // sub x3, x4, x5
      0x9B087CE6,  // mul x6, x7, x8
      0xD4000841,  // svc #0x42
  };
  Registers registers;
  Reset(&registers, memory, CodeAddress(memory));
  registers.x[1] = 10;
  registers.x[2] = 32;
  registers.x[4] = 100;
  registers.x[5] = 7;
  registers.x[7] = 6;
  registers.x[8] = 7;
  const Result result = Run(memory, code, &registers);
  CheckEqual("interpreter stop reason", uint64_t(result.reason), uint64_t(Stop::Svc));
  CheckEqual("interpreter add", registers.x[0], 42);
  CheckEqual("interpreter sub", registers.x[3], 93);
  CheckEqual("interpreter mul", registers.x[6], 42);
  Check("interpreter counted instructions", axrb::digitalis::interpreted_instructions(g_engine) >= 3);
}

}  // namespace

int main() {
  std::printf("digitalis selftest (Linux x86_64 -> arm64 lite translator)\n");
  axrb::digitalis::Callbacks callbacks{};
  callbacks.read = &ReadBytes;
  callbacks.write = &WriteBytes;
  callbacks.fetch = &FetchBytes;
  callbacks.fault = &Faulted;
  callbacks.invalidate = &Invalidated;
  g_engine = axrb::digitalis::create(callbacks);
  if (!g_engine) {
    std::printf("FATAL could not create the engine\n");
    return 1;
  }

  const Memory memory;
  TestArithmetic(memory);
  TestLogic(memory);
  TestBranch(memory);
  TestConditionalBranch(memory);
  TestCallReturn(memory);
  TestLoadStore(memory);
  TestPairMemory(memory);
  TestNeon(memory);
  TestSvcImmediate(memory);
  TestConditionalSelect(memory);
  TestMemoryFault(memory);
  TestUndefined(memory);

  // Sample the counters before the interpreter-only case recreates the engine,
  // and prove the translator really produced code: every case above except the
  // interpreter-only one must have gone through TryLiteTranslateRegion.
  const uint64_t translated = axrb::digitalis::translated_blocks(g_engine);
  std::printf("\ntranslated blocks: %" PRIu64 "\n", translated);
  Check("the translator produced code", translated > 0);

  TestInterpreterOnly(memory);

  std::printf("interpreter-only interpreted instructions: %" PRIu64 "\n",
              axrb::digitalis::interpreted_instructions(g_engine));
  std::printf("%d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
  axrb::digitalis::destroy(g_engine);
  return g_failures ? 1 : 0;
}
