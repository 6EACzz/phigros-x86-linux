// Observe managed exceptions at the il2cpp ABI boundary.
//
// Observation only: no exception is swallowed, rethrown differently or altered,
// no signal handler is ever installed, and no payload is inspected beyond the
// System.Exception members named in kMessageFields / kTraceFields / kInnerFields
// below.
//
// ---------------------------------------------------------------------------
// Why this redirects a GOT slot instead of handing out a __cxa_throw pointer
// ---------------------------------------------------------------------------
// libil2cpp.so links its own copy of libc++abi and *exports* __cxa_throw
// (dynsym 0x1c4da04); it raises managed exceptions through its private PLT stub
// at 0x3e99980, which is a JUMP_SLOT relocation onto that very address:
//
//   il2cpp_raise_exception 0x1b97ce8 -> raise core 0x1be0efc
//       bl __cxa_allocate_exception@plt ; str exception into the 8-byte box
//       bl __cxa_throw@plt
//   .rela.plt: 0x41e5ec0  R_AARCH64_JUMP_SLOT  0x1c4da04  __cxa_throw
//
// so dlsym(RTLD_DEFAULT, "__cxa_throw") can never return the definition the
// managed throws actually enter: the executable defines its own, and
// libil2cpp's is only reachable through its own PLT. That is why the previous
// ReaExceptionThrowHook design could not work even if it had been called. The one
// address every path agrees on is the .got.plt JUMP_SLOT entry, so that is what
// gets redirected here: one aligned 8-byte store, no code patching, no
// instruction-cache flush, no trampoline -- which matters because other guest
// threads are running the same pages concurrently.
//
// The __cxa_throw probe is the primary one: libil2cpp's raise core records the
// managed stack trace into the exception object *before* it calls __cxa_throw,
// so by then _stackTrace / il2cpp_format_stack_trace have something to report.
// il2cpp_raise_exception is redirected only as a fallback when the primary slot
// cannot be taken (it fires one frame earlier, before the trace exists, so it
// reports type + message only).
#include <dlfcn.h>
#include <elf.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <execinfo.h>
#include <hilog/log.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * bionic only declares backtrace() from API 33 on, but the symbol has been in
 * libc.so for far longer and the runtime sysroot's libc.so exports it
 * (verified: `nm -D libc.so | grep backtrace` -> T backtrace@@LIBC_T).
 * Declaring it here keeps the guest linkable at API 21 without a wrapper.
 */
#if defined(__ANDROID__) && defined(__ANDROID_API__) && __ANDROID_API__ < 33
extern "C" int backtrace(void** buffer, int size);
#endif

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransException", fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransException", fmt, ##__VA_ARGS__)

