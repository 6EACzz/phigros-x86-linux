/*
 * Hook for Unity's internal symbol lookup.
 *
 * The engine resolves its il2cpp entry points through a lookup helper at libunity+0x670a4c, and every one
 * of those lookups fails here: the helper cannot see libil2cpp, so it stores null into ~127 slots that are
 * later called without a null check. Repairing the slots from outside does not hold, because the engine
 * re-registers them during nativeRender - after any repair we can make.
 *
 * So the helper itself is redirected. A trampoline holds the instructions displaced by the branch, so the
 * original behaviour is preserved; when the original returns null the symbol is looked up directly in
 * libil2cpp's handle, which does succeed.
 */
#include <cstdint>
#include <cstring>

#include <dlfcn.h>
#include <hilog/log.h>
#include <sys/mman.h>
#include <unistd.h>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x0000
#define LOG_TAG "TransLookup"

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)

namespace {

const unsigned long kLookupOffset = 0x670a4cUL;   /* Unity's module-table lookup */
const int kDisplacedBytes = 20;                   /* five instructions moved to the trampoline */

void *g_trampoline = nullptr;
void *g_il2cppHandle = nullptr;
int g_fallbackHits = 0;

/*
 * Absolute jump without a literal pool: adrp/add/br (+nop).  The Digitalis lite translator does not
 * reliably implement LDR (literal), but ADRP/ADD/BR are used everywhere in bionic and work.
 */
static void EmitAbsJump(uint32_t *out, const void * /*from*/, const void *to) {
    /* ADRP only reaches +-4 GiB; the exe and libunity can be ~10 GiB apart in the guest arena, so build
     * the 64-bit target with movz/movk x16 + br x16 (5 instructions, 20 bytes). */
    uint64_t v = (uint64_t)(uintptr_t)to;
    out[0] = 0xD2800000u | (uint32_t)((v >> 0) & 0xFFFFu) << 5 | 16u;
    out[1] = 0xF2800000u | (1u << 21) | (uint32_t)((v >> 16) & 0xFFFFu) << 5 | 16u;
    out[2] = 0xF2800000u | (2u << 21) | (uint32_t)((v >> 32) & 0xFFFFu) << 5 | 16u;
    out[3] = 0xF2800000u | (3u << 21) | (uint32_t)((v >> 48) & 0xFFFFu) << 5 | 16u;
    out[4] = 0xD61F0000u | (16u << 5);
}
} // namespace

/* Replacement for the lookup: run the original, then fall back to libil2cpp. */
extern "C" void *ReaIl2cppLookupHook(void *module, const char *name, int flag)
{
    void *result = nullptr;
    if (g_trampoline) {
        using LookupFn = void *(*)(void *, const char *, int);
        result = ((LookupFn)g_trampoline)(module, name, flag);
    }
    static int calls = 0;
    if (calls++ < 2 && g_trampoline) {
        const unsigned int *t = (const unsigned int *)g_trampoline;
        LOGI("lookup hook call %d trampoline words %08x %08x %08x %08x %08x %08x", calls, t[0], t[1], t[2], t[3], t[4], t[5]);
    }
    if (!result && name && g_il2cppHandle) {
        result = dlsym(g_il2cppHandle, name);
        if (result) {
            g_fallbackHits++;
            if (g_fallbackHits <= 5) {
                LOGI("lookup fallback resolved %s = %p", name, result);
            }
        }
    }
    return result;
}

/*
 * Installs the hook. Returns false when the target page cannot be made writable or the branch is out of
 * range, in which case the caller simply continues without it.
 */
extern "C" bool ReaHookIl2cppLookup(unsigned long unityBase, void *il2cppHandle)
{
    if (!unityBase || !il2cppHandle) return false;
    if (g_trampoline) return true;
    g_il2cppHandle = il2cppHandle;

    unsigned char *target = (unsigned char *)(unityBase + kLookupOffset);
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) pageSize = 4096;

    void *page = mmap(nullptr, (size_t)pageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        LOGW("trampoline mmap failed");
        return false;
    }

    /* Copy the displaced instructions, then jump back to the instruction after them. */
    memcpy(page, target, kDisplacedBytes);
    EmitAbsJump((uint32_t *)((unsigned char *)page + kDisplacedBytes), (unsigned char *)page + kDisplacedBytes,
                target + kDisplacedBytes);

    void *codePage = (void *)((unsigned long)(uintptr_t)target & ~((unsigned long)pageSize - 1));
    bool restoredExec = true;
    if (mprotect(codePage, (size_t)pageSize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        /* W^X forbids writable+executable. Confirm execute can be restored before touching the code:
         * losing it would corrupt the library, which is worse than not installing the hook. */
        if (mprotect(codePage, (size_t)pageSize, PROT_READ | PROT_WRITE) != 0) {
            LOGW("lookup hook: page cannot be made writable, skipping");
            munmap(page, (size_t)pageSize);
            return false;
        }
        if (mprotect(codePage, (size_t)pageSize, PROT_READ | PROT_EXEC) != 0) {
            LOGW("lookup hook: execute permission cannot be restored, skipping");
            munmap(page, (size_t)pageSize);
            return false;
        }
        /* The round trip works, so repeat it around the actual write. */
        if (mprotect(codePage, (size_t)pageSize, PROT_READ | PROT_WRITE) != 0) {
            LOGW("lookup hook: second mprotect failed, skipping");
            munmap(page, (size_t)pageSize);
            return false;
        }
        restoredExec = false;
    }

    /*
     * Absolute jump, valid at any distance: ldr x16, #8 ; br x16 ; .quad hook.  The four displaced
     * instructions live in the trampoline page and jump back to target+16.
     */
    uint32_t jump[8] = {};
    EmitAbsJump(jump, target, (const void *)&ReaIl2cppLookupHook);
    memcpy(target, jump, kDisplacedBytes);
    __builtin___clear_cache((char *)target, (char *)target + 16);

    if (!restoredExec) {
        if (mprotect(codePage, (size_t)pageSize, PROT_READ | PROT_EXEC) != 0) {
            LOGW("cannot restore execute permission on the lookup page");
            munmap(page, (size_t)pageSize);
            return false;
        }
    }

    g_trampoline = page;
    LOGI("lookup hook installed at 0x%lx (trampoline %p)", unityBase + kLookupOffset, page);
    return true;
}