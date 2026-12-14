/*
 * net_dns.cpp - resolve guest DNS lookups on the host.
 *
 * Android bionic does not read /etc/resolv.conf; it asks netd over
 * /dev/socket/dnsproxyd.  There is no netd in this sysroot, so every guest
 * getaddrinfo fails and the game's own C# HTTP dies with
 * `System.Net.Sockets.SocketException: Could not resolve host
 * 'rak3ffdi.cloud.tds1.tapapis.cn'`.  TCP itself is fine: sys_net.cpp already
 * forwards socket/connect/sendto/recvfrom to real host sockets.
 *
 * guest/src/platform/net_dns.cpp interposes getaddrinfo and calls this.  The
 * answer is a flat, self-describing record array rather than a struct addrinfo
 * chain, because the host's addrinfo layout is not bionic's and copying one into
 * the other would be a silent memory-corruption bug.  See PHX_HC_NET_RESOLVE in
 * guest/compat/include/phx_guest_abi.h for the exact wire format.
 */

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "phx/hostcall.h"
#include "phx/runtime.h"

namespace phx {
namespace {

constexpr size_t kRecordSize = 1 + 1 + 2 + 16 + 4;
constexpr size_t kMaxRecords = 16;

// Mirrors the guest-side struct in net_dns.cpp.  Packed by hand on the wire, so
// no compiler padding may leak in: the guest reads these fields at fixed offsets.
void WriteU8(uint8_t*& p, uint8_t v) { *p++ = v; }
void WriteU16(uint8_t*& p, uint16_t v) {
  std::memcpy(p, &v, sizeof v);
  p += sizeof v;
}
void WriteU32(uint8_t*& p, uint32_t v) {
  std::memcpy(p, &v, sizeof v);
  p += sizeof v;
}

// (const char* node, const char* service, void* out, u64 cap) -> u64 bytes written
void HostNetResolve(uint64_t* x, Vec128*) {
  const char* node = reinterpret_cast<const char*>(x[0]);
  const char* service = reinterpret_cast<const char*>(x[1]);
  uint8_t* out = reinterpret_cast<uint8_t*>(x[2]);
  const uint64_t cap = x[3];

  if (!node || !out || cap < 4) {
    x[0] = 0;
    return;
  }

  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  // Do not ask the host to append the search domains: the guest asked for an
  // absolute name, and the host's /etc/resolv.conf is not the guest's.
  hints.ai_flags = AI_ADDRCONFIG;

  struct addrinfo* result = nullptr;
  const int rc = ::getaddrinfo(node, (service && *service) ? service : nullptr, &hints, &result);
  if (rc != 0 || !result) {
    std::fprintf(stderr, "[phx] net.resolve: %s failed (%s)\n", node, ::gai_strerror(rc));
    x[0] = 0;
    return;
  }

  // Skip the connectionless duplicates: a name usually resolves to the same
  // address once per socktype, and handing the guest a SOCK_DGRAM entry it never
  // asked for would make .NET's Socket connect the wrong way.
  std::vector<uint8_t> records;
  records.reserve(kMaxRecords * kRecordSize);
  size_t count = 0;
  for (struct addrinfo* ai = result; ai && count < kMaxRecords; ai = ai->ai_next) {
    if (ai->ai_socktype != SOCK_STREAM) continue;
    if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6) continue;

    uint8_t addr[16] = {0};
    uint16_t port = 0;
    if (ai->ai_family == AF_INET) {
      auto* sin = reinterpret_cast<struct sockaddr_in*>(ai->ai_addr);
      std::memcpy(addr, &sin->sin_addr, 4);
      port = ntohs(sin->sin_port);
    } else {
      auto* sin6 = reinterpret_cast<struct sockaddr_in6*>(ai->ai_addr);
      std::memcpy(addr, &sin6->sin6_addr, 16);
      port = ntohs(sin6->sin6_port);
    }

    // Serialise into a fixed local record, then append the whole thing.  Writing
    // through a pointer taken before the vector grows would be a use-after-free.
    uint8_t record[kRecordSize];
    uint8_t* p = record;
    WriteU8(p, static_cast<uint8_t>(ai->ai_family));
    WriteU8(p, static_cast<uint8_t>(ai->ai_protocol));
    WriteU16(p, port);
    std::memcpy(p, addr, 16);
    p += 16;
    WriteU32(p, static_cast<uint32_t>(ai->ai_socktype));
    records.insert(records.end(), record, record + kRecordSize);
    ++count;
  }
  ::freeaddrinfo(result);

  if (count == 0) {
    std::fprintf(stderr, "[phx] net.resolve: %s resolved but yielded no usable address\n", node);
    x[0] = 0;
    return;
  }

  const size_t total = 4 + records.size();
  if (total > cap) {
    std::fprintf(stderr, "[phx] net.resolve: %s answer (%zu B) exceeds guest buffer (%llu B)\n",
                 node, total, static_cast<unsigned long long>(cap));
    x[0] = 0;
    return;
  }

  uint8_t* p = out;
  WriteU32(p, static_cast<uint32_t>(count));
  std::memcpy(p, records.data(), records.size());

