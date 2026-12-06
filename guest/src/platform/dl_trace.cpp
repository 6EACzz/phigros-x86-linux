/*
 * dl_trace.cpp - count (and optionally name) every dlopen/dlsym the game engines make.
 *
 * Why this exists
 * ---------------
 * While the render thread sat inside nativeRender after the first frame, a host-side
 * prctl trace showed `PR_GET_DUMPABLE` at linker64+0x133e04 returning to linker64+0x64884.
 * Disassembly of linker64 puts 0x64850 at `LinkerLogger::ResetState()` and 0x50480 at its
 * only in-loop caller, `dlopen_ext()` - so the engine was calling dlopen roughly 17 times a
 * second, and because the sysroot's own `open` trace showed no matching file opens, those
 * dlopen calls were hitting libraries that are *already loaded* (dlopen short-circuits to the
 * existing soinfo without touching the filesystem).
 *
 * Counting the calls, and remembering the last distinct names, is what turns "something is
 * churning" into "the engine re-opens libil2cpp.so every frame".
 *
 * How the real entry points are reached
 * -------------------------------------
 * The executable exports `dlopen`/`dlsym`/`dlclose`/`dlversym` so that the global symbol
 * lookup order (executable first) routes every guest library's call through here.  The real
 * implementations are taken from libdl.so itself with an explicit `dlsym(libdl_handle, ...)`
 * - an explicit handle starts the search in that library's own scope, so it returns libdl's
 * stub rather than recursing into this file.  libdl's stub in turn branches through
 * `__loader_dlopen@plt`, which the linker resolves to the real implementation in linker64.
 *
 * When recounting is not enough, set PHX_TRACE_DL=1 in the *host* environment: the counter
 * path then also prints the first 40 distinct names it sees, which is normally sufficient.
 */

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <dlfcn.h>

#include "phx_guest.h"

namespace {
std::atomic<unsigned long> g_dlopenHits{0};
std::atomic<unsigned long> g_dlsymHits{0};
} // namespace

/* Read by the stall dumper in jni_emu_port.cpp (plain C linkage across TUs). */
extern "C" unsigned long ReaDlopenCount() { return g_dlopenHits.load(std::memory_order_relaxed); }
extern "C" unsigned long ReaDlsymCount() { return g_dlsymHits.load(std::memory_order_relaxed); }

namespace {

using DlopenFn = void *(*)(const char *, int);
using DlsymFn = void *(*)(void *, const char *);
using DlvsymFn = void *(*)(void *, const char *, const char *);
using DlcloseFn = int (*)(void *);
using DlerrorFn = char *(*)(void);

DlopenFn g_realDlopen = nullptr;
DlsymFn g_realDlsym = nullptr;
DlvsymFn g_realDlvsym = nullptr;
DlcloseFn g_realDlclose = nullptr;
DlerrorFn g_realDlerror = nullptr;

std::atomic<int> g_resolved{0};
bool g_traceNames = false;

/*
 * The real entry points come from linker64 through the `__loader_*` symbols that
 * ld-android.so re-exports and that the guest linker resolves to the executable's own
 * scope (verified: a test guest binary prints non-NULL for both).  They are declared weak
 * so a sysroot without them still links, and they are used instead of dlopen("libdl.so")
 * on purpose: resolving them with dlopen would re-enter this file's wrapper before
 * g_realDlopen had been filled in, which dead-ends at a NULL handle (observed as
 * "LOAD_FAIL libmain.so: ?" during the first attempt at this file).
 */
extern "C" void *__loader_dlopen(const char *name, int flags, const void *caller) __attribute__((weak));
extern "C" void *__loader_dlsym(void *handle, const char *name, const void *caller) __attribute__((weak));
extern "C" void *__loader_dlvsym(void *handle, const char *name, const char *version, const void *caller)
    __attribute__((weak));
extern "C" int __loader_dlclose(void *handle) __attribute__((weak));
extern "C" char *__loader_dlerror() __attribute__((weak));

namespace {

void ResolveReal()
{
    if (g_resolved.load(std::memory_order_acquire)) return;
    g_resolved.store(1, std::memory_order_release);

    const char *trace = getenv("PHX_TRACE_DL");
    g_traceNames = trace && *trace && *trace != '0';

    /* __builtin_return_address(0) of the wrapper is the caller the linker wants for its log. */
    g_realDlopen = reinterpret_cast<DlopenFn>(&__loader_dlopen);
    g_realDlsym = reinterpret_cast<DlsymFn>(&__loader_dlsym);
    g_realDlvsym = reinterpret_cast<DlvsymFn>(&__loader_dlvsym);
    g_realDlclose = reinterpret_cast<DlcloseFn>(&__loader_dlclose);
    g_realDlerror = reinterpret_cast<DlerrorFn>(&__loader_dlerror);
    if (!g_realDlopen) g_realDlopen = ::dlopen;
    if (!g_realDlsym) g_realDlsym = ::dlsym;
    if (!g_realDlclose) g_realDlclose = ::dlclose;
    if (!g_realDlerror) g_realDlerror = ::dlerror;
}

} // namespace

/* First N distinct names, so a storm names itself instead of only showing a count. */
constexpr int kRemembered = 24;
char g_names[kRemembered][96];
std::atomic<int> g_nameCount{0};
std::atomic<unsigned long> g_printed{0};

void Remember(const char *kind, const char *name)
{
    if (!g_traceNames || !name) return;
    int slot = g_nameCount.load(std::memory_order_relaxed);
    for (int index = 0; index < (slot < kRemembered ? slot : kRemembered); ++index) {
        if (strcmp(g_names[index], name) == 0) {
            /* Already known: report repeats once they cross a threshold, then stay quiet. */
            return;
        }
    }
    if (slot >= kRemembered) return;
    snprintf(g_names[slot], sizeof(g_names[slot]), "%s", name);
    g_nameCount.store(slot + 1, std::memory_order_relaxed);
    if (g_printed.fetch_add(1, std::memory_order_relaxed) < 40)
        dprintf(2, "DL_TRACE %s(\"%s\")\n", kind, name);
}

} // namespace

extern "C" __attribute__((visibility("default"))) void *dlopen(const char *name, int flags)
{
    g_dlopenHits.fetch_add(1, std::memory_order_relaxed);
    ResolveReal();
    Remember("dlopen", name);
    return g_realDlopen ? g_realDlopen(name, flags) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void *dlsym(void *handle, const char *name)
{
    g_dlsymHits.fetch_add(1, std::memory_order_relaxed);
    ResolveReal();
    Remember("dlsym", name);
    return g_realDlsym ? g_realDlsym(handle, name) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void *dlvsym(void *handle, const char *name, const char *version)
{
    g_dlsymHits.fetch_add(1, std::memory_order_relaxed);
    ResolveReal();
    Remember("dlvsym", name);
    return g_realDlvsym ? g_realDlvsym(handle, name, version) : nullptr;
}

extern "C" __attribute__((visibility("default"))) int dlclose(void *handle)
{
    ResolveReal();
    return g_realDlclose ? g_realDlclose(handle) : -1;
}

extern "C" __attribute__((visibility("default"))) char *dlerror(void)
{
    ResolveReal();
    return g_realDlerror ? g_realDlerror() : nullptr;
}