namespace {

/* Hard cap on reported throws. Far above the old 128 because the interesting
 * event is the first managed failure of a long start-up, and routine throws can
 * sit behind it. */
constexpr unsigned kMaxRecords = 2048;
constexpr int kMessageMax = 1024;
constexpr int kTraceMax = 2048;
constexpr int kMaxInnerLevels = 4;
constexpr int kMaxHostFrames = 16;
constexpr int kMaxClassDepth = 16;
/* Upper bound on any field offset we will follow; instance data on these
 * exception types is a few hundred bytes at most, so anything larger is a
 * reflection failure, not a real field. */
constexpr size_t kMaxFieldOffset = 0x10000;
constexpr unsigned kElfMachineAArch64 = 183;

/* The only payload members that may be read, per this file's contract. */
const char *const kMessageFields[] = {"_message"};
const char *const kTraceFields[] = {"_stackTrace", "m_stackTrace"};
const char *const kInnerFields[] = {"_innerException", "InnerException"};

using ThrowFn = void (*)(void *, void *, void (*)(void *));
using RaiseFn = void (*)(void *);
using ObjectClassFn = void *(*)(void *);
using ClassNameFn = const char *(*)(void *);
using ClassNamespaceFn = const char *(*)(void *);
using ClassParentFn = void *(*)(void *);
using FieldFromNameFn = void *(*)(void *, const char *);
/* il2cpp_field_get_offset is `ldrsw x0,[x0,#0x18]; ret`, i.e. it returns a
 * sign-extended int32 field offset. */
using FieldOffsetFn = int32_t (*)(void *);
using StringCharsFn = void *(*)(void *);
using StringLengthFn = int (*)(void *);
using FormatFn = void (*)(void *, char *, int);

/*
 * Every path that inspects the exception object runs inside this guard. The
 * tracing code calls into libil2cpp's metadata API and allocates; if any of that
 * ever threw, that exception would replace the one being observed and unwind
 * straight through the original raise -- a change to program behaviour, which
 * this file must never cause. Swallowing here is confined to our own helper
 * failing, exactly like FormatViaRuntime below.
 */
template <typename Fn>
void Contain(Fn &&fn)
{
    try {
        fn();
    } catch (...) {
    }
}

/* il2cpp entry points, resolved once from the library handle we are given. */
ObjectClassFn g_objectClass = nullptr;
ClassNameFn g_className = nullptr;
ClassNamespaceFn g_classNamespace = nullptr;
ClassParentFn g_classParent = nullptr;
FieldFromNameFn g_fieldFromName = nullptr;
FieldOffsetFn g_fieldOffset = nullptr;
StringCharsFn g_stringChars = nullptr;
StringLengthFn g_stringLength = nullptr;
FormatFn g_formatException = nullptr;
FormatFn g_formatStackTrace = nullptr;

ThrowFn g_realThrow = nullptr;
RaiseFn g_realRaise = nullptr;

std::atomic<unsigned> g_count{0};
std::atomic<bool> g_configured{false};
thread_local bool tracing = false;

/* Per-thread de-duplication: the same exception object must not be reported
 * twice if both probes ever end up installed. */
thread_local void *g_recent[8] = {};
thread_local unsigned g_recentNext = 0;

bool SeenRecently(void *exception)
{
    for (unsigned i = 0; i < 8; ++i) {
        if (g_recent[i] == exception) return true;
    }
    g_recent[g_recentNext & 7u] = exception;
    g_recentNext = (g_recentNext + 1u) & 7u;
    return false;
}

/* ------------------------------------------------------------------ strings */

/* UTF-16 -> UTF-8, bounded. Newlines become " | " so a whole managed stack
 * trace stays inside the single hilog line the log writer emits. */
void Utf16ToUtf8(const uint16_t *chars, int length, char *out, int capacity)
{
    int written = 0;
    if (!out || capacity <= 1) return;
    for (int i = 0; i < length && written + 8 < capacity; ++i) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < length) {
            const uint32_t low = chars[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                ++i;
            }
        }
        if (cp == '\n' || cp == '\r') {
            if (written + 4 < capacity) {
                out[written++] = ' ';
                out[written++] = '|';
                out[written++] = ' ';
            } else {
                break;
            }
            continue;
        }
        if (cp < 0x20 || cp == 0x7F) {
            out[written++] = ' ';
            continue;
        }
        if (cp < 0x80) {
            out[written++] = (char)cp;
        } else if (cp < 0x800) {
            out[written++] = (char)(0xC0 | (cp >> 6));
            out[written++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[written++] = (char)(0xE0 | (cp >> 12));
            out[written++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[written++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[written++] = (char)(0xF0 | (cp >> 18));
            out[written++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[written++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[written++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[written] = '\0';
}

/* True only for a managed System.String, so a byte[] or object[] stored in
 * _stackTrace is never reinterpreted as UTF-16. */
bool IsManagedString(void *object)
{
    if (!object || !g_objectClass || !g_className) return false;
    void *klass = g_objectClass(object);
    const char *name = klass ? g_className(klass) : nullptr;
    return name != nullptr && strcmp(name, "String") == 0;
}

bool CopyStringObject(void *stringObject, char *out, int capacity)
{
    if (!out || capacity < 2) return false;
    out[0] = '\0';
    if (!stringObject || !g_stringChars || !g_stringLength) return false;
    if (!IsManagedString(stringObject)) return false;
    int length = g_stringLength(stringObject);
    if (length <= 0) return false;
    /* Leave room for the terminator and for the " | " substitutions. */
    const int maxChars = (capacity - 8) / 3;
    if (length > maxChars) length = maxChars;
    const void *chars = g_stringChars(stringObject);
    if (!chars) return false;
    Utf16ToUtf8(static_cast<const uint16_t *>(chars), length, out, capacity);
    return out[0] != '\0';
}

/* ------------------------------------------------------------------- fields */

/* il2cpp_class_get_field_from_name does not necessarily walk base classes, and
 * _message / _stackTrace / _innerException are declared on System.Exception
 * while the live object is e.g. a NullReferenceException, so walk parents too. */
void *FindField(void *klass, const char *name)
{
    if (!klass || !name || !g_fieldFromName) return nullptr;
    for (int depth = 0; depth < kMaxClassDepth && klass; ++depth) {
        void *field = g_fieldFromName(klass, name);
        if (field) return field;
        klass = g_classParent ? g_classParent(klass) : nullptr;
    }
    return nullptr;
}

/* Reads a reference-typed field through its offset rather than through
 * il2cpp_field_get_value_object, which boxes and so allocates and touches
 * runtime thread state. A plain pointer load cannot fail, cannot allocate and
 * cannot perturb the exception path we are only supposed to observe. Only used
 * for _message / _stackTrace / _innerException, all of which are object
 * references on System.Exception, so no boxing is required. */
void *ReadObjectField(void *klass, void *object, const char *name)
{
    void *field = FindField(klass, name);
    if (!field || !object || !g_fieldOffset) return nullptr;
    const int32_t signedOffset = g_fieldOffset(field);
    /* Defensive: a bogus offset must never turn into an out-of-bounds load. */
    if (signedOffset <= 0 || (size_t)signedOffset > kMaxFieldOffset) return nullptr;
    const size_t offset = (size_t)signedOffset;
    return *(void **)((char *)object + offset);
}

void *ReadFirstField(void *klass, void *object, const char *const *names, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        void *value = ReadObjectField(klass, object, names[i]);
        if (value) return value;
    }
    return nullptr;
}

bool CopyExceptionMessage(void *klass, void *exception, char *out, int capacity)
{
    for (const char *name : kMessageFields) {
        if (CopyStringObject(ReadObjectField(klass, exception, name), out, capacity)) return true;
    }
    return false;
}

bool CopyExceptionStackTrace(void *klass, void *exception, char *out, int capacity)
{
    for (const char *name : kTraceFields) {
        if (CopyStringObject(ReadObjectField(klass, exception, name), out, capacity)) return true;
    }
    return false;
}

/* il2cpp's own formatter. Only reached when the reflection path produced
 * nothing. A throw from inside the formatter would otherwise escape across the
 * original raise and become a second, unrelated exception, so it is contained:
 * this catches only our own helper failing, never a managed exception. */
bool FormatViaRuntime(FormatFn formatter, void *exception, char *out, int capacity)
{
    if (!formatter || !out || capacity < 2) return false;
    memset(out, 0, (size_t)capacity);
    try {
        formatter(exception, out, capacity - 1);
    } catch (...) {
        out[0] = '\0';
        return false;
    }
    out[capacity - 1] = '\0';
    return out[0] != '\0';
}

/* ---------------------------------------------------------------- reporting */

void ReportException(void *exception, const char *via, bool withTrace)
{
    if (!exception || !g_objectClass) return;
    if (SeenRecently(exception)) return;

    const unsigned serial = g_count.fetch_add(1) + 1;
    if (serial > kMaxRecords) return;

    void *klass = g_objectClass(exception);
    const char *name = klass && g_className ? g_className(klass) : nullptr;
    const char *nameSpace = klass && g_classNamespace ? g_classNamespace(klass) : nullptr;
    LOGI("MANAGED_THROW seq=%{public}u type=%{public}s.%{public}s via=%{public}s", serial,
         nameSpace ? nameSpace : "?", name ? name : "?", via);

    char message[kMessageMax];
    message[0] = '\0';
    if (!CopyExceptionMessage(klass, exception, message, sizeof(message))) {
        FormatViaRuntime(g_formatException, exception, message, (int)sizeof(message));
    }
    if (message[0]) {
        LOGI("MANAGED_MSG seq=%{public}u %{public}s", serial, message);
    }

    if (withTrace) {
        char trace[kTraceMax];
        trace[0] = '\0';
        if (CopyExceptionStackTrace(klass, exception, trace, sizeof(trace)) ||
            FormatViaRuntime(g_formatStackTrace, exception, trace, (int)sizeof(trace))) {
            LOGI("MANAGED_TRACE seq=%{public}u %{public}s", serial, trace);
        }
    }

    void *inner = ReadFirstField(klass, exception, kInnerFields,
                                 sizeof(kInnerFields) / sizeof(kInnerFields[0]));
    for (int level = 1; level <= kMaxInnerLevels && inner; ++level) {
        void *innerKlass = g_objectClass(inner);
        const char *innerName = innerKlass && g_className ? g_className(innerKlass) : nullptr;
        const char *innerSpace =
            innerKlass && g_classNamespace ? g_classNamespace(innerKlass) : nullptr;
        LOGI("MANAGED_INNER seq=%{public}u level=%{public}d type=%{public}s.%{public}s", serial,
             level, innerSpace ? innerSpace : "?", innerName ? innerName : "?");
        char innerMessage[kMessageMax];
        innerMessage[0] = '\0';
        if (CopyExceptionMessage(innerKlass, inner, innerMessage, sizeof(innerMessage))) {
            LOGI("MANAGED_INNER_MSG seq=%{public}u level=%{public}d %{public}s", serial, level,
                 innerMessage);
        }
        inner = ReadFirstField(innerKlass, inner, kInnerFields,
                               sizeof(kInnerFields) / sizeof(kInnerFields[0]));
    }

    /* Host-side frames are kept: they show which native path raised, which the
     * managed trace alone cannot. */
    void *frames[kMaxHostFrames];
    int frameCount = backtrace(frames, kMaxHostFrames);
    for (int i = 1; i < frameCount; ++i) {
        Dl_info info{};
        if (!dladdr(frames[i], &info) || !info.dli_fbase) continue;
        const char *module = info.dli_fname ? strrchr(info.dli_fname, '/') : nullptr;
        LOGI("MANAGED_FRAME seq=%{public}u index=%{public}d image=%{public}s offset=%{public}lx",
             serial, i, module ? module + 1 : "?",
             (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_fbase));
    }
}

/* -------------------------------------------------------------- trampolines */

/* libil2cpp's raise core hands __cxa_throw an 8-byte box whose single word is
 * the il2cpp exception object (mov w0,#8 ; bl __cxa_allocate_exception ;
 * str exception,[x0] ; bl __cxa_throw). */
[[noreturn]] void ObserveThrow(void *object, void *type, void (*destroy)(void *))
{
    if (!tracing && object) {
        tracing = true;
        Contain([object, type] {
            /* The typeinfo libil2cpp passes is a __class_type_info at
             * libil2cpp+0x3e9fd18 whose name word (+8) points at the mangled
             * "22Il2CppExceptionWrapper". Reading that word avoids a virtual call
             * into a vtable this process did not build. */
            const char *name =
                type ? *(const char *const *)((const char *)type + sizeof(void *)) : nullptr;
            /* Positive match only: libil2cpp throws std::bad_alloc and friends
             * through this same slot, and misreading one of those boxes as an
             * il2cpp object would report nonsense. */
            if (name && strstr(name, "Il2CppExceptionWrapper")) {
                ReportException(*(void **)object, "cxa_throw", true);
            }
        });
        tracing = false;
    }
    if (g_realThrow) g_realThrow(object, type, destroy);
    /* __cxa_throw never returns. Reaching this means the slot did not hold the
     * real implementation, and continuing would corrupt the unwinder. */
    abort();
}

/* Fallback probe: il2cpp_raise_exception receives the il2cpp exception object
 * directly (no wrapper box). */
[[noreturn]] void ObserveRaise(void *exception)
{
    if (!tracing) {
        tracing = true;
        Contain([exception] { ReportException(exception, "raise_exception", false); });
        tracing = false;
    }
    if (g_realRaise) g_realRaise(exception);
    abort();
}

/* ------------------------------------------------------------- GOT patching */

/* Locates the JUMP_SLOT entry for `symbol` in the image loaded at `base`.
 * Returns the slot address, or 0 when this image has no PLT entry for it. */
uintptr_t FindPltSlot(uintptr_t base, const char *symbol)
{
    Elf64_Ehdr header{};
    memcpy(&header, (const void *)base, sizeof(header));
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) != 0) return 0;
    if (header.e_ident[EI_CLASS] != ELFCLASS64) return 0;
    if (header.e_machine != kElfMachineAArch64) return 0;
    if (header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum == 0) return 0;

    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)(base + header.e_phoff);
    uintptr_t dynamic = 0;
    for (int i = 0; i < header.e_phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dynamic = base + phdrs[i].p_vaddr;
            break;
        }
    }
    if (!dynamic) return 0;

    /* A relocated image already holds absolute d_ptr values; tolerate a mapped
     * but unrelocated one as well. */
    auto absolute = [base](uintptr_t value) { return value >= base ? value : value + base; };
    uintptr_t symtab = 0, strtab = 0, jmprel = 0;
    size_t pltrelsz = 0;

    for (const Elf64_Dyn *entry = (const Elf64_Dyn *)dynamic; entry->d_tag != DT_NULL; ++entry) {
        switch (entry->d_tag) {
        case DT_SYMTAB: symtab = absolute((uintptr_t)entry->d_un.d_ptr); break;
        case DT_STRTAB: strtab = absolute((uintptr_t)entry->d_un.d_ptr); break;
        case DT_JMPREL: jmprel = absolute((uintptr_t)entry->d_un.d_ptr); break;
        case DT_PLTRELSZ: pltrelsz = (size_t)entry->d_un.d_val; break;
        default: break;
        }
    }
    if (!symtab || !strtab || !jmprel || pltrelsz == 0) return 0;

    const size_t count = pltrelsz / sizeof(Elf64_Rela);
    const Elf64_Rela *relas = (const Elf64_Rela *)jmprel;
    for (size_t i = 0; i < count; ++i) {
        const size_t symbolIndex = (size_t)ELF64_R_SYM(relas[i].r_info);
        if (symbolIndex == 0) continue;
        const Elf64_Sym *candidate = (const Elf64_Sym *)(symtab + symbolIndex * sizeof(Elf64_Sym));
        if (strcmp((const char *)(strtab + candidate->st_name), symbol) != 0) continue;
        return base + (uintptr_t)relas[i].r_offset;
    }
    return 0;
}

/* .got.plt lies inside GNU_RELRO, so its page is read-only once relocated. */
bool StoreSlot(uintptr_t slot, uintptr_t value, uintptr_t *previous)
{
    if (!slot || (slot & (sizeof(uintptr_t) - 1)) != 0) return false;
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) pageSize = 4096;
    const uintptr_t page = slot & ~(uintptr_t)((unsigned long)pageSize - 1);
    if (mprotect((void *)page, (size_t)pageSize, PROT_READ | PROT_WRITE) != 0) return false;
    const uintptr_t original = *(volatile uintptr_t *)slot;
    *(volatile uintptr_t *)slot = value;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(uintptr_t));
    mprotect((void *)page, (size_t)pageSize, PROT_READ);
    if (previous) *previous = original;
    return true;
}

