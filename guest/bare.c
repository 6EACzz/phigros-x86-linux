// A freestanding aarch64 guest: no libc, no relocations, raw syscalls only.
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
  puts_("bare aarch64 guest: write/64 works\n");
  puts_("getpid="); putn(sc6(172, 0,0,0,0,0,0));
  puts_(" gettid="); putn(sc6(178, 0,0,0,0,0,0));
  puts_(" uname="); putn(sc6(160, (long)&(char[390]){0}, 0,0,0,0,0));
  puts_(" getrandom="); putn(sc6(278, (long)&(char[16]){0}, 16, 0,0,0,0));
  puts_("\nexit_group(42)\n");
  sc6(94, 42, 0,0,0,0,0);
  for (;;) {}
}
