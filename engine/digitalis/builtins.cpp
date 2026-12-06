// Runtime support that the translated code and the interpreter link against,
// split out of the engine proper. Derived from the Windows adapter
// (axrb/direct/digitalis/builtins.cpp), whose contents were CRT shims:
// __udivti3, __extendhfsf2 and __truncsfhf2. All three are supplied by libgcc
// on Linux and must not be defined here, or they would shadow the compiler's
// own versions in every translation unit of the project.
//
// What the Linux build does need from the outside world is the host capability
// table: berberis asks `host_platform::kPlatformCapabilities` whether it may
// emit AES, BMI2, AVX2 and the rest, and the answer comes from CPUID and the
// operator's environment.
#include <cpuid.h>
#include <cstdlib>

#include "berberis/runtime_primitives/platform.h"

namespace berberis {
namespace host_platform {

// GCC's <cpuid.h> rather than the Windows adapter's <intrin.h>. One genuine
// difference beyond the call syntax: the Windows build also required
// XSTATE_MASK_AVX because the Win64 ABI makes only the low halves of xmm6-xmm15
// nonvolatile, so VEX code needed the OS to save YMM state around a region.
// Under SysV all sixteen XMM registers are caller-saved and entry.S saves none
// of them, so CPUID plus the operator's opt-out is the whole test.
const PlatformCapabilities kPlatformCapabilities = [] {
  PlatformCapabilities caps{};
  unsigned leaf[4]{};
  if (!__get_cpuid(0, &leaf[0], &leaf[1], &leaf[2], &leaf[3])) return caps;
  const unsigned max_basic = leaf[0];
  caps.kIsAuthenticAMD =
      (leaf[1] == 0x68747541 && leaf[3] == 0x69746e65 && leaf[2] == 0x444d4163) ||
      (leaf[1] == 0x6f677948 && leaf[3] == 0x6e65476e && leaf[2] == 0x656e6975);
  const auto disabled = [](const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0';
  };
  unsigned standard[4]{};
  if (!__get_cpuid(1, &standard[0], &standard[1], &standard[2], &standard[3])) return caps;
  unsigned family = (standard[0] >> 8) & 15;
  if (family == 15) family += (standard[0] >> 20) & 255;
  caps.kHasAES = (standard[2] & (1 << 25)) != 0;
  caps.kHasCLMUL = (standard[2] & 2) != 0;
  caps.kHasSSE3 = (standard[2] & 1) != 0;
  caps.kHasSSSE3 = (standard[2] & (1 << 9)) != 0;
  caps.kHasSSE4_1 = (standard[2] & (1 << 19)) != 0;
  caps.kHasSSE4_2 = (standard[2] & (1 << 20)) != 0;
  caps.kHasPOPCNT = (standard[2] & (1 << 23)) != 0;
  // AVX needs the CPU bit, the kernel bit (OSXSAVE) and XCR0's YMM bit, which
  // is exactly what leaf 1 bits 27, 26 and 28 report.
  const bool avx = (standard[2] & (1 << 27)) && (standard[2] & (1 << 26)) && (standard[2] & (1 << 28)) &&
      !disabled("AXRB_DIGITALIS_DISABLE_AVX");
  caps.kHasAVX = avx;
  caps.kHasFMA = avx && (standard[2] & (1 << 12));
  caps.kHasF16C = avx && (standard[2] & (1 << 29));
  if (!disabled("AXRB_DIGITALIS_DISABLE_EXTENDED_CPU")) {
    if (max_basic >= 7) {
      unsigned extended[4]{};
      __get_cpuid_count(7, 0, &extended[0], &extended[1], &extended[2], &extended[3]);
      caps.kHasAVX2 = avx && (extended[1] & (1 << 5));
      caps.kHasBMI = (extended[1] & (1 << 3)) != 0;
      caps.kHasBMI2 = (extended[1] & (1 << 8)) != 0;
      // Match upstream's tuning: early Zen implements PDEP/PEXT slowly.
      caps.kHasPDEP = caps.kHasBMI2 && (!caps.kIsAuthenticAMD || family >= 0x19);
      caps.kHasSHA = (extended[1] & (1 << 29)) != 0;
    }
    unsigned leaf_max[4]{};
    __get_cpuid(0x80000000u, &leaf_max[0], &leaf_max[1], &leaf_max[2], &leaf_max[3]);
    if (leaf_max[0] >= 0x80000001u) {
      unsigned ext[4]{};
      __get_cpuid(0x80000001u, &ext[0], &ext[1], &ext[2], &ext[3]);
      caps.kHasLZCNT = (ext[2] & (1 << 5)) != 0;
      caps.kHasSSE4a = (ext[2] & (1 << 6)) != 0;
      caps.kHasFMA4 = avx && (ext[2] & (1 << 16));
    }
  }
  return caps;
}();

}  // namespace host_platform
}  // namespace berberis