/* Installs one probe. Installation is refused unless the slot currently holds a
 * non-null address, because the replacement calls through to it and must remain
 * behaviour-preserving. */
bool InstallProbe(uintptr_t base, const char *symbol, void *replacement, void **original,
                  const char *label)
{
    const uintptr_t slot = FindPltSlot(base, symbol);
    if (!slot) {
        LOGD("MANAGED_HOOK %{public}s unavailable: no PLT entry for %{public}s", label, symbol);
        return false;
    }
    uintptr_t previous = 0;
    if (!StoreSlot(slot, (uintptr_t)replacement, &previous) || !previous) {
        LOGD("MANAGED_HOOK %{public}s FAILED: slot 0x%{public}lx not writable or empty", label,
             (unsigned long)slot);
        return false;
    }
    *original = (void *)previous;
    LOGD("MANAGED_HOOK %{public}s installed slot=0x%{public}lx original=0x%{public}lx", label,
         (unsigned long)slot, (unsigned long)previous);
    return true;
}

template <typename T>
void Resolve(void *library, const char *name, T *out)
{
    *out = reinterpret_cast<T>(dlsym(library, name));
}

} // namespace

/*
 * Retained for the platform glue's provided-symbol audit (it is listed in
 * build/platform/provided.txt). The redirect now happens in
 * ReaConfigureExceptionTrace, the only entry point jni_emu_port.cpp calls; this
 * keeps the exported name alive and still hands out the throw trampoline should
 * anything else ever want it.
 */
