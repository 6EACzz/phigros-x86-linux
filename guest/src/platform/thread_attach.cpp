/*
 * thread_attach.cpp - attach every guest thread to il2cpp, and detach it on exit.
 *
 * Why this exists
 * ---------------
 * The guest reached nativeRender once and then hung forever inside it.  An il2cpp
 * stop-the-world wait was the reason: the polling loop at libil2cpp+0x1bfeadc
 * (`usleep(3000)` + `sem_getvalue`) never saw the answer it was waiting for.
 *
 * il2cpp keeps a per-thread suspend table (globals at +0x469bef0 epoch, +0x469bf00
 * semaphore, +0x469bf20 256 bucket heads).  Suspending the world walks that table and
 * asks every registered thread to publish the new epoch; a thread that never publishes
 * blocks the walk.  Dumping the table from the guest showed five registered threads,
 * four of them stuck at epoch 0 - and `pthread_getname_np` returned ESRCH for all four,
 * i.e. those threads were already DEAD.  Their slots are only removed by
 * il2cpp_thread_detach, which the engine never calls for the short-lived worker threads
 * it spawns through the fake `java/lang/Thread.start` path.
 *
 * So the fix is symmetric: a thread that il2cpp knows about must always go away again.
 * This file interposes pthread_create (the executable exports it, and executable-first
 * symbol lookup routes every guest library's call through here) and runs each thread body
 * as:
 *
 *     il2cpp_thread_attach(il2cpp_domain_get())      -> slot created
 *     user body
 *     il2cpp_thread_detach(il2cpp_thread_current())  -> slot removed
 *
 * Attaching is skipped while the runtime is not initialised (`il2cpp_domain_get()`
 * returning NULL), so threads created during engine bring-up are simply not registered -
 * the behaviour the engine had before, but without poisoning the table later.
 *
 * Resolution rules learned the hard way in dl_trace.cpp: resolve the real entry points
 * through the linker's own `__loader_*` hooks (declared weak), never with a bare
 * `dlopen`/`dlsym`.  A dlopen here re-enters the dl interposer during bootstrap, and the
 * one attempt at that broke the il2cpp preload (`RTLD_DEFAULT lookup = 0x0` followed by
 * SIGSEGV at 0x135).  Everything below is lazy and allocation-free on the hot path.
 *
 * Set PHX_THREAD_ATTACH=0 to disable the wrapping entirely (A/B switch).
 */

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>

/* Linker64 entry points, re-exported by ld-android.so.  Weak so a sysroot without them links. */
extern "C" void *__loader_dlsym(void *handle, const char *name, const void *caller)
    __attribute__((weak));
extern "C" void *__loader_dlopen(const char *name, int flags, const void *caller)
    __attribute__((weak));

