// The engine installs its GC stop-the-world handlers through bionic's sigaction()
// without ever initialising sa_restorer.  On a real arm64 Android device that is
// harmless: aarch64 has no SA_RESTORER, so the kernel builds the return address
// itself and silently ignores the field.  Our harness instead honours it
// (host/src/signals.cpp: `x[30] = restorer ? restorer : SigreturnTrampoline()`),
// so the suspend handler returns into whatever garbage was on the caller's stack.
//
// Measured on this harness with /system/bin/sigprobe3:
//   sa_restorer = 0xdeadbeef            -> "[phx] guest SIGSEGV at 0xdeadbeef" (139)
//   sa_restorer = 0 (sigprobe2, 1000x)  -> all 1000 signals handled and returned
// and the engine's own registration really does carry garbage: PHX_DBG_SIG prints
// `push frame sig=30 ... restorer=0x5555555555000aa0` (a host address) for every
// thread of the stop-the-world broadcast, which is what makes all guest threads
// fault in libc.so __rt_sigsuspend right after frame 0.
//
// The fix is to be faithful to aarch64: clear sa_restorer before the real
// sigaction sees it, so the harness falls back to its sigreturn trampoline.
//
// Same mechanism as guest/src/platform/dl_trace.cpp and thread_attach.cpp: a
// default-visibility definition in the executable wins the guest's global symbol
// lookup, so every pod (libil2cpp, libunity, libc) reaches this copy.  Resolution
// of the real entry point goes through the linker's own __loader_* hooks - never
// dlopen/dlsym - because calling those from inside an interposer re-enters the
// dynamic linker while it is still coming up.

#include <dlfcn.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {

using SigactionFn = int (*)(int, const struct sigaction *, struct sigaction *);
using Sigaction64Fn = int (*)(int, const struct sigaction64 *, struct sigaction64 *);

SigactionFn g_realSigaction = nullptr;
Sigaction64Fn g_realSigaction64 = nullptr;
bool g_resolved = false;

// bionic's __loader_dlsym, resolved lazily.  Declared weak so the binary still
// links if an older sysroot lacks the symbol.
extern "C" void *__loader_dlsym(void *handle, const char *symbol, const void *caller)
    __attribute__((weak));

extern "C" void *__loader_dlopen(const char *name, int flags, const void *caller)
    __attribute__((weak));

void Resolve() {
  if (g_resolved) return;
  g_resolved = true;
  if (!__loader_dlsym) return;
  const void *caller = __builtin_return_address(0);
  // RTLD_NEXT skips this executable, so this lands on bionic's implementation.
  g_realSigaction =
      reinterpret_cast<SigactionFn>(__loader_dlsym(RTLD_NEXT, "sigaction", caller));
  if (!g_realSigaction && __loader_dlopen) {
    // Fall back to the library handle when RTLD_NEXT is unavailable.
    void *libc = __loader_dlopen("libc.so", RTLD_LAZY | RTLD_NOLOAD, caller);
    if (libc) g_realSigaction = reinterpret_cast<SigactionFn>(__loader_dlsym(libc, "sigaction", caller));
  }
  g_realSigaction64 =
      reinterpret_cast<Sigaction64Fn>(__loader_dlsym(RTLD_NEXT, "sigaction64", caller));
  if (!g_realSigaction64 && __loader_dlopen) {
    void *libc = __loader_dlopen("libc.so", RTLD_LAZY | RTLD_NOLOAD, caller);
    if (libc)
      g_realSigaction64 = reinterpret_cast<Sigaction64Fn>(__loader_dlsym(libc, "sigaction64", caller));
  }
  if (!g_realSigaction) {
    static const char message[] = "SIGACTION_FIX could not resolve real sigaction\n";
    ssize_t ignored = write(2, message, sizeof(message) - 1);
    (void)ignored;
  }
}

// Counters, so a log line can show the fix is actually on the engine's path.
volatile unsigned long g_cleared = 0;
volatile unsigned long g_cleared64 = 0;

}  // namespace

extern "C" unsigned long ReaSigactionClearedCount(void) { return g_cleared + g_cleared64; }

extern "C" __attribute__((visibility("default"))) int sigaction(int signal,
                                                                const struct sigaction *action,
                                                                struct sigaction *old) {
  Resolve();
  if (!g_realSigaction) return -1;
  if (!action) return g_realSigaction(signal, action, old);
  struct sigaction fixed = *action;
  if (fixed.sa_restorer) {
    // aarch64 kernels never read this field; dropping it makes the harness use
    // its own sigreturn trampoline instead of jumping to the caller's garbage.
    fixed.sa_restorer = nullptr;
    ++g_cleared;
  }
  return g_realSigaction(signal, &fixed, old);
}

extern "C" __attribute__((visibility("default"))) int sigaction64(int signal,
                                                                  const struct sigaction64 *action,
                                                                  struct sigaction64 *old) {
  Resolve();
  if (!g_realSigaction64) {
    // Same layout on LP64; reuse the 32-bit-name entry point if the symbol is absent.
    if (!g_realSigaction) return -1;
  }
  if (!action) {
    return g_realSigaction64 ? g_realSigaction64(signal, action, old)
                             : g_realSigaction(signal, reinterpret_cast<const struct sigaction *>(action),
                                               reinterpret_cast<struct sigaction *>(old));
  }
  struct sigaction64 fixed = *action;
  if (fixed.sa_restorer) {
    fixed.sa_restorer = nullptr;
    ++g_cleared64;
  }
  if (g_realSigaction64) return g_realSigaction64(signal, &fixed, old);
  return g_realSigaction(signal, reinterpret_cast<const struct sigaction *>(&fixed),
                         reinterpret_cast<struct sigaction *>(old));
}