extern "C" void *ReaExceptionThrowHook()
{
    return reinterpret_cast<void *>(&ObserveThrow);
}

/*
 * Second entry point named in the task spec, for a caller that wants the
 * il2cpp_raise_exception trampoline specifically. It is not needed for the
 * normal path: ReaConfigureExceptionTrace installs this probe itself, and only
 * when the __cxa_throw slot could not be taken.
 */
extern "C" void *ReaRaiseExceptionHook()
{
    return reinterpret_cast<void *>(&ObserveRaise);
}

extern "C" void ReaConfigureExceptionTrace(void *library)
{
    if (!library) return;
    /* Guarded by a dedicated flag rather than by g_objectClass: a first call
     * that resolves only some entry points must still leave a later call free to
     * retry, instead of latching the tracer off. */
    if (g_configured.exchange(true)) return;

    Resolve(library, "il2cpp_object_get_class", &g_objectClass);
    Resolve(library, "il2cpp_class_get_name", &g_className);
    Resolve(library, "il2cpp_class_get_namespace", &g_classNamespace);
    Resolve(library, "il2cpp_class_get_parent", &g_classParent);
    Resolve(library, "il2cpp_class_get_field_from_name", &g_fieldFromName);
    Resolve(library, "il2cpp_field_get_offset", &g_fieldOffset);
    Resolve(library, "il2cpp_string_chars", &g_stringChars);
    Resolve(library, "il2cpp_string_length", &g_stringLength);
    Resolve(library, "il2cpp_format_exception", &g_formatException);
    Resolve(library, "il2cpp_format_stack_trace", &g_formatStackTrace);

    if (!g_objectClass || !g_className || !g_classNamespace || !g_fieldFromName ||
        !g_fieldOffset || !g_stringChars || !g_stringLength) {
        LOGD("MANAGED_TRACE_READY result=0 (il2cpp reflection entry points missing)");
        g_configured = false;
        return;
    }

    /* The load base comes from a symbol known to live in this exact library, the
     * same way jni_emu_port.cpp derives it for the suspend-table dump. */
    Dl_info info{};
    if (!dladdr((void *)g_objectClass, &info) || !info.dli_fbase) {
        LOGD("MANAGED_TRACE_READY result=0 (no dladdr base for libil2cpp)");
        g_configured = false;
        return;
    }
    const uintptr_t base = (uintptr_t)info.dli_fbase;

    void *throwOriginal = nullptr;
    const bool throwHooked =
        InstallProbe(base, "__cxa_throw", (void *)&ObserveThrow, &throwOriginal, "cxa_throw");
    g_realThrow = reinterpret_cast<ThrowFn>(throwOriginal);

    /* Only needed when the primary probe could not be installed: it runs before
     * libil2cpp records the managed stack trace, so it reports less. */
    bool raiseHooked = false;
    if (!throwHooked) {
        void *raiseOriginal = nullptr;
        raiseHooked = InstallProbe(base, "il2cpp_raise_exception", (void *)&ObserveRaise,
                                   &raiseOriginal, "raise_exception");
        g_realRaise = reinterpret_cast<RaiseFn>(raiseOriginal);
    }

    LOGD("MANAGED_TRACE_READY result=%{public}d base=0x%{public}lx cxa_throw=%{public}d "
         "raise_exception=%{public}d reflect=%{public}d/%{public}d",
         (throwHooked || raiseHooked) ? 1 : 0, (unsigned long)base, throwHooked ? 1 : 0,
         raiseHooked ? 1 : 0, g_formatException ? 1 : 0, g_formatStackTrace ? 1 : 0);
}
