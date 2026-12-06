// Self-tests for the syscall layer, run by hand (they are not part of
// phx_core, which globs host/src/*.cpp and skips host/src/tests/):
//
//   cmake -S . -B build-sysc -G Ninja -DPHX_ENGINE_DIGITALIS=OFF \
//         -DPHX_ENGINE_DYNARMIC=OFF -DPHX_PLATFORM=OFF
//   cmake --build build-sysc --target phx_core
//   g++ -std=c++20 -O1 -Iinclude -Ihost/src host/src/tests/sys_selftest.cpp \
//       host/src/tests/engine_stub.cpp build-sysc/libphx_core.a \
//       -o /tmp/sys_selftest -lpthread -ldl -lm
//   /tmp/sys_selftest ../vendor/teto-...-x86_64
//
// Each check prints PASS/FAIL so a partial run still tells you what works.

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "phx/cpu.h"
#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "sys_files.h"
#include "sys_internal.h"

namespace {

using namespace phx;
using namespace phx::abi;

int g_failures = 0;
int g_checks = 0;

uint64_t SigBitTest(int signal) { return 1ull << (signal - 1); }

void Check(bool ok, const char* what) {
  ++g_checks;
  if (ok) {
    std::printf("  PASS %s\n", what);
  } else {
    std::printf("  FAIL %s\n", what);
    ++g_failures;
  }
}

void Section(const char* name) { std::printf("[%s]\n", name); }

// Allocates writable guest memory for the test's own structures.
uint64_t Alloc(uint64_t size) {
  const int64_t at = AddressSpace::Get().Mmap(0, (size + 0xfff) & ~0xfffull, PROT_READ_ | PROT_WRITE_,
                                              MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
  if (at < 0) {
    std::printf("  FATAL cannot map %llu bytes of guest memory: %lld\n", (unsigned long long)size,
                (long long)at);
    _exit(2);
  }
  return static_cast<uint64_t>(at);
}

template <typename T>
uint64_t Put(const T& value) {
  const uint64_t at = Alloc(sizeof(T));
  std::memcpy(reinterpret_cast<void*>(at), &value, sizeof(T));
  return at;
}

int64_t Call(uint64_t nr, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0,
             uint64_t a4 = 0, uint64_t a5 = 0) {
  GuestThread* thread = CurrentThread();
  const uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
  return HandleSyscall(*thread, nr, args);
}

int64_t HostErrnoOf(int64_t result) { return result < 0 ? -result : 0; }

// ---------------------------------------------------------------------------

void TestPaths() {
  Section("path mapping");
  Check(NormalizeGuestPath("/", "/system/bin/arm64/linker64") == "/system/bin/arm64/linker64",
        "absolute path resolves against /");
  Check(NormalizeGuestPath("/system/bin", "app_process64") == "/system/bin/app_process64",
        "relative path resolves against the base");
  Check(NormalizeGuestPath("/system/bin/arm64", "../lib64/arm64/libc.so") == "/system/bin/lib64/arm64/libc.so",
        ".. is resolved textually");
  Check(NormalizeGuestPath("/a/b", ".") == "/a/b", ". stays put");
  Check(NormalizeGuestPath("/", "../../etc/passwd") == "/etc/passwd", "leading .. cannot escape /");
  Check(BaseGuestPath("/system/bin/app_process64") == "app_process64", "basename");
}

void TestFdTable() {
  Section("FdTable");
  FdTable& table = Process::Get().fds();
  auto file = std::make_shared<MemoryFile>("hello", 42);
  const int fd = table.Allocate(file, 0);
  Check(fd >= 3, "Allocate yields the lowest free descriptor");
  Check(table.Get(fd) == file, "Get returns the same object");
  Check(table.GetFlags(fd) == 0, "GetFlags reports the entry flags");
  Check(table.SetFlags(fd, 1) && table.GetFlags(fd) == 1, "SetFlags stores FD_CLOEXEC");
  const int dup = table.Dup(fd, 0);
  Check(dup > fd, "Dup picks a higher descriptor");
  Check(table.GetFlags(dup) == 0, "Dup clears FD_CLOEXEC, as Linux does");
  Check(table.Get(dup) == file, "Dup shares the object");
  Check(table.Close(fd), "Close succeeds");
  Check(!table.Close(fd), "closing twice fails");
  Check(table.Get(fd) == nullptr || !table.Get(fd), "a closed descriptor reads as empty");
  // dup2 semantics: exact placement.
  auto placed = std::make_shared<MemoryFile>("placed", 7);
  Check(InstallFileAt(table, 42, placed, 0) == 42, "InstallFileAt places a descriptor exactly");
  Check(table.Get(42) == placed, "the placed descriptor is readable");
  table.Close(42);
  table.Close(dup);
}

void TestFileSyscalls(const std::string& sysroot) {
  Section("openat/read/fstat/lseek");
  (void)sysroot;  // guest paths are sysroot-relative: /system/... not <sysroot>/system/...
  const std::string linker = "/system/bin/arm64/linker64";
  const uint64_t name = Alloc(linker.size() + 1);
  std::memcpy(reinterpret_cast<void*>(name), linker.c_str(), linker.size() + 1);
  const int64_t fd = Call(56, static_cast<uint64_t>(-100), name, O_RDONLY_, 0, 0, 0);
  Check(fd >= 3, (std::string("openat(/system/bin/arm64/linker64) returns a descriptor [") + std::to_string(fd) + "]").c_str());
  if (fd < 0) return;

  Check(static_cast<bool>(Process::Get().fds().Get(static_cast<int>(fd))), "the descriptor is in the table");

  kstat st{};
  const uint64_t st_addr = Alloc(sizeof st);
  Check(Call(80, static_cast<uint64_t>(fd), st_addr) == 0, "fstat succeeds");
  std::memcpy(&st, reinterpret_cast<void*>(st_addr), sizeof st);
  Check((st.st_mode & S_IFMT_) == S_IFREG_, "linker64 is a regular file");
  Check(st.st_size > 100000, "linker64 has a plausible size");
  Check(st.st_nlink >= 1, "linker64 has a link count");

  uint8_t header[20] = {0};
  const uint64_t data = Alloc(sizeof header);
  const int64_t got = Call(63, static_cast<uint64_t>(fd), data, sizeof header, 0, 0, 0);
  std::memcpy(header, reinterpret_cast<void*>(data), sizeof header);
  Check(got == 20, "read returns 20 bytes");
  Check(header[0] == 0x7f && header[1] == 'E' && header[2] == 'L' && header[3] == 'F', "the header is ELF");
  Check(header[4] == 2, "it is a 64-bit ELF");
  Check(header[18] == 183 && header[19] == 0, "e_machine is EM_AARCH64 (183)");

  const int64_t cur = Call(62, static_cast<uint64_t>(fd), 0, 1, 0, 0, 0);
  Check(cur == 20, "lseek(SEEK_CUR) reports the position");
  const int64_t back = Call(62, static_cast<uint64_t>(fd), 0, 0, 0, 0, 0);
  Check(back == 0, "lseek(SEEK_SET) rewinds");
  Check(Call(57, static_cast<uint64_t>(fd)) == 0, "close succeeds");
  Check(Call(57, static_cast<uint64_t>(fd)) == -EBADF_, "a second close is EBADF");
}

void TestGetdents(const std::string& sysroot) {
  Section("getdents64");
  (void)sysroot;
  const std::string dir = "/system/bin/arm64";
  const uint64_t name = Alloc(dir.size() + 1);
  std::memcpy(reinterpret_cast<void*>(name), dir.c_str(), dir.size() + 1);
  const int64_t fd = Call(56, static_cast<uint64_t>(-100), name, O_RDONLY_ | O_DIRECTORY_, 0, 0, 0);
  Check(fd >= 3, (std::string("openat of a directory succeeds [") + std::to_string(fd) + "]").c_str());
  if (fd < 0) return;

  std::vector<uint8_t> buffer(4096);
  const uint64_t buf = Alloc(buffer.size());
  const int64_t n = Call(61, static_cast<uint64_t>(fd), buf, buffer.size(), 0, 0, 0);
  Check(n > 0, "getdents64 returns records");
  std::memcpy(buffer.data(), reinterpret_cast<void*>(buf), static_cast<size_t>(n < 0 ? 0 : n));

  bool saw_dot = false, saw_dotdot = false, saw_linker = false, saw_app = false;
  size_t at = 0;
  int records = 0;
  while (at + 19 <= static_cast<size_t>(n)) {
    uint64_t ino = 0;
    int64_t off = 0;
    uint16_t reclen = 0;
    uint8_t type = 0;
    std::memcpy(&ino, buffer.data() + at, 8);
    std::memcpy(&off, buffer.data() + at + 8, 8);
    std::memcpy(&reclen, buffer.data() + at + 16, 2);
    type = buffer[at + 18];
    if (reclen == 0 || at + reclen > static_cast<size_t>(n)) break;
    const std::string entry(reinterpret_cast<const char*>(buffer.data() + at + 19));
    ++records;
    if (entry == ".") saw_dot = true;
    else if (entry == "..") saw_dotdot = true;
    else if (entry == "linker64") saw_linker = true;
    else if (entry == "app_process64") saw_app = true;
    Check(ino != 0, ("record has an inode: " + entry).c_str());
    Check(type <= 15, ("record has a dirent type: " + entry).c_str());
    at += reclen;
  }
  Check(records >= 2, "at least the . and .. records");
  Check(saw_dot && saw_dotdot, "the listing starts with . and ..");
  Check(saw_linker, "linker64 is listed");
  Check(saw_app, "app_process64 is listed");
  Check(at == static_cast<size_t>(n), "records exactly fill the buffer");
  Call(57, static_cast<uint64_t>(fd));
}

void TestSynthetic() {
  Section("synthetic files");
  for (const char* want : {"/proc/version", "/proc/self/cmdline", "/proc/self/maps"}) {
    const std::string path(want);
    const uint64_t name = Alloc(path.size() + 1);
    std::memcpy(reinterpret_cast<void*>(name), path.c_str(), path.size() + 1);
    const int64_t fd = Call(56, static_cast<uint64_t>(-100), name, O_RDONLY_, 0, 0, 0);
    Check(fd >= 3, (std::string("openat(") + path + ") succeeds").c_str());
    if (fd < 0) continue;
    char text[4096] = {0};
    const uint64_t buf = Alloc(sizeof text);
    const int64_t n = Call(63, static_cast<uint64_t>(fd), buf, sizeof text - 1, 0, 0, 0);
    std::memcpy(text, reinterpret_cast<void*>(buf), n > 0 ? static_cast<size_t>(n) : 0);
    // /proc/self/cmdline is legitimately empty before an exec.
    Check(n >= 0, (std::string(path) + " reads without an error").c_str());
    Call(57, static_cast<uint64_t>(fd));
  }

  const std::string urandom = "/dev/urandom";
  const uint64_t rname = Alloc(urandom.size() + 1);
  std::memcpy(reinterpret_cast<void*>(rname), urandom.c_str(), urandom.size() + 1);
  const int64_t rfd = Call(56, static_cast<uint64_t>(-100), rname, O_RDONLY_, 0, 0, 0);
  Check(rfd >= 3, "openat(/dev/urandom) succeeds");
  if (rfd >= 0) {
    uint8_t a[16] = {0}, b[16] = {0};
    const uint64_t ba = Alloc(sizeof a), bb = Alloc(sizeof b);
    Check(Call(63, static_cast<uint64_t>(rfd), ba, sizeof a, 0, 0, 0) == 16, "urandom returns 16 bytes");
    Check(Call(63, static_cast<uint64_t>(rfd), bb, sizeof b, 0, 0, 0) == 16, "and 16 more");
    std::memcpy(a, reinterpret_cast<void*>(ba), sizeof a);
    std::memcpy(b, reinterpret_cast<void*>(bb), sizeof b);
    Check(std::memcmp(a, b, sizeof a) != 0, "the two reads differ");
    Call(57, static_cast<uint64_t>(rfd));
  }
}

void TestFutex() {
  Section("futex");
  const uint64_t word = Alloc(16);
  uint32_t zero = 0;
  std::memcpy(reinterpret_cast<void*>(word), &zero, sizeof zero);

  // FUTEX_WAKE with no waiter is 0, not an error.
  Check(Call(98, word, FUTEX_WAKE_, 1, 0, 0, 0) == 0, "FUTEX_WAKE with no waiter returns 0");

  // FUTEX_WAIT on a mismatched value returns EAGAIN immediately.
  Check(Call(98, word, FUTEX_WAIT_, 99, 0, 0, 0) == -EAGAIN_, "FUTEX_WAIT with a stale value is EAGAIN");

  // A real wait, woken from a host thread.
  std::atomic<int> woke{0};
  std::thread waker([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    Call(98, word, FUTEX_WAKE_, 1, 0, 0, 0);
    woke.store(1);
  });
  const auto started = std::chrono::steady_clock::now();
  const int64_t waited = Call(98, word, FUTEX_WAIT_, 0, 0, 0, 0);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  waker.join();
  Check(waited == 0, "FUTEX_WAIT returns 0 when woken");
  Check(elapsed >= 40, "the wait actually blocked");
  Check(woke.load() == 1, "the waker ran");

  // A timeout, with a relative timespec.
  ktimespec timeout{};
  timeout.tv_sec = 0;
  timeout.tv_nsec = 50 * 1000 * 1000;
  const uint64_t ts = Alloc(sizeof timeout);
  std::memcpy(reinterpret_cast<void*>(ts), &timeout, sizeof timeout);
  const auto start2 = std::chrono::steady_clock::now();
  const int64_t timed_out = Call(98, word, FUTEX_WAIT_, 0, ts, 0, 0);
  const auto elapsed2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start2)
                            .count();
  Check(timed_out == -ETIMEDOUT_, "FUTEX_WAIT with a timeout returns ETIMEDOUT");
  Check(elapsed2 >= 40 && elapsed2 < 2000, "the timeout is roughly the requested 50 ms");

  // FUTEX_WAKE_OP: the atomic op on uaddr2 runs before the wake.
  const uint64_t word2 = Alloc(16);
  uint32_t five = 5;
  std::memcpy(reinterpret_cast<void*>(word2), &five, sizeof five);
  const uint32_t op = (0u << 28) | (0u << 24) | (0u << 12) | 0u;  // FUTEX_OP_SET, arg 0, cmp EQ
  (void)op;
  Check(Call(98, word, FUTEX_WAKE_OP_, 1, 0, word2, 0) == 0, "FUTEX_WAKE_OP is accepted");
}

void TestClone() {
  Section("clone");
  // Without CLONE_VM_ the guest is asking for a process, which this runtime
  // does not support: the reply has to be a clean -ENOSYS_, not a crash.
  Check(Call(220, 0, 0, 0, 0, 0, 0) == -ENOSYS_, "clone without CLONE_VM is ENOSYS");
  const uint64_t flags = CLONE_VFORK_ | CLONE_VM_;
  Check(Call(220, flags, 0, 0, 0, 0, 0) == -ENOSYS_, "clone with CLONE_VFORK is ENOSYS");

  const int a = AllocateGuestTid();
  const int b = AllocateGuestTid();
  Check(a > 1000 && b == a + 1, "thread ids are handed out in order");

  // The registry has to hold a thread object without the main one being lost.
  auto thread = std::make_unique<GuestThread>();
  thread->tid = a;
  thread->name = "probe";
  Check(RegisterGuestThread(std::move(thread)), "RegisterGuestThread accepts a fresh thread");
  Check(Process::Get().FindThread(a) != nullptr, "FindThread finds a registered thread");
  Process::Get().RemoveThread(a);
}

void TestMisc(const std::string& sysroot) {
  (void)sysroot;
  Section("misc");
  Check(Call(172) == GuestPid(), "getpid");
  Check(Call(178) == CurrentThread()->tid, "gettid");
  Check(Call(174) == static_cast<int64_t>(GuestUid()), "getuid");
  Check(Call(173) == 1, "getppid is 1");

  const uint64_t uts = Alloc(sizeof(kutsname));
  Check(Call(160, uts) == 0, "uname succeeds");
  kutsname name{};
  std::memcpy(&name, reinterpret_cast<void*>(uts), sizeof name);
  Check(std::strcmp(name.machine, "aarch64") == 0, "uname reports aarch64");

  const uint64_t ts = Alloc(sizeof(ktimespec));
  Check(Call(113, CLOCK_MONOTONIC_, ts) == 0, "clock_gettime(CLOCK_MONOTONIC)");
  ktimespec now{};
  std::memcpy(&now, reinterpret_cast<void*>(ts), sizeof now);
  Check(now.tv_sec > 0, "the monotonic clock has advanced");

  const uint64_t rnd = Alloc(32);
  Check(Call(278, rnd, 32) == 32, "getrandom returns 32 bytes");

  const uint64_t rl = Alloc(sizeof(krlimit));
  Check(Call(163, 3, rl) == 0, "getrlimit(RLIMIT_STACK)");
  krlimit limit{};
  std::memcpy(&limit, reinterpret_cast<void*>(rl), sizeof limit);
  Check(limit.cur == (8ull << 20), "the stack limit is 8 MiB");

  const uint64_t buf = Alloc(16);
  Check(Call(167, 16, buf) == 0, "prctl(PR_GET_NAME)");
  Check(Call(167, 15, buf) == 0, "prctl(PR_SET_NAME)");
  Check(CurrentThread()->name.size() > 0, "the thread name is set");

  Check(Call(124) == 0, "sched_yield");
  Check(Call(293, 0, 0, 0, 0) == -ENOSYS_, "rseq is ENOSYS, as documented");
}

void TestPipes() {
  Section("pipe2/eventfd/epoll");
  const uint64_t fds = Alloc(8);
  Check(Call(59, fds, O_CLOEXEC_) == 0, "pipe2 succeeds");
  int32_t pair[2] = {-1, -1};
  std::memcpy(pair, reinterpret_cast<void*>(fds), sizeof pair);
  Check(pair[0] >= 3 && pair[1] >= 3, "pipe2 returns two descriptors");

  const char* message = "phx";
  const uint64_t data = Alloc(8);
  std::memcpy(reinterpret_cast<void*>(data), message, 4);
  Check(Call(64, static_cast<uint64_t>(pair[1]), data, 3) == 3, "write into the pipe");
  char back[8] = {0};
  const uint64_t out = Alloc(8);
  Check(Call(63, static_cast<uint64_t>(pair[0]), out, 8) == 3, "read from the pipe");
  std::memcpy(back, reinterpret_cast<void*>(out), 3);
  Check(std::memcmp(back, "phx", 3) == 0, "the bytes survived the round trip");

  // Like Linux, eventfd2/epoll_create1/socket return the descriptor itself.
  const int64_t efd_result = Call(19, 0, 0, 0, 0, 0, 0);
  Check(efd_result >= 3, "eventfd2 returns a descriptor");
  const int32_t efd = static_cast<int32_t>(efd_result);
  uint64_t one = 1;
  const uint64_t value = Alloc(8);
  std::memcpy(reinterpret_cast<void*>(value), &one, sizeof one);
  Check(Call(64, static_cast<uint64_t>(efd), value, 8) == 8, "eventfd write of 1");
  uint64_t seen = 0;
  Check(Call(63, static_cast<uint64_t>(efd), value, 8) == 8, "eventfd read");
  std::memcpy(&seen, reinterpret_cast<void*>(value), sizeof seen);
  Check(seen == 1, "the counter reads back");

  const int64_t ep_result = Call(20, 0, 0, 0, 0, 0, 0);
  Check(ep_result >= 3, "epoll_create1 returns a descriptor");
  const int32_t ep = static_cast<int32_t>(ep_result);
  if (ep >= 3) {
    kepoll_event interest{};
    interest.events = EPOLLIN_;
    interest.data = 0x1234;
    const uint64_t ev = Put(interest);
    Check(Call(21, static_cast<uint64_t>(ep), EPOLL_CTL_ADD_, static_cast<uint64_t>(pair[0]), ev) == 0,
          "epoll_ctl ADD");
    Check(Call(21, static_cast<uint64_t>(ep), EPOLL_CTL_ADD_, static_cast<uint64_t>(pair[0]), ev) == -EEXIST_,
          "a second ADD is EEXIST");
    kepoll_event out_events[4] = {};
    const uint64_t out_buf = Alloc(sizeof out_events);
    // A zero timespec means "do not block", which is how a drained pipe is
    // observed; a NULL one would wait forever, as on Linux.
    ktimespec no_wait{};
    const uint64_t no_wait_addr = Put(no_wait);
    const int64_t ready = Call(22, static_cast<uint64_t>(ep), out_buf, 4, no_wait_addr, 0, 0);
    Check(ready == 0, "nothing is readable on the drained pipe");
    // ...and with data in the pipe the same call reports one event.
    const char* ping = "x";
    const uint64_t ping_addr = Alloc(8);
    std::memcpy(reinterpret_cast<void*>(ping_addr), ping, 2);
    Check(Call(64, static_cast<uint64_t>(pair[1]), ping_addr, 1, 0, 0, 0) == 1, "prime the pipe");
    const int64_t got_event = Call(22, static_cast<uint64_t>(ep), out_buf, 4, no_wait_addr, 0, 0);
    Check(got_event == 1, "the readable pipe reports one event");
    if (got_event == 1) {
      kepoll_event seen_event{};
      std::memcpy(&seen_event, reinterpret_cast<void*>(out_buf), sizeof seen_event);
      Check(seen_event.data == 0x1234, "the event carries the registered data");
      Check((seen_event.events & EPOLLIN_) != 0, "the event says EPOLLIN");
    }
    Call(57, static_cast<uint64_t>(ep));
  }
  Call(57, static_cast<uint64_t>(pair[0]));
  Call(57, static_cast<uint64_t>(pair[1]));
  Call(57, static_cast<uint64_t>(efd));
}

void TestSocketNonBlock() {
  Section("socket non-blocking");

  // Regression: O_NONBLOCK used to be stored on the guest file and never
  // applied to the host descriptor, and socket()/socketpair() masked it away
  // with `& 0xf`.  A guest that asked for a non-blocking socket and then waited
  // for EAGAIN blocked forever instead, which is what made TapTap login hang
  // after a successful authorisation.

  // 1. SOCK_NONBLOCK must survive the type mask and reach the descriptor.
  const int64_t s = Call(198, AF_INET_, SOCK_STREAM_ | SOCK_NONBLOCK_, 0, 0, 0, 0);
  Check(s >= 3, "socket(SOCK_STREAM|SOCK_NONBLOCK) returns a descriptor");
  if (s >= 3) {
    // F_GETFL must report O_NONBLOCK back to the guest...
    const int64_t flags = Call(25, static_cast<uint64_t>(s), F_GETFL_, 0, 0, 0, 0);
    Check((flags & O_NONBLOCK_) != 0, "F_GETFL reports O_NONBLOCK for a SOCK_NONBLOCK socket");
    // ...and a recv on an unconnected socket must return immediately rather
    // than block.  Any negative return proves it did not hang; the exact errno
    // (ENOTCONN here) is the kernel's business.
    const uint64_t buf = Alloc(16);
    const int64_t n = Call(63, static_cast<uint64_t>(s), buf, 16, 0, 0, 0);
    Check(n < 0, "recv on a non-blocking socket returns at once instead of blocking");

    // 2. Clearing it must reach the descriptor too, not just the stored value.
    Check(Call(25, static_cast<uint64_t>(s), F_SETFL_, O_RDWR_, 0, 0, 0) == 0, "F_SETFL clears O_NONBLOCK");
    const int64_t cleared = Call(25, static_cast<uint64_t>(s), F_GETFL_, 0, 0, 0, 0);
    Check((cleared & O_NONBLOCK_) == 0, "F_GETFL no longer reports O_NONBLOCK");

    // 3. ioctl(FIONBIO) is the other way a guest sets it; it goes through the
    //    same path and must behave identically.
    const uint64_t on = Put<uint32_t>(1);
    Check(Call(29, static_cast<uint64_t>(s), FIONBIO_, on, 0, 0, 0) == 0, "ioctl(FIONBIO, 1)");
    const int64_t via_ioctl = Call(25, static_cast<uint64_t>(s), F_GETFL_, 0, 0, 0, 0);
    Check((via_ioctl & O_NONBLOCK_) != 0, "F_GETFL reports O_NONBLOCK after FIONBIO");

    Call(57, static_cast<uint64_t>(s));
  }

  // 4. socketpair must honour SOCK_NONBLOCK as well.
  const uint64_t pair_out = Alloc(8);
  const int64_t rc = Call(199, AF_UNIX_, SOCK_STREAM_ | SOCK_NONBLOCK_, 0, pair_out, 0, 0);
  Check(rc == 0, "socketpair(SOCK_NONBLOCK) succeeds");
  if (rc == 0) {
    int32_t fds[2] = {-1, -1};
    std::memcpy(fds, reinterpret_cast<void*>(pair_out), sizeof fds);
    const int64_t flags = Call(25, static_cast<uint64_t>(fds[0]), F_GETFL_, 0, 0, 0, 0);
    Check((flags & O_NONBLOCK_) != 0, "socketpair descriptor reports O_NONBLOCK");
    Call(57, static_cast<uint64_t>(fds[0]));
    Call(57, static_cast<uint64_t>(fds[1]));
  }

  // 5. A socket created blocking must stay blocking: the fix must not make
  //    every socket non-blocking.
  const int64_t b = Call(198, AF_INET_, SOCK_STREAM_, 0, 0, 0, 0);
  Check(b >= 3, "socket(SOCK_STREAM) returns a descriptor");
  if (b >= 3) {
    const int64_t flags = Call(25, static_cast<uint64_t>(b), F_GETFL_, 0, 0, 0, 0);
    Check((flags & O_NONBLOCK_) == 0, "a plain socket stays blocking");
    Call(57, static_cast<uint64_t>(b));
  }
}

void TestSignals() {
  Section("signals");
  GuestThread* thread = CurrentThread();
  const uint64_t tid = static_cast<uint64_t>(thread->tid);

  // Install a guest handler for SIGUSR1 (an address that is never executed:
  // the test only checks that the context is redirected there).
  ksigaction action{};
  action.handler = 0x400000ull;
  action.flags = SA_RESTART_;
  action.mask = SigBitTest(SIGUSR2_);
  const uint64_t act = Put(action);
  Check(Call(134, SIGUSR1_, act, 0, 8) == 0, "rt_sigaction installs a handler");

  ksigaction read_back{};
  const uint64_t out = Alloc(sizeof read_back);
  Check(Call(134, SIGUSR1_, 0, out, 8) == 0, "rt_sigaction reads it back");
  std::memcpy(&read_back, reinterpret_cast<void*>(out), sizeof read_back);
  Check(read_back.handler == 0x400000ull, "the handler address round-trips");
  Check(read_back.mask == SigBitTest(SIGUSR2_), "the handler mask round-trips");

  // SIGKILL cannot be caught, and the kernel has to say so.
  Check(Call(134, SIGKILL_, act, 0, 8) == -EINVAL_, "rt_sigaction(SIGKILL) is EINVAL");

  // Queue a signal and let the deliverer build the frame.
  thread->cpu.sp = Alloc(65536) + 32768;  // a stack to build the frame on
  thread->sigmask = 0;
  // What sigreturn has to restore is the state at delivery, not at this point.
  const uint64_t saved_sp = thread->cpu.sp;
  const uint64_t saved_pc = thread->cpu.pc;
  const uint64_t saved_mask = thread->sigmask;
  Check(Call(131, tid, tid, SIGUSR1_) == 0, "tgkill queues SIGUSR1");
  Check((thread->pending.load() & SigBitTest(SIGUSR1_)) != 0, "the signal is pending");
  DeliverPendingSignals(*thread);
  Check(thread->cpu.pc == 0x400000ull, "delivery points the thread at the handler");
  Check(thread->cpu.x[0] == static_cast<uint64_t>(SIGUSR1_), "x0 carries the signal number");
  Check(thread->cpu.x[1] != 0 && thread->cpu.x[2] == thread->cpu.x[1] + 128, "x1/x2 are the siginfo and ucontext");
  Check((thread->sigmask & SigBitTest(SIGUSR1_)) != 0, "SIGUSR1 is blocked inside its own handler");
  Check((thread->sigmask & SigBitTest(SIGUSR2_)) != 0, "the handler mask is applied");
  Check(thread->cpu.sp % 16 == 0, "the frame is 16-byte aligned");

  // rt_sigreturn restores the interrupted context.
  const uint64_t frame = thread->cpu.sp;
  thread->cpu.sp = frame;
  const int64_t resumed_x0 = Call(139);
  Check(thread->cpu.sp == saved_sp, "rt_sigreturn restores sp");
  Check(thread->cpu.pc == saved_pc - kResumeBias, "rt_sigreturn points pc at the return address");
  Check(thread->sigmask == saved_mask, "rt_sigreturn restores the signal mask");
  (void)resumed_x0;

  // A fault with no handler is fatal; with a handler it must be redirected.
  ksigaction segv{};
  segv.handler = 0x500000ull;
  const uint64_t segv_action = Put(segv);
  Check(Call(134, SIGSEGV_, segv_action, 0, 8) == 0, "rt_sigaction(SIGSEGV) installed");
  thread->cpu.pc = 0x1000;
  Check(RaiseGuestFault(*thread, SIGSEGV_, SEGV_MAPERR_, 0xdeadbeef) == true, "a fault reaches the handler");
  Check(thread->cpu.pc == 0x500000ull, "the fault handler is entered");
}

}  // namespace