  char text[INET6_ADDRSTRLEN] = {0};
  const uint8_t* first = records.data() + 4;  // family (1), protocol (1), port (2), then addr
  ::inet_ntop(records[0] == AF_INET6 ? AF_INET6 : AF_INET, first, text, sizeof text);
  std::fprintf(stderr, "[phx] net.resolve: %s -> %zu record(s), first %s\n", node, count, text);

  x[0] = total;
}

}  // namespace

/*
 * The guest's Java-side TLS facade (javax/net/ssl/X509TrustManager) hands its
 * accepted issuers to Unity's native TLS verifier.  With no entries, every
 * HTTPS request the game makes itself fails:
 *
 *     TLS_SYSTEM_ROOTS count=0 (native TLS keeps certificate verification)
 *     E/Unity: Curl error 60: Cert verify failed. ... UnityTls error code: 7
 *
 * Guest ReaAddSystemTrustRoot() already knows how to store a DER certificate,
 * it simply had no caller.  So we walk the host's PEM bundle and return the
 * certificates one at a time.
 *
 * (void* out, u64 cap) -> u64 bytes written, 0 = no more.
 *
 * PEM is the host's format; the guest stores raw DER, so the base64 body is
 * decoded here.  The first byte of a DER certificate is 0x30 (SEQUENCE) and the
 * guest validates that plus a 256..16384 length, so anything malformed is
 * dropped on the far side rather than trusted.
 */
void HostNetTrustRoots(uint64_t* x, Vec128*) {
  uint8_t* out = reinterpret_cast<uint8_t*>(x[0]);
  const uint64_t cap = x[1];
  if (!out || cap < 1024) {
    x[0] = 0;
    return;
  }

  static FILE* bundle = nullptr;
  static bool tried = false;
  static const char* const kBundles[] = {
      "/etc/ssl/certs/ca-certificates.crt",       // Debian/Ubuntu
      "/etc/pki/tls/certs/ca-bundle.crt",         // RHEL/Fedora
      "/etc/ssl/ca-bundle.pem",                   // openSUSE/Arch
      "/usr/local/etc/ssl/cert.pem",              // FreeBSD/macOS-ish
  };
  if (!tried) {
    tried = true;
    // PHX_TRUST_BUNDLE lets a user point at a private CA without editing code.
    if (const char* custom = std::getenv("PHX_TRUST_BUNDLE")) {
      bundle = std::fopen(custom, "rb");
      if (bundle) std::fprintf(stderr, "[phx] net.trust_roots: using %s\n", custom);
    }
    for (size_t i = 0; !bundle && i < sizeof kBundles / sizeof kBundles[0]; ++i) {
      bundle = std::fopen(kBundles[i], "rb");
      if (bundle) std::fprintf(stderr, "[phx] net.trust_roots: using %s\n", kBundles[i]);
    }
    if (!bundle) {
      std::fprintf(stderr, "[phx] net.trust_roots: no CA bundle found; guest TLS will fail\n");
    }
  }
  if (!bundle) {
    x[0] = 0;
    return;
  }

  static const char kBegin[] = "-----BEGIN CERTIFICATE-----";
  static const char kEnd[] = "-----END CERTIFICATE-----";

  char line[4096];
  bool inside = false;
  std::string b64;
  while (std::fgets(line, sizeof line, bundle)) {
    if (!inside) {
      if (std::strstr(line, kBegin)) {
        inside = true;
        b64.clear();
      }
      continue;
    }
    if (std::strstr(line, kEnd)) {
      inside = false;

      // Strip whitespace the PEM line wrapping inserted, then decode.  No
      // OpenSSL here (the tree deliberately links none), so the base64 decode
      // is written out by hand.
      std::string packed;
      packed.reserve(b64.size());
      for (char c : b64) {
        if (c > ' ') packed.push_back(c);
      }
      if (packed.size() < 4) continue;

      static const int8_t kDecode[256] = {
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, 62, -1, -1, -1, 63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -1, -1,
          -1, -1, 0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18,
          19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1, -1, 26, 27, 28, 29, 30, 31, 32, 33,
          34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
          -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      };

      size_t decoded = 0;
      uint32_t accumulator = 0;
      int bits = 0;
      for (char c : packed) {
        const int8_t value = kDecode[static_cast<unsigned char>(c)];
        if (value < 0) break;  // '=' padding or a stray byte: stop, keep what we have
        accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
          bits -= 8;
          if (decoded >= cap) break;
          out[decoded++] = static_cast<uint8_t>((accumulator >> bits) & 0xff);
        }
      }
      if (decoded == 0) continue;

      std::fprintf(stderr, "[phx] net.trust_roots: +1 certificate (%zu B DER)\n", decoded);
      x[0] = decoded;
      return;  // One certificate per call; the guest loops until it sees 0.
    }
    b64.append(line);
  }

  // Reached EOF: the guest's next call must see 0, and we must not rewind or we
  // would hand out the same certificates forever.
  std::fprintf(stderr, "[phx] net.trust_roots: bundle exhausted\n");
  x[0] = 0;
}

void RegisterNetHostFns() {
  RegisterHostFn("phx.net.resolve", HostNetResolve);
  RegisterHostFn("phx.net.trust_roots", HostNetTrustRoots);
}

}  // namespace phx
