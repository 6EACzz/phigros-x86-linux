// Mapping attribution for guest addresses.
//
// Guest addresses are not host symbols, so dladdr cannot name them.  Scanning
// /proc/self/maps is the only way to say "this pc is in libunity.so at
// +0x234bc", which is what every diagnostic in this project prints.
#ifndef PHX_HOST_SRC_GUEST_DESCRIBE_H_
#define PHX_HOST_SRC_GUEST_DESCRIBE_H_

#include <cstdint>
#include <string>

// "<base>+0x<off>|<maps line>" for the mapping containing `addr`, "?" if none.
std::string DescribeGuestAddress(uint64_t addr);

// Module path containing `addr`, with `base` set to that module's load base.
std::string DescribeGuestModule(uint64_t addr, uint64_t* base);

#endif  // PHX_HOST_SRC_GUEST_DESCRIBE_H_
