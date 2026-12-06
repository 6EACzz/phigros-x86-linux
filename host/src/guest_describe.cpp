#include "guest_describe.h"

#include <cstdio>
#include <fstream>

std::string DescribeGuestAddress(uint64_t addr) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {0};
    if (std::sscanf(line.c_str(), "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
    if (addr < lo || addr >= hi) continue;
    const std::string::size_type sp = line.find(' ');
    std::string path;
    const std::string::size_type slash = line.find('/');
    const std::string::size_type bracket = line.find('[');
    if (slash != std::string::npos) path = line.substr(slash);
    else if (bracket != std::string::npos) path = line.substr(bracket);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%llx+0x%llx|", lo, (unsigned long long)(addr - lo));
    (void)sp;
    return std::string(buf) + line.substr(0, 90);
  }
  return "?";
}

std::string DescribeGuestModule(uint64_t addr, uint64_t* base) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {0};
    if (std::sscanf(line.c_str(), "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
    if (addr < lo || addr >= hi) continue;
    const std::string::size_type slash = line.find('/');
    if (base) *base = lo;
    if (slash != std::string::npos) return line.substr(slash);
    // Compressed area: name the owning region as best we can (bss of the last
    // file-backed map above us, else the anonymous arena tag).
    (void)0;
    const std::string::size_type bracket = line.find('[');
    return bracket == std::string::npos ? std::string("?") : line.substr(bracket);
  }
  if (base) *base = 0;
  return "?";
}
