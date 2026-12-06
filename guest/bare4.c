// Fourth freestanding guest: execve into another static image, and report fds.
typedef unsigned long u64;
static long sc6(long n, long a, long b, long c, long d, long e, long f) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a;
  register long x1 __asm__("x1") = b;
  register long x2 __asm__("x2") = c;
  register long x3 __asm__("x3") = d;
  register long x4 __asm__("x4") = e;
  register long x5 __asm__("x5") = f;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
  return x0;
}
static u64 slen(const char* s) { u64 n = 0; while (s[n]) ++n; return n; }
static void puts_(const char* s) { sc6(64, 1, (long)s, (long)slen(s), 0, 0, 0); }
static void putn(long v) {
  char buf[24]; int i = 24;
  if (v < 0) { puts_("-"); v = -v; }
  if (!v) buf[--i] = '0';
  while (v) { buf[--i] = (char)('0' + v % 10); v /= 10; }
  sc6(64, 1, (long)&buf[i], 24 - i, 0, 0, 0);
}
void _start(void) {
  puts_("[bare4] before execve, pid="); putn(sc6(172,0,0,0,0,0,0)); puts_("\n");
  // Open a CLOEXEC fd that execve must close.
  long cloexec_fd = sc6(56, -100, (long)"/system/bin/arm64/bare", 0x2000000 /*O_CLOEXEC*/, 0,0,0);
  puts_("[bare4] cloexec fd = "); putn(cloexec_fd); puts_("\n");
  static const char* argv[] = {"bare", "from-bare4", 0};
  static const char* envp[] = {"PATH=/system/bin", 0};
  long r = sc6(221, (long)"/system/bin/arm64/bare", (long)argv, (long)envp, 0, 0, 0);
  puts_("[bare4] execve returned "); putn(r); puts_(" (should not happen)\n");
  sc6(94, 7, 0,0,0,0,0);
  for (;;) {}
}
