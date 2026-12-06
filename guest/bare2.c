// Second freestanding aarch64 guest: exercises the file, memory and thread
// syscalls end-to-end with no libc at all.
typedef unsigned long u64;
typedef long s64;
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
static void kv(const char* k, long v) { puts_(k); putn(v); puts_("\n"); }

struct dirent64 { u64 ino; s64 off; unsigned short reclen; unsigned char type; char name[]; };
static volatile int g_flag;
static volatile u64 g_tid_word;

static int child(void* arg) {
  (void)arg;
  puts_("  [child thread] alive, tid=");
  putn(sc6(178, 0,0,0,0,0,0));
  puts_("\n");
  __atomic_store_n(&g_flag, 1, __ATOMIC_RELEASE);
  sc6(98, (long)&g_flag, 1 /*FUTEX_WAKE*/, 1, 0, 0, 0);
  return 0;
}

void _start(void) {
  puts_("== file syscalls ==\n");
  const char* path = "/system/bin/arm64/linker64";
  long fd = sc6(56, -100 /*AT_FDCWD*/, (long)path, 0 /*O_RDONLY*/, 0, 0, 0);
  kv("openat(linker64) = ", fd);
  if (fd >= 0) {
    unsigned char hdr[20];
    kv("read(20) = ", sc6(63, fd, (long)hdr, 20, 0, 0, 0));
    puts_("elf magic: "); sc6(64, 1, (long)hdr, 4, 0, 0, 0); puts_("\n");
    kv("machine (should be 183) = ", hdr[18] | (hdr[19] << 8));
    char st[128];
    kv("fstat = ", sc6(80, fd, (long)st, 0, 0, 0, 0));
    kv("st_mode (0x81ed = regular 0755) = ", ((u64*)st)[2] & 0xffffffff);
    kv("st_size = ", ((s64*)st)[6]);
    kv("lseek(SEEK_END) = ", sc6(62, fd, 0, 2, 0, 0, 0));
    kv("lseek(SEEK_SET, 0) = ", sc6(62, fd, 0, 0, 0, 0, 0));
    kv("close = ", sc6(57, fd, 0,0,0,0,0));
    kv("close again = ", sc6(57, fd, 0,0,0,0,0));
  }
  kv("openat(missing) = ", sc6(56, -100, (long)"/system/bin/nope", 0, 0,0,0));

  puts_("== getdents64 ==\n");
  long dfd = sc6(56, -100, (long)"/system/lib64/arm64", 0x10000 /*O_DIRECTORY*/, 0, 0, 0);
  kv("openat(lib dir) = ", dfd);
  if (dfd >= 0) {
    static char buf[2048] __attribute__((aligned(8)));
    long n = sc6(61, dfd, (long)buf, sizeof buf, 0, 0, 0);
    kv("getdents64 bytes = ", n);
    long off = 0; int shown = 0;
    while (off < n && shown < 6) {
      struct dirent64* d = (struct dirent64*)(buf + off);
      puts_("  "); puts_(d->name); puts_(" type="); putn(d->type);
      puts_(" ino="); putn((long)d->ino); puts_("\n");
      off += d->reclen; ++shown;
    }
    sc6(57, dfd, 0,0,0,0,0);
  }

  puts_("== memory syscalls ==\n");
  long mem = sc6(222, 0, 8192, 3 /*RW*/, 0x22 /*PRIVATE|ANON*/, -1, 0);
  kv("mmap(8k) = ", mem);
  if (mem > 0) {
    ((char*)mem)[0] = 'A'; ((char*)mem)[8191] = 'Z';
    kv("byte round trip = ", ((char*)mem)[8191]);
    kv("mprotect(RO) = ", sc6(226, mem, 8192, 1, 0,0,0));
    kv("munmap = ", sc6(215, mem, 8192, 0,0,0,0));
  }
  kv("brk(0) = ", sc6(214, 0, 0,0,0,0,0));

  puts_("== clocks ==\n");
  static long ts[2];
  kv("clock_gettime(MONOTONIC) = ", sc6(113, 1, (long)ts, 0,0,0,0));
  kv("  tv_sec = ", ts[0]);
  long tv[2] = {0, 20000000};
  kv("nanosleep(20ms) = ", sc6(101, (long)tv, 0, 0,0,0,0));
  kv("clock_gettime(MONOTONIC) = ", sc6(113, 1, (long)ts, 0,0,0,0));
  kv("  tv_sec = ", ts[0]);

  puts_("== clone + futex ==\n");
  static char stack[65536] __attribute__((aligned(16)));
  static long parent_tid_word, child_tid_word;
  // arm64 clone(flags, stack, parent_tidptr, tls, child_tidptr).
  long tid = sc6(220, 0x100 | 0x10000 | 0x200000 | 0x100000 /*VM|THREAD|CHILD_CLEARTID|PARENT_SETTID*/,
                 (long)stack + sizeof stack, (long)&parent_tid_word, 0, (long)&child_tid_word, 0);
  if (tid == 0) {
    // The child is released just past the svc, so it must not fall through.
    child(0);
    sc6(93, 0, 0,0,0,0,0);
    for (;;) {}
  }
  kv("clone(thread) = ", tid);
  if (tid > 0) {
    kv("  parent_settid word = ", parent_tid_word);
    // Wait until the child flips the flag, with a futex wait loop.
    for (int spins = 0; spins < 2000; ++spins) {
      if (__atomic_load_n(&g_flag, __ATOMIC_ACQUIRE)) break;
      long r = sc6(98, (long)&g_flag, 0 /*FUTEX_WAIT*/, 0, 0, 0, 0);
      if (r == 0) break;
    }
    kv("  flag after wait = ", __atomic_load_n(&g_flag, __ATOMIC_ACQUIRE));
    kv("  child_cleartid word = ", child_tid_word);
  }

  puts_("== done, exit_group(0)\n");
  sc6(94, 0, 0,0,0,0,0);
  for (;;) {}
}