namespace {

using CreateFn = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
using DomainGetFn = void *(*)(void);
using AttachFn = void *(*)(void *);
using DetachFn = void (*)(void *);
using CurrentFn = void *(*)(void);

std::atomic<CreateFn> g_realCreate{nullptr};
std::atomic<AttachFn> g_attach{nullptr};
std::atomic<DomainGetFn> g_domainGet{nullptr};
std::atomic<DetachFn> g_detach{nullptr};
std::atomic<CurrentFn> g_current{nullptr};

std::atomic<unsigned long> g_attachCount{0};
std::atomic<unsigned long> g_detachCount{0};
std::atomic<unsigned long> g_skippedCount{0};
/*
 * Attaching every pthread on entry registers native C++ threads (like Unity's
 * Job.Worker 0..4) into Boehm GC's thread table, which deadlocks
 * GarbageCollectSharedAssets: Unity calls il2cpp_stop_gc_world() and then
 * schedules and waits on Job.Worker threads before il2cpp_start_gc_world().
 *
 * Therefore, by default we only detach on thread exit if the thread actually
 * attached to il2cpp during its lifetime (preventing dead-thread slots in
 * GC_threads without freezing native workers during stop-the-world).
 * Set PHX_THREAD_ATTACH=1 to force attach-on-entry, or 0 to disable wrapping.
 */
enum class AttachMode { kUnknown = -1, kOff = 0, kDetachOnly = 1, kAttachAll = 2 };
std::atomic<int> g_mode{static_cast<int>(AttachMode::kUnknown)};

constexpr unsigned long kTraceLimit = 8;
constexpr unsigned long kCreateTraceLimit = 40;

AttachMode GetMode()
{
    int state = g_mode.load(std::memory_order_relaxed);
    if (state < 0) {
        const char *value = getenv("PHX_THREAD_ATTACH");
        if (value && *value == '0') {
            state = static_cast<int>(AttachMode::kOff);
        } else if (value && *value == '1') {
            state = static_cast<int>(AttachMode::kAttachAll);
        } else {
            state = static_cast<int>(AttachMode::kDetachOnly);
        }
        g_mode.store(state, std::memory_order_relaxed);
    }
    return static_cast<AttachMode>(state);
}

/* Real pthread_create straight out of libc's own scope; no dlopen, so no re-entry. */
void ResolveRealCreate()
{
    if (g_realCreate.load(std::memory_order_acquire)) return;
    CreateFn function = nullptr;
    if (__loader_dlsym) function = reinterpret_cast<CreateFn>(__loader_dlsym(RTLD_NEXT,
                                                                            "pthread_create",
                                                                            __builtin_return_address(0)));
    g_realCreate.store(function, std::memory_order_release);
}

/* libil2cpp's entry points, on its own handle so the search cannot come back to this file. */
void ResolveIl2Cpp()
{
    if (g_attach.load(std::memory_order_acquire)) return;
    if (!__loader_dlopen || !__loader_dlsym) return;
    void *handle = __loader_dlopen("libil2cpp.so", RTLD_LAZY | RTLD_NOLOAD, __builtin_return_address(0));
    if (!handle) return;
    g_domainGet.store(reinterpret_cast<DomainGetFn>(
                          __loader_dlsym(handle, "il2cpp_domain_get", __builtin_return_address(0))),
                      std::memory_order_release);
    g_detach.store(reinterpret_cast<DetachFn>(
                       __loader_dlsym(handle, "il2cpp_thread_detach", __builtin_return_address(0))),
                   std::memory_order_release);
    g_current.store(reinterpret_cast<CurrentFn>(
                        __loader_dlsym(handle, "il2cpp_thread_current", __builtin_return_address(0))),
                    std::memory_order_release);
    g_attach.store(reinterpret_cast<AttachFn>(
                       __loader_dlsym(handle, "il2cpp_thread_attach", __builtin_return_address(0))),
                   std::memory_order_release);
}

struct Body {
    void *(*entry)(void *);
    void *argument;
};

/*
 * Runs one guest thread.  The attach/detach pair keeps il2cpp's suspend table bounded: without
 * the detach the entry outlives the thread and the next stop-the-world waits on a pthread that
 * no longer exists - precisely how the guest hung.  The thread name is left alone so bodies keep
 * naming themselves exactly as before.
 */
void *RunAttached(void *raw)
{
    Body body = *static_cast<Body *>(raw);
    free(raw);

    if (GetMode() == AttachMode::kAttachAll) {
        ResolveIl2Cpp();
        AttachFn attach = g_attach.load(std::memory_order_acquire);
        DomainGetFn domainGet = g_domainGet.load(std::memory_order_acquire);
        void *domain = (attach && domainGet) ? domainGet() : nullptr;
        if (attach && domain) {
            void *thread = attach(domain);
            unsigned long index = g_attachCount.fetch_add(1, std::memory_order_relaxed);
            if (index < kTraceLimit)
                dprintf(2, "THREAD_ATTACH tid=%d domain=%p thread=%p\n", (int)syscall(SYS_gettid), domain,
                        thread);
        } else {
            g_skippedCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void *result = body.entry(body.argument);

    ResolveIl2Cpp();
    DomainGetFn domainGet = g_domainGet.load(std::memory_order_acquire);
    DetachFn detach = g_detach.load(std::memory_order_acquire);
    CurrentFn current = g_current.load(std::memory_order_acquire);
    if (domainGet && domainGet() && detach && current) {
        void *thread = current();
        if (thread) {
            detach(thread);
            unsigned long index = g_detachCount.fetch_add(1, std::memory_order_relaxed);
            if (index < kTraceLimit)
                dprintf(2, "THREAD_DETACH tid=%d thread=%p\n", (int)syscall(SYS_gettid), thread);
        }
    }
    return result;
}

} // namespace

/* Counters read by the stall dumper in jni_emu_port.cpp. */
extern "C" unsigned long ReaThreadAttachCount() { return g_attachCount.load(std::memory_order_relaxed); }
extern "C" unsigned long ReaThreadDetachCount() { return g_detachCount.load(std::memory_order_relaxed); }

extern "C" __attribute__((visibility("default"))) int pthread_create(pthread_t *thread,
                                                                    const pthread_attr_t *attr,
                                                                    void *(*entry)(void *),
                                                                    void *argument)
{
    ResolveRealCreate();
    CreateFn real = g_realCreate.load(std::memory_order_acquire);
    if (!real) return 11; /* EAGAIN: what a kernel says when it cannot spawn. */

    if (GetMode() == AttachMode::kOff) return real(thread, attr, entry, argument);

    {
        static std::atomic<unsigned long> created{0};
        unsigned long index = created.fetch_add(1, std::memory_order_relaxed);
        if (index < kCreateTraceLimit)
            dprintf(2, "THREAD_CREATE entry=%p caller=%p\n", (void *)entry, __builtin_return_address(0));
    }

    Body *body = static_cast<Body *>(malloc(sizeof(Body)));
    if (!body) return real(thread, attr, entry, argument);
    body->entry = entry;
    body->argument = argument;
    return real(thread, attr, RunAttached, body);
}
