// <execinfo.h> shim for the arm64 guest at API 21.
//
// bionic has shipped backtrace()/backtrace_symbols() for far longer than it has
// *declared* them: the NDK's execinfo.h only exposes the three functions from
// API 33 on, so a guest built for API 21 gets an empty header and
// `use of undeclared identifier 'backtrace'` at every call site (guest/src/
// jni_emu_port.cpp and guest/support/managed_exception_trace.cpp both use it).
//
// The runtime's real libc.so does export them:
//   $ nm -D runtime/sysroot/system/lib64/arm64/libc.so | grep backtrace
//   T backtrace@@LIBC_T
//   T backtrace_symbols@@LIBC_T
//   T backtrace_symbols_fd@@LIBC_T
// so declaring them here is enough to compile *and* link.  For any other target
// (host unit tests, or an API level that does declare them) the system header is
// used unchanged via include_next, because this directory is an -I entry that
// sits in front of the sysroot.
#pragma once

#if defined(__ANDROID__) && (!defined(__ANDROID_API__) || __ANDROID_API__ < 33)

#include <sys/cdefs.h>

__BEGIN_DECLS

// Fills up to `size` return addresses, innermost first; returns how many were
// written.  Same contract as glibc's.
int backtrace(void** buffer, int size);

// Allocates an array of human-readable frames (the caller frees each string and
// the array with free()).  Returns null on failure.
char** backtrace_symbols(void* const* buffer, int size);

// Writes the same frames to `fd`, one per line, without allocating.
void backtrace_symbols_fd(void* const* buffer, int size, int fd);

__END_DECLS

#else
#include_next <execinfo.h>
#endif
