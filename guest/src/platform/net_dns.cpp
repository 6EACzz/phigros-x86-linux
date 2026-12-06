/*
 * net_dns.cpp - give the guest real name resolution.
 *
 * Why this exists
 * ---------------
 * The game's own C# HTTP (UnityWebRequest -> System.Net.Sockets) reaches TapTap's
 * cloud-save / anti-addiction endpoints directly, and that path does not go through
 * the SDK bridge we shimmed.  It failed with:
 *
 *     MANAGED_THROW type=System.Net.Sockets.SocketException
 *     MANAGED_MSG  Could not resolve host 'rak3ffdi.cloud.tds1.tapapis.cn'
 *
 * TCP is NOT the problem: host/src/sys_net.cpp already forwards socket/connect/
 * sendto/recvfrom to real host sockets.  Only the NAME LOOKUP is missing.
 *
 * Why bionic cannot do it
 * -----------------------
 * Android's bionic does not read /etc/resolv.conf.  It asks netd over
 * /dev/socket/dnsproxyd via libnetd_client (`netdClientInitImpl`,
 * `__netdClientDispatch`, `fallBackNetIdForResolv`, `_resolv_cache_lookup`).
 * There is no netd in this sysroot and no dnsproxyd socket, so every lookup in
 * bionic's own getaddrinfo fails before it ever sends a packet.
 *
 * So this file interposes getaddrinfo -- exactly the way thread_attach.cpp
 * interposes pthread_create.  The executable exports it, and executable-first
 * symbol lookup routes every guest library's call through here (libil2cpp.so
 * imports `getaddrinfo@LIBC`, confirmed with readelf --dyn-syms).  We ask the
 * HOST to resolve the name and build the guest's addrinfo chain ourselves.
 *
 * Resolution rules learned the hard way in dl_trace.cpp: resolve the real bionic
 * entry through the linker's own `__loader_*` hooks (declared weak), never with a
 * bare dlopen/dlsym.  A dlopen here re-enters the dl interposer during bootstrap
 * and broke the il2cpp preload (`RTLD_DEFAULT lookup = 0x0`, then SIGSEGV at 0x135).
 *
 * Set PHX_GUEST_DNS=0 to fall straight through to bionic (A/B switch).
 */

#include <arpa/inet.h>
#include <atomic>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "phx_guest_abi.h"

/* Linker64 entry points, re-exported by ld-android.so.  Weak so a sysroot without them links. */
extern "C" void *__loader_dlsym(void *handle, const char *name, const void *caller)
    __attribute__((weak));

namespace {

using GetAddrInfoFn = int (*)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
using FreeAddrInfoFn = void (*)(struct addrinfo *);

GetAddrInfoFn g_realGetAddrInfo = nullptr;
FreeAddrInfoFn g_realFreeAddrInfo = nullptr;
std::atomic<bool> g_resolved{false};
std::atomic<bool> g_disabled{false};
std::atomic<int> g_lookupCount{0};
std::atomic<int> g_lookupFail{0};

void ResolveReal() {
  bool expected = false;
  if (!g_resolved.compare_exchange_strong(expected, true)) return;
  if (const char *v = getenv("PHX_GUEST_DNS")) {
    g_disabled.store(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
  }
  if (__loader_dlsym) {
    g_realGetAddrInfo = reinterpret_cast<GetAddrInfoFn>(
        __loader_dlsym(RTLD_NEXT, "getaddrinfo", __builtin_return_address(0)));
    g_realFreeAddrInfo = reinterpret_cast<FreeAddrInfoFn>(
        __loader_dlsym(RTLD_NEXT, "freeaddrinfo", __builtin_return_address(0)));
  }
}

// The host returns a flat, self-describing answer so this file never has to agree
// with the host's struct addrinfo layout (which differs from bionic's):
//
//   [u32 count]
//   count * { u8 family; u8 protocol; u16 port; u8 addr[16]; u32 socktype; }
//
// family is AF_INET (addr[0..3] used) or AF_INET6 (addr[0..15] used).  `port`
// already has the service applied, so the caller only has to copy it out.
struct HostAnswer {
  uint32_t count;
  // Followed by `count` records; read through a byte cursor below.
};

struct HostRecord {
  uint8_t family;
  uint8_t protocol;
  uint16_t port;
  uint8_t addr[16];
  uint32_t socktype;
};

size_t HostRecordSize() { return 1 + 1 + 2 + 16 + 4; }

}  // namespace

extern "C" unsigned long ReaGuestDnsLookups() { return (unsigned long)g_lookupCount.load(std::memory_order_relaxed); }
extern "C" unsigned long ReaGuestDnsFailures() { return (unsigned long)g_lookupFail.load(std::memory_order_relaxed); }

/*
 * Interposed getaddrinfo.  Everything the guest asks for is resolved by the host,
 * which has a working resolver; the result is rebuilt as a bionic addrinfo chain.
 */
extern "C" __attribute__((visibility("default"))) int getaddrinfo(const char *node, const char *service,
                                                                  const struct addrinfo *hints,
                                                                  struct addrinfo **res) {
  ResolveReal();
  if (g_disabled.load() || !g_realGetAddrInfo) {
    return g_realGetAddrInfo ? g_realGetAddrInfo(node, service, hints, res) : EAI_FAIL;
  }
  if (!node || !res) return EAI_NONAME;

