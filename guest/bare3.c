// Third freestanding aarch64 guest: signals, IPC and misc syscalls.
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

struct iovec { void* base; u64 len; };
struct pollfd { int fd; short events, revents; };
struct epoll_event { unsigned events; unsigned pad; u64 data; };
struct utsname { char sys[65], node[65], rel[65], ver[65], mach[65], dom[65]; };
struct statfs_ { s64 f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_fsid[2], f_namelen, f_frsize, f_flags, f_spare[4]; };

static volatile int got_sig = -1;
static void handler(int sig) { got_sig = sig; }

void _start(void) {
  puts_("== uname / statfs ==\n");
  static struct utsname u;
  kv("uname = ", sc6(160, (long)&u, 0,0,0,0,0));
  puts_("  machine: "); puts_(u.mach); puts_("\n");
  static struct statfs_ sf;
  kv("statfs(/system) = ", sc6(43, (long)"/system", (long)&sf, 0,0,0,0));
  kv("  f_bsize = ", sf.f_bsize); kv("  f_blocks = ", sf.f_blocks);

  puts_("== signals ==\n");
  // struct sigaction is 32 bytes: handler, flags, restorer, mask.
  static u64 sa[4]; sa[0] = (u64)&handler; sa[1] = 0x10000000 /*SA_RESTART*/; sa[2] = 0; sa[3] = 0;
  kv("rt_sigaction(SIGUSR1) = ", sc6(134, 10, (long)sa, 0, 8, 0, 0));
  static u64 readback[4];
  kv("rt_sigaction read back = ", sc6(134, 10, 0, (long)readback, 8, 0, 0));
  kv("  installed handler == ours = ", readback[0] == (u64)&handler);
  kv("kill(self, SIGUSR1) = ", sc6(129, sc6(172,0,0,0,0,0,0), 10, 0,0,0,0));
  kv("  got_sig immediately after kill = ", got_sig);
  // Delivery happens when the guest returns to user mode, so force a block boundary.
  for (int i = 0; i < 3; ++i) sc6(124, 0, 0, 0, 0, 0, 0);  // sched_yield
  kv("  got_sig after a block boundary = ", got_sig);
  u64 block[1] = {1ull << (16 - 1)};  // SIGSTKFLT, harmless
  kv("rt_sigprocmask(BLOCK) = ", sc6(135, 0, (long)block, 0, 8, 0, 0));
  kv("rt_sigprocmask(UNBLOCK) = ", sc6(135, 1, (long)block, 0, 8, 0, 0));

  puts_("== writev ==\n");
  struct iovec iov[2]; iov[0].base = (void*)"abc"; iov[0].len = 3;
  iov[1].base = (void*)"def\n"; iov[1].len = 4;
  kv("writev = ", sc6(66, 1, (long)iov, 2, 0,0,0));

  puts_("== eventfd + epoll ==\n");
  long ev = sc6(19, 0, 0, 0, 0, 0, 0);
  kv("eventfd2 = ", ev);
  long ep = sc6(20, 0, 0, 0, 0, 0, 0);
  kv("epoll_create1 = ", ep);
  static struct epoll_event evt;
  evt.events = 1 /*EPOLLIN*/; evt.pad = 0; evt.data = 0xdeadbeef;
  kv("epoll_ctl(ADD eventfd) = ", sc6(21, ep, 1 /*ADD*/, ev, (long)&evt, 0, 0));
  static struct pollfd pfd;
  pfd.fd = ev; pfd.events = 1; pfd.revents = 0;
  static long tv0[2] = {0, 0};
  kv("ppoll(timeout 0, not ready) = ", sc6(73, (long)&pfd, 1, (long)tv0, 0, 8, 0));
  kv("  revents = ", pfd.revents);
  long one = 1;
  kv("write(eventfd, 1) = ", sc6(64, ev, (long)&one, 8, 0,0,0));
  static struct epoll_event out;
  static long tv5[2] = {5, 0};
  kv("epoll_pwait = ", sc6(22, ep, (long)&out, 1, (long)tv5, 0, 8));
  kv("  events = ", out.events);
  puts_("  data == 0xdeadbeef: "); putn(out.data == 0xdeadbeefULL); puts_("\n");
  static u64 ctr;
  kv("read(eventfd) = ", sc6(63, ev, (long)&ctr, 8, 0,0,0));
  kv("  counter = ", ctr);

  puts_("== socketpair ==\n");
  static int sv[2];
  kv("socketpair(AF_UNIX, SOCK_STREAM) = ", sc6(199, 1, 1, 0, (long)sv, 0, 0));
  if (sv[0] > 0) {
    kv("send(sv[0], hi) = ", sc6(206, sv[0], (long)"hi\n", 3, 0, 0, 0));
    static char rb[16];
    kv("recv(sv[1]) = ", sc6(207, sv[1], (long)rb, sizeof rb, 0, 0, 0));
    puts_("  got: "); sc6(64, 1, (long)rb, 3, 0,0,0);
    sc6(57, sv[0], 0,0,0,0,0); sc6(57, sv[1], 0,0,0,0,0);
  }

  puts_("== misc ==\n");
  kv("set_tid_address = ", sc6(96, 0, 0,0,0,0,0));
  kv("getpid = ", sc6(172, 0,0,0,0,0,0));
  kv("getppid = ", sc6(173, 0,0,0,0,0,0));
  kv("sched_getaffinity = ", sc6(123, 0, 8, (long)&u, 0,0,0));
  kv("  cpu mask = ", ((u64*)&u)[0]);
  kv("madvise(MADV_DONTNEED on arena) = ", sc6(233, 0x20feb00000UL, 4096, 4, 0,0,0));

  puts_("== done, exit(0)\n");
  sc6(93, 0, 0,0,0,0,0);
  for (;;) {}
}