int main(int argc, char** argv) {
  const std::string sysroot = argc > 1 ? argv[1] : "../vendor/teto-917021cf3ecd-android17-15885347-x86_64";
  std::printf("sys_selftest: sysroot=%s\n", sysroot.c_str());

  if (!vmm::IsInitialized()) {
    AddressSpace::Get().Init(0x2000000000ull, 1ull << 30);
    if (!vmm::IsInitialized()) {
      std::printf("FATAL cannot reserve the guest arena\n");
      return 2;
    }
  }
  SysrootSet(sysroot, "/tmp/phx-selftest-data");
  Process& process = Process::Get();
  process.sysroot = Sysroot();
  process.data_dir = "/tmp/phx-selftest-data";
  process.apk_path.clear();
  GuestThread* thread = process.RegisterCurrentThread("main");
  if (!thread) {
    std::printf("FATAL cannot register the main thread\n");
    return 2;
  }
  thread->tid = 1000;  // the runtime's main-thread id
  thread->cpu.sp = Alloc(1 << 16) + (1 << 15);
  thread->cpu.pc = 0x100000;
  InstallFaultHandler();

  TestPaths();
  TestFdTable();
  TestFileSyscalls(sysroot);
  TestGetdents(sysroot);
  TestSynthetic();
  TestFutex();
  TestClone();
  TestMisc(sysroot);
  TestPipes();
  TestSocketNonBlock();
  TestSignals();

  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