  const int n = g_lookupCount.fetch_add(1, std::memory_order_relaxed) + 1;

  // AI_NUMERICHOST means "this is already an address, do not look it up".  Let
  // bionic handle it: it needs no DNS and it keeps literal-address parsing in
  // one place.
  if (hints && (hints->ai_flags & AI_NUMERICHOST)) {
    return g_realGetAddrInfo(node, service, hints, res);
  }

  // Ask the host.  Cap the reply so a hostile or broken answer cannot overflow
  // the guest stack; 16 records is far beyond anything a name needs.
  static thread_local uint8_t buffer[4 + 16 * (1 + 1 + 2 + 16 + 4)];
  const uint64_t written = phx_hc4(PHX_HC_NET_RESOLVE, (uint64_t)(uintptr_t)node,
                                   (uint64_t)(uintptr_t)service, (uint64_t)(uintptr_t)buffer,
                                   (uint64_t)sizeof(buffer));
  if (written < 4) {
    g_lookupFail.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8 || n % 50 == 0) {
      fprintf(stderr, "[phx] guest dns: %s FAILED (host returned %llu)\n", node,
              (unsigned long long)written);
    }
    return EAI_AGAIN;
  }

  uint32_t count = 0;
  memcpy(&count, buffer, 4);
  if (count == 0 || 4 + (size_t)count * HostRecordSize() > written || count > 16) {
    g_lookupFail.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8 || n % 50 == 0) {
      fprintf(stderr, "[phx] guest dns: %s bad answer (count=%u written=%llu)\n", node, count,
              (unsigned long long)written);
    }
    return EAI_AGAIN;
  }

  // Build the chain back to front so ai_next links are set once.  Each addrinfo
  // and its sockaddr are one allocation, which is what bionic's own freeaddrinfo
  // walks: it frees ai_addr and the node, so a single block for both would make
  // bionic's free a double free.  Hence two allocations per record.
  struct addrinfo *head = nullptr;
  for (uint32_t i = count; i-- > 0;) {
    HostRecord rec;
    memcpy(&rec, buffer + 4 + (size_t)i * HostRecordSize(), sizeof(rec));

    const size_t addrlen = rec.family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
    auto *info = static_cast<struct addrinfo *>(calloc(1, sizeof(struct addrinfo)));
    auto *sa = static_cast<struct sockaddr *>(calloc(1, addrlen));
    if (!info || !sa) {
      free(info);
      free(sa);
      // Free what we already built, then report the failure.
      for (struct addrinfo *p = head; p;) {
        struct addrinfo *next = p->ai_next;
        free(p->ai_addr);
        free(p);
        p = next;
      }
      g_lookupFail.fetch_add(1, std::memory_order_relaxed);
      return EAI_MEMORY;
    }

    if (rec.family == AF_INET6) {
      auto *sin6 = reinterpret_cast<sockaddr_in6 *>(sa);
      sin6->sin6_family = AF_INET6;
      sin6->sin6_port = htons(rec.port);
      memcpy(&sin6->sin6_addr, rec.addr, 16);
    } else {
      auto *sin = reinterpret_cast<sockaddr_in *>(sa);
      sin->sin_family = AF_INET;
      sin->sin_port = htons(rec.port);
      memcpy(&sin->sin_addr, rec.addr, 4);
    }

    info->ai_family = rec.family;
    info->ai_socktype = (int)rec.socktype;
    info->ai_protocol = rec.protocol;
    info->ai_addrlen = (socklen_t)addrlen;
    info->ai_addr = sa;
    info->ai_canonname = nullptr;  // bionic would strdup(node) for AI_CANONNAME; not needed.
    info->ai_next = head;
    head = info;
  }

  if (n <= 8 || n % 50 == 0) {
    char text[INET6_ADDRSTRLEN] = {0};
    HostRecord first;
    memcpy(&first, buffer + 4, sizeof(first));
    inet_ntop(first.family == AF_INET6 ? AF_INET6 : AF_INET, first.addr, text, sizeof(text));
    fprintf(stderr, "[phx] guest dns: %s -> %u record(s), first %s\n", node, count, text);
  }

  *res = head;
  return 0;
}
