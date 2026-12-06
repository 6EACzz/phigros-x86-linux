// The guest's system call surface: the arm64 Linux call table.
//
// Every arm64 Linux program reaches the host kernel through `svc #0` with the
// call number in x8 and the arguments in x0..x5; the result comes back in x0
// and an error is a negative errno.  The guest runs under an interpreter, so
// this file *is* the kernel for it: the SVC stop in cpu.cpp lands here with the
// decoded arguments.
//
// The work is split by subsystem, and this file is the dispatcher plus the two
// groups that have no better home:
//
//   memory   mmap/munmap/mprotect/mremap/madvise/brk/mlock/msync/mincore
//   misc     clocks, ids, limits, uname, prctl, getrandom, sysinfo, ...
//
// Dispatch order matters where numbers collide across architectures; the order
// below is the one axrb/direct/src/kernel.cpp settled on, which keeps the
// per-group switches small enough to read.

#include "sys_internal.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "phx/cpu.h"
#include "phx/engine.h"
#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "guest_describe.h"

namespace phx {
namespace {

using namespace phx::abi;

// The kernel release the guest sees.  bionic parses this for feature probing,
// so it has to look like a real Android kernel, not like the host's.
constexpr const char* kKernelRelease = "5.10.226-android12-9-phx";
constexpr const char* kKernelVersion = "#1 SMP PREEMPT phx";

int64_t ErrnoToGuest(int code) {
  switch (code) {
    case EACCES: return -EACCES_;
    case EAGAIN: return -EAGAIN_;
    case EBADF: return -EBADF_;
    case EBUSY: return -EBUSY_;
    case EEXIST: return -EEXIST_;
    case EFAULT: return -EFAULT_;
    case EINTR: return -EINTR_;
    case EINVAL: return -EINVAL_;
    case EIO: return -EIO_;
    case EMFILE: return -EMFILE_;
    case ENODEV: return -ENODEV_;
    case ENOENT: return -ENOENT_;
    case ENOMEM: return -ENOMEM_;
    case ENOSYS: return -ENOSYS_;
    case ENOTDIR: return -ENOTDIR_;
    case ENOTTY: return -ENOTTY_;
    case ENXIO: return -ENXIO_;
    case EOPNOTSUPP: return -EOPNOTSUPP_;
    case EPERM: return -EPERM_;
    case ERANGE: return -ERANGE_;
    default: return -EINVAL_;
  }
}

int64_t LastErrno() { return ErrnoToGuest(errno); }

// Fills a kutsname from the compile-time identity above.
void FillUtsname(kutsname& out) {
  std::memset(&out, 0, sizeof out);
  std::snprintf(out.sysname, sizeof out.sysname, "Linux");
  std::snprintf(out.nodename, sizeof out.nodename, "localhost");
  std::snprintf(out.release, sizeof out.release, "%s", kKernelRelease);
  std::snprintf(out.version, sizeof out.version, "%s", kKernelVersion);
  std::snprintf(out.machine, sizeof out.machine, "aarch64");
  std::snprintf(out.domainname, sizeof out.domainname, "(none)");
}

// The host's cgroup-free memory picture, presented in 1 KiB units like the
// arm64 kernel does (mem_unit scales it down when the numbers are huge).
void FillSysinfo(ksysinfo& out) {
  struct sysinfo host {};
  std::memset(&out, 0, sizeof out);
  if (::sysinfo(&host) != 0) {
    out.totalram = 4ull << 20;
    out.freeram = 2ull << 20;
    out.mem_unit = 1024;
    out.procs = 1;
    out.uptime = static_cast<int64_t>(MonotonicNs() / 1000000000ll);
    return;
  }
  out.uptime = static_cast<int64_t>(host.uptime);
  out.loads[0] = host.loads[0];
  out.loads[1] = host.loads[1];
  out.loads[2] = host.loads[2];
  out.totalram = host.totalram;
  out.freeram = host.freeram;
  out.sharedram = host.sharedram;
  out.bufferram = host.bufferram;
  out.totalswap = host.totalswap;
  out.freeswap = host.freeswap;
  // Present a phone-sized RAM budget.  Unity and il2cpp size their preload
  // buffers, the GC heap and the scudo quirk list from totalram; on a 16 GiB
  // desktop that made Addressables try to cache gigabytes of bundles and took
  // the whole host down.  The real device this game shipped on had 4-8 GiB.
  if (const char* cap = ::getenv("PHX_FAKE_RAM_MB")) {
    const unsigned long long bytes = std::strtoull(cap, nullptr, 10) * 1024ull * 1024ull;
    const unsigned long long units = bytes / std::max<unsigned long long>(out.mem_unit ? out.mem_unit : 1024, 1);
    if (units && out.totalram > units) {
      out.totalram = units;
      if (out.freeram > units) out.freeram = units / 2;
      if (out.totalswap > units) out.totalswap = units;
      if (out.freeswap > units) out.freeswap = units;
    }
  }
  out.procs = host.procs;
  out.totalhigh = host.totalhigh;
  out.freehigh = host.freehigh;
  out.mem_unit = host.mem_unit;
}

// Writes an arm64 rlimit pair.
bool WriteRlimit(uint64_t addr, uint64_t cur, uint64_t max) {
  krlimit limit{};
  limit.cur = cur;
  limit.max = max;
  return GuestWriteObj(addr, limit);
}

// The resource limits the guest is allowed to see.  Android's own process
// limits are wider than a desktop shell's, and bionic probes a few of them.
int64_t ReadResource(int resource, uint64_t out_addr) {
  switch (resource) {
    case 3:   // RLIMIT_STACK
    case 0: {  // RLIMIT_CPU (seconds)
      const uint64_t value = resource == 3 ? (8ull << 20) : 0xffffffffull;
      return WriteRlimit(out_addr, value, value) ? 0 : -EFAULT_;
    }
    case 7:   // RLIMIT_NOFILE
    case 1073741824:  // RLIMIT_NOFILE as Android renumbers it? kept for safety
      return WriteRlimit(out_addr, 32768, 32768) ? 0 : -EFAULT_;
    case 6:   // RLIMIT_NPROC
      return WriteRlimit(out_addr, 16384, 16384) ? 0 : -EFAULT_;
    case 8:   // RLIMIT_MEMLOCK
      return WriteRlimit(out_addr, 64ull << 10, 64ull << 10) ? 0 : -EFAULT_;
    case 4:   // RLIMIT_CORE
      return WriteRlimit(out_addr, 0, 0) ? 0 : -EFAULT_;
    case 1:   // RLIMIT_FSIZE
    case 2:   // RLIMIT_DATA
    case 5:   // RLIMIT_RSS
    case 9:   // RLIMIT_AS
    case 10:  // RLIMIT_LOCKS
    case 11:  // RLIMIT_SIGPENDING
    case 12:  // RLIMIT_MSGQUEUE
    case 13:  // RLIMIT_NICE
    case 14:  // RLIMIT_RTPRIO
    case 15:  // RLIMIT_RTTIME
      return WriteRlimit(out_addr, 0xffffffffull, 0xffffffffull) ? 0 : -EFAULT_;
    default:
      return WriteRlimit(out_addr, 0xffffffffull, 0xffffffffull) ? 0 : -EFAULT_;
  }
}

// A file-backed mmap needs the guest descriptor turned into an OpenFile, and
// the mapping itself is the address space's business.
int64_t SysMmap(GuestThread& thread, const uint64_t* a) {
  (void)thread;
  uint64_t addr = a[0];
  const uint64_t length = a[1];
  const uint32_t prot = static_cast<uint32_t>(a[2]);
  const uint32_t flags = static_cast<uint32_t>(a[3]);
  const int fd = static_cast<int>(a[4]);
  const uint64_t offset = a[5];
  if (flags & MAP_ANONYMOUS_) {
    return AddressSpace::Get().Mmap(addr, length, prot, flags | MAP_ANONYMOUS_, nullptr, 0);
  }
  if (fd < 0) return -EBADF_;
  auto file = LookupFd(fd);
  if (!file) return -EBADF_;
  const uint32_t status = FileStatusFlags(file);
  if ((flags & MAP_SHARED_) && (prot & PROT_WRITE_) && (status & O_ACCMODE_) == O_RDONLY_)
    return -EACCES_;
  return AddressSpace::Get().Mmap(addr, length, prot, flags, file, offset);
}

int64_t SysMremap(const uint64_t* a) {
  const uint64_t old_addr = a[0];
  const uint64_t old_size = a[1];
  const uint64_t new_size = a[2];
  const uint32_t flags = static_cast<uint32_t>(a[3]);
  const uint64_t new_addr = a[4];
  if (!(flags & (MREMAP_MAYMOVE_ | MREMAP_FIXED_))) {
    // In-place only: the size has to stay within the existing mapping.
    if (new_size > old_size) return -ENOMEM_;
  }
  if ((flags & MREMAP_FIXED_) && !(flags & MREMAP_MAYMOVE_)) return -EINVAL_;
  return AddressSpace::Get().Mremap(old_addr, old_size, new_size, flags, new_addr);
}

// mmap/munmap/mprotect change what the guest may execute, so the engine's
// translated blocks have to be dropped for the affected range.
void DropTranslatedCode(uint64_t addr, uint64_t length) {
  if (Engine* engine = CurrentEngine()) engine->Invalidate(addr, length);
}

}  // namespace

void InvalidateGuestCode(uint64_t addr, uint64_t length) { DropTranslatedCode(addr, length); }

// ---------------------------------------------------------------------------
// Memory syscalls

int64_t SysMemory(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  auto& space = AddressSpace::Get();
  switch (nr) {
    case 222: {  // mmap
      const uint64_t length = a[1];
      const uint32_t prot = static_cast<uint32_t>(a[2]);
      const uint32_t flags = static_cast<uint32_t>(a[3]);
      const int64_t result = SysMmap(thread, a);
      if (result < 0) return result;
      if ((prot & PROT_EXEC_) && length >= 0x100000 && std::getenv("PHX_MAPS")) {
        auto f = Process::Get().fds().Get(static_cast<int>(a[4]));
        std::fprintf(stderr, "[phx] execmap %s base=0x%llx len=0x%llx\n",
                     f ? f->Path().c_str() : "(anon)",
                     (unsigned long long)result, (unsigned long long)length);
      }
      if (std::getenv("PHX_WHOALLOC") && length >= (64ull << 20)) {
        // Attribute big guest mappings to the guest code that asked for them: the
        // guest pc is meaningless to dladdr, but the saved link register plus the
        // nearest enclosing module is enough to tell Unity's allocator paths apart.
        uint64_t module_base = 0;
        std::string module = DescribeGuestModule(thread.cpu.pc, &module_base);
        uint64_t lr_base = 0;
        std::string lr_module = DescribeGuestModule(thread.cpu.x[30], &lr_base);
        std::fprintf(stderr, "[whoalloc] tid=%d %s len=%lluMB prot=%u flags=0x%x pc=%s+0x%llx lr=%s+0x%llx\n",
                     thread.tid, thread.name.c_str(), (unsigned long long)(length >> 20), prot, flags,
                     module.c_str(), (unsigned long long)(thread.cpu.pc - module_base), lr_module.c_str(),
                     (unsigned long long)(thread.cpu.x[30] - lr_base));
        // Walk the guest frame chain: the link register alone lands in the
        // allocator, which does not say who asked for half a gigabyte.
        uint64_t fp = thread.cpu.x[29];
        for (int depth = 0; depth < 10 && fp != 0 && fp + 16 < AddressSpace::Get().ArenaBase() + AddressSpace::Get().ArenaSize();
             ++depth) {
          uint64_t next = 0, lr = 0;
          if (!GuestReadObj(fp, next) || !GuestReadObj(fp + 8, lr)) break;
          if (lr == 0) break;
          uint64_t b = 0;
          std::string m = DescribeGuestModule(lr, &b);
          std::fprintf(stderr, "[whoalloc]   #%d %s+0x%llx\n", depth + 1, m.c_str(), (unsigned long long)(lr - b));
          fp = next;
        }
      }
      if (prot & PROT_EXEC_) DropTranslatedCode(static_cast<uint64_t>(result), length);
      if (flags & MAP_STACK_) space.NameRange(static_cast<uint64_t>(result), length, "[anon:stack]");
      return result;
    }
    case 215:  // munmap
      return space.Munmap(a[0], a[1]);
    case 226: {  // mprotect
      if (std::getenv("PHX_MAPS") && (a[2] & 4) && a[1] >= 0x10000)
        std::fprintf(stderr, "[phx] protmap %llx..%llx prot=%llu\n",
                     (unsigned long long)a[0], (unsigned long long)(a[0] + a[1]), (unsigned long long)a[2]);
      return space.Mprotect(a[0], a[1], static_cast<uint32_t>(a[2]));
    }
    case 216:  // mremap
      return SysMremap(a);
    case 233:  // madvise
      return space.Madvise(a[0], a[1], static_cast<int>(a[2]));
    case 214:  // brk
      return vmm::Brk(a[0]);
    case 227:  // msync
      return 0;
    case 228:  // mlock
      return space.Mlock(a[0], a[1], true);
    case 229:  // munlock
      return space.Mlock(a[0], a[1], false);
    case 230:  // mlockall
    case 231:  // munlockall
      return 0;
    case 232: {  // mincore: every guest mapping is resident once mapped
      const uint64_t length = a[1];
      if (length == 0) return -EINVAL_;
      std::string pages(static_cast<size_t>((length + vmm::kPageMask) / vmm::kPageSize), '\x01');
      if (!GuestWrite(a[2], pages.data(), pages.size())) return -EFAULT_;
      return 0;
    }
    case 283:  // membarrier
      return 0;
    case 288:  // pkey_mprotect
      return space.Mprotect(a[0], a[1], static_cast<uint32_t>(a[2]));
    case 285:  // copy_file_range (5 args; handled here to keep one table)
      return -EXDEV_;
    default:
      handled = false;
      return -ENOSYS_;
  }
}

// ---------------------------------------------------------------------------
// Clocks, identity, limits and the long tail

int64_t SysMisc(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 160: {  // uname
      kutsname name{};
      FillUtsname(name);
      return GuestWriteObj(a[0], name) ? 0 : -EFAULT_;
    }
    case 179: {  // sysinfo
      ksysinfo info{};
      FillSysinfo(info);
      return GuestWriteObj(a[0], info) ? 0 : -EFAULT_;
    }
    case 270:   // process_vm_readv(pid, local, liovcnt, remote, riovcnt, flags)
    case 271: { // process_vm_writev
      struct GuestIovec { uint64_t base; uint64_t len; };
      const uint64_t local = a[1], remote = a[3];
      const uint64_t local_cnt = a[2], remote_cnt = a[4];
      if (local_cnt > 1024 || remote_cnt > 1024) return -EINVAL_;
      std::vector<GuestIovec> liov(local_cnt), riov(remote_cnt);
      for (uint64_t i = 0; i < local_cnt; ++i)
        if (!GuestReadObj(local + i * 16, liov[i])) return -EFAULT_;
      for (uint64_t i = 0; i < remote_cnt; ++i)
        if (!GuestReadObj(remote + i * 16, riov[i])) return -EFAULT_;
      uint64_t total = 0;
      for (auto& v : liov) total += v.len;
      for (auto& v : riov) total += v.len;
      if (total > (1ull << 30)) return -EINVAL_;
      // Self-only: guest addresses are host addresses, so this is a memcpy.
      std::vector<uint8_t> buf;
      buf.reserve(static_cast<size_t>(total));
      if (nr == 270) {
        for (auto& v : riov) {
          if (v.len == 0) continue;
          if (!AddressSpace::Get().AnyMapped(v.base, v.len)) return -EFAULT_;
          const auto* p = reinterpret_cast<const uint8_t*>(v.base);
          buf.insert(buf.end(), p, p + v.len);
        }
      } else {
        buf.resize(static_cast<size_t>(total));
        for (auto& v : liov) {
          if (v.len == 0) continue;
          if (!AddressSpace::Get().AnyMapped(v.base, v.len)) return -EFAULT_;
          const auto* p = reinterpret_cast<const uint8_t*>(v.base);
          buf.insert(buf.end(), p, p + v.len);
        }
      }
      size_t copied = 0;
      for (auto& v : (nr == 270 ? liov : riov)) {
        const size_t n = static_cast<size_t>(v.len);
        if (n == 0) continue;
        if (copied + n > buf.size()) break;
        if (!AddressSpace::Get().AnyMapped(v.base, n)) return -EFAULT_;
        std::memcpy(reinterpret_cast<void*>(v.base), buf.data() + copied, n);
        copied += n;
      }
      return static_cast<int64_t>(copied);
    }
    case 113: {  // clock_gettime
      const int clock = static_cast<int>(a[0]);
      clockid_t host_clock = CLOCK_MONOTONIC;
      switch (clock) {
        case CLOCK_REALTIME_: host_clock = CLOCK_REALTIME; break;
        case CLOCK_MONOTONIC_: host_clock = CLOCK_MONOTONIC; break;
        case CLOCK_PROCESS_CPUTIME_ID_: host_clock = CLOCK_PROCESS_CPUTIME_ID; break;
        case CLOCK_THREAD_CPUTIME_ID_: host_clock = CLOCK_THREAD_CPUTIME_ID; break;
        case CLOCK_MONOTONIC_RAW_: host_clock = CLOCK_MONOTONIC_RAW; break;
        case CLOCK_REALTIME_COARSE_: host_clock = CLOCK_REALTIME_COARSE; break;
        case CLOCK_MONOTONIC_COARSE_: host_clock = CLOCK_MONOTONIC_COARSE; break;
        case CLOCK_BOOTTIME_: host_clock = CLOCK_BOOTTIME; break;
        default: return -EINVAL_;
      }
      struct timespec now {};
      if (::clock_gettime(host_clock, &now) != 0) return LastErrno();
      ktimespec out{};
      out.tv_sec = now.tv_sec;
      out.tv_nsec = now.tv_nsec;
      return GuestWriteObj(a[1], out) ? 0 : -EFAULT_;
    }
    case 114: {  // clock_getres
      const int clock = static_cast<int>(a[0]);
      clockid_t host_clock = clock == CLOCK_REALTIME_ ? CLOCK_REALTIME : CLOCK_MONOTONIC;
      struct timespec res {};
      if (::clock_getres(host_clock, &res) != 0) return LastErrno();
      ktimespec out{};
      out.tv_sec = res.tv_sec;
      out.tv_nsec = res.tv_nsec;
      return GuestWriteObj(a[1], out) ? 0 : -EFAULT_;
    }
    case 169: {  // gettimeofday
      struct timeval tv {};
      if (::gettimeofday(&tv, nullptr) != 0) return LastErrno();
      ktimeval out{};
      out.tv_sec = tv.tv_sec;
      out.tv_usec = tv.tv_usec;
      if (!GuestWriteObj(a[0], out)) return -EFAULT_;
      if (a[1]) {
        // The guest's idea of the timezone is always UTC.
        int32_t zone[2] = {0, 0};
        if (!GuestWrite(a[1], zone, sizeof zone)) return -EFAULT_;
      }
      return 0;
    }
    case 153: {  // times
      if (a[0]) {
        ktimeval ticks{};
        ticks.tv_sec = MonotonicNs() / 10000000ll;  // 100 Hz, like arm64
        if (!GuestWriteObj(a[0], ticks)) return -EFAULT_;
      }
      return static_cast<int64_t>(MonotonicNs() / 10000000ll);
    }
    case 278: {  // getrandom
      uint64_t count = std::min<uint64_t>(a[1], 1ull << 25);
      std::vector<uint8_t> buffer(static_cast<size_t>(count));
      if (!buffer.empty()) {
        size_t got = 0;
        while (got < buffer.size()) {
          const ssize_t n = ::getrandom(buffer.data() + got, buffer.size() - got, 0);
          if (n <= 0) {
            if (errno == EINTR) continue;
            return LastErrno();
          }
          got += static_cast<size_t>(n);
        }
      }
      if (!GuestWrite(a[0], buffer.data(), buffer.size())) return -EFAULT_;
      return static_cast<int64_t>(buffer.size());
    }
    case 167: {  // prctl
      const int option = static_cast<int>(a[0]);
      switch (option) {
        case 15: {  // PR_SET_NAME
          std::string name;
          if (!GuestReadString(a[1], name, 16)) return -EFAULT_;
          thread.name = name;
          return 0;
        }
        case 16: {  // PR_GET_NAME
          char name[16] = {0};
          std::snprintf(name, sizeof name, "%s", thread.name.c_str());
          return GuestWrite(a[1], name, sizeof name) ? 0 : -EFAULT_;
        }
        case 1:  // PR_SET_PDEATHSIG
        case 2:  // PR_GET_PDEATHSIG
          if (option == 2 && a[1]) {
            int32_t zero = 0;
            if (!GuestWriteObj(a[1], zero)) return -EFAULT_;
          }
          return 0;
        case 3:  // PR_GET_DUMPABLE
          return 1;
        case 4:  // PR_SET_DUMPABLE
          return 0;
        case 38:  // PR_SET_NO_NEW_PRIVS
          return 0;
        case 39:  // PR_GET_NO_NEW_PRIVS
          return 0;
        case 29:  // PR_SET_TIMERSLACK
          return 0;
        case 0x53564d41: {  // PR_SET_VMA (the guest naming its own mappings)
          if (static_cast<uint64_t>(a[1]) != 0x53564d41ull + 1) return -EINVAL_;
          std::string name;
          if (!GuestReadString(a[4], name, 256)) return -EFAULT_;
          AddressSpace::Get().NameRange(a[2], a[3], name);
          return 0;
        }
        case 55:  // PR_SET_TAGGED_ADDR_CTRL
          return -EINVAL_;
        case 56:  // PR_GET_TAGGED_ADDR_CTRL
          return 0;
        case 54:  // PR_PAC_RESET_KEYS
          return 0;
        case 35:  // PR_SET_MM
          return -EPERM_;
        case 22:  // PR_SET_SECCOMP
          return -EINVAL_;
        case 23:  // PR_CAPBSET_READ
          return 0;
        default:
          return 0;
      }
    }
    case 163: {  // getrlimit
      if (a[0] > 15) return -EINVAL_;
      return ReadResource(static_cast<int>(a[0]), a[1]);
    }
    case 164:  // setrlimit
      return 0;
    case 261: {  // prlimit64
      const int32_t pid = static_cast<int32_t>(a[0]);
      if (pid != 0 && pid != GuestPid()) return -ESRCH_;
      const int resource = static_cast<int>(a[1]);
      if (a[3]) {
        krlimit old{};
        old.cur = 0xffffffffull;
        old.max = 0xffffffffull;
        if (!GuestWriteObj(a[3], old)) return -EFAULT_;
      }
      (void)resource;
      return 0;
    }
    case 165: {  // getrusage
      struct rusage usage {};
      const int who = static_cast<int>(a[0]);
      if (::getrusage(who == 0 ? RUSAGE_SELF : RUSAGE_CHILDREN, &usage) != 0) return LastErrno();
      krusage out{};
      std::memset(&out, 0, sizeof out);
      out.ru_utime.tv_sec = usage.ru_utime.tv_sec;
      out.ru_utime.tv_usec = usage.ru_utime.tv_usec;
      out.ru_stime.tv_sec = usage.ru_stime.tv_sec;
      out.ru_stime.tv_usec = usage.ru_stime.tv_usec;
      out.ru_maxrss = usage.ru_maxrss;
      out.ru_minflt = usage.ru_minflt;
      out.ru_majflt = usage.ru_majflt;
      out.ru_nvcsw = usage.ru_nvcsw;
      out.ru_nivcsw = usage.ru_nivcsw;
      return GuestWriteObj(a[1], out) ? 0 : -EFAULT_;
    }
    case 166: {  // umask
      const mode_t old = ::umask(static_cast<mode_t>(a[0]));
      return static_cast<int64_t>(old);
    }
    case 174:  // getuid
    case 175:  // geteuid
      return GuestUid();
    case 176:  // getgid
    case 177:  // getegid
      return GuestGid();
    case 148: {  // getresuid
      const uint32_t id = GuestUid();
      if (!GuestWriteObj(a[0], id) || !GuestWriteObj(a[1], id) || !GuestWriteObj(a[2], id)) return -EFAULT_;
      return 0;
    }
    case 150: {  // getresgid
      const uint32_t id = GuestGid();
      if (!GuestWriteObj(a[0], id) || !GuestWriteObj(a[1], id) || !GuestWriteObj(a[2], id)) return -EFAULT_;
      return 0;
    }
    case 158: {  // getgroups
      const int32_t size = static_cast<int32_t>(a[0]);
      if (size == 0) return 1;
      if (size < 1) return -EINVAL_;
      const uint32_t gid = GuestGid();
      return GuestWriteObj(a[1], gid) ? 1 : -EFAULT_;
    }
    case 154:  // setpgid
    case 155:  // getpgid
      return GuestPid();
    case 156:  // getsid
      return GuestPid();
    case 157:  // setsid
      return GuestPid();
    case 92:   // personality
      return 0;
    case 90:   // capget
    case 91:   // capset
      return 0;
    case 116:  // syslog
      return -EPERM_;
    case 117:  // ptrace
      return -EPERM_;
    case 161:  // chroot
      return -EPERM_;
    case 162:  // sync
      ::sync();
      return 0;
    case 260:  // wait4
    case 95:   // waitid
      return -ECHILD_;
    case 293:  // rseq
      return -ENOSYS_;
    case 294:  // kexec_file_load
      return -ENOSYS_;
    case 118:  // (sched_setparam is in SysThreads; kept out of this switch)
      handled = false;
      return -ENOSYS_;
    default:
      handled = false;
      return -ENOSYS_;
  }
}

// ---------------------------------------------------------------------------
// Dispatch

const char* SyscallName(uint64_t nr) {
  switch (nr) {
    case 0: return "io_setup";
    case 17: return "getcwd";
    case 19: return "eventfd2";
    case 20: return "epoll_create1";
    case 21: return "epoll_ctl";
    case 22: return "epoll_pwait";
    case 23: return "dup";
    case 24: return "dup3";
    case 25: return "fcntl";
    case 26: return "inotify_init1";
    case 29: return "ioctl";
    case 32: return "flock";
    case 34: return "mkdirat";
    case 35: return "unlinkat";
    case 36: return "symlinkat";
    case 37: return "linkat";
    case 38: return "renameat";
    case 43: return "statfs";
    case 44: return "fstatfs";
    case 45: return "truncate";
    case 46: return "ftruncate";
    case 48: return "faccessat";
    case 49: return "chdir";
    case 50: return "fchdir";
    case 52: return "fchmod";
    case 53: return "fchmodat";
    case 54: return "fchownat";
    case 56: return "openat";
    case 57: return "close";
    case 59: return "pipe2";
    case 61: return "getdents64";
    case 62: return "lseek";
    case 63: return "read";
    case 64: return "write";
    case 65: return "readv";
    case 66: return "writev";
    case 67: return "pread64";
    case 68: return "pwrite64";
    case 72: return "pselect6";
    case 73: return "ppoll";
    case 78: return "readlinkat";
    case 79: return "newfstatat";
    case 80: return "fstat";
    case 81: return "sync";
    case 82: return "fsync";
    case 83: return "fdatasync";
    case 85: return "timerfd_create";
    case 86: return "timerfd_settime";
    case 87: return "timerfd_gettime";
    case 88: return "utimensat";
    case 93: return "exit";
    case 94: return "exit_group";
    case 96: return "set_tid_address";
    case 98: return "futex";
    case 99: return "set_robust_list";
    case 100: return "get_robust_list";
    case 101: return "nanosleep";
    case 102: return "getitimer";
    case 103: return "setitimer";
    case 113: return "clock_gettime";
    case 114: return "clock_getres";
    case 115: return "clock_nanosleep";
    case 118: return "sched_setparam";
    case 119: return "sched_setscheduler";
    case 120: return "sched_getscheduler";
    case 121: return "sched_getparam";
    case 122: return "sched_setaffinity";
    case 123: return "sched_getaffinity";
    case 124: return "sched_yield";
    case 125: return "sched_get_priority_max";
    case 126: return "sched_get_priority_min";
    case 129: return "kill";
    case 130: return "tkill";
    case 131: return "tgkill";
    case 132: return "sigaltstack";
    case 133: return "rt_sigsuspend";
    case 134: return "rt_sigaction";
    case 135: return "rt_sigprocmask";
    case 136: return "rt_sigpending";
    case 137: return "rt_sigtimedwait";
    case 138: return "rt_sigqueueinfo";
    case 139: return "rt_sigreturn";
    case 140: return "setpriority";
    case 141: return "getpriority";
    case 148: return "getresuid";
    case 150: return "getresgid";
    case 153: return "times";
    case 158: return "getgroups";
    case 160: return "uname";
    case 163: return "getrlimit";
    case 164: return "setrlimit";
    case 165: return "getrusage";
    case 166: return "umask";
    case 167: return "prctl";
    case 168: return "getcpu";
    case 169: return "gettimeofday";
    case 172: return "getpid";
    case 173: return "getppid";
    case 174: return "getuid";
    case 175: return "geteuid";
    case 176: return "getgid";
    case 177: return "getegid";
    case 178: return "gettid";
    case 179: return "sysinfo";
    case 198: return "socket";
    case 199: return "socketpair";
    case 200: return "bind";
    case 201: return "listen";
    case 202: return "accept";
    case 203: return "connect";
    case 204: return "getsockname";
    case 205: return "getpeername";
    case 206: return "sendto";
    case 207: return "recvfrom";
    case 208: return "setsockopt";
    case 209: return "getsockopt";
    case 210: return "shutdown";
    case 211: return "sendmsg";
    case 212: return "recvmsg";
    case 214: return "brk";
    case 215: return "munmap";
    case 216: return "mremap";
    case 220: return "clone";
    case 221: return "execve";
    case 222: return "mmap";
    case 226: return "mprotect";
    case 227: return "msync";
    case 228: return "mlock";
    case 229: return "munlock";
    case 230: return "mlockall";
    case 231: return "munlockall";
    case 232: return "mincore";
    case 233: return "madvise";
    case 261: return "prlimit64";
    case 270: return "process_vm_readv";
    case 271: return "process_vm_writev";
    case 278: return "getrandom";
    case 279: return "memfd_create";
    case 281: return "execveat";
    case 283: return "membarrier";
    case 288: return "pkey_mprotect";
    case 291: return "statx";
    case 293: return "rseq";
    case 435: return "clone3";
    case 436: return "close_range";
    case 437: return "openat2";
    case 439: return "faccessat2";
    case 441: return "epoll_pwait2";
    default: return "unknown";
  }
}

int64_t HandleSyscall(GuestThread& thread, uint64_t nr, const uint64_t args[6]) {
  bool handled = false;
  int64_t result = 0;

  if (nr == 221) {  // execve(path, argv, envp)
    std::string path;
    if (int64_t rc = ResolveAtPath(thread, abi::AT_FDCWD_, args[0], path); rc < 0) return rc;
    std::vector<std::string> argv, envp;
    for (uint64_t list = args[1]; list; ) {
      uint64_t ptr = 0;
      if (!GuestReadObj(list, ptr) || !ptr) break;
      std::string item;
      if (!GuestReadString(ptr, item)) return -EFAULT_;
      argv.push_back(std::move(item));
      list += 8;
    }
    for (uint64_t list = args[2]; list; ) {
      uint64_t ptr = 0;
      if (!GuestReadObj(list, ptr) || !ptr) break;
      std::string item;
      if (!GuestReadString(ptr, item)) return -EFAULT_;
      envp.push_back(std::move(item));
      list += 8;
    }
    // execve discards every close-on-exec descriptor.
    for (int fd : Process::Get().fds().OpenFds()) {
      if (Process::Get().fds().GetFlags(fd) & 1) Process::Get().fds().Close(fd);
    }
    CpuContext start{};
    if (int64_t rc = ExecProgram(thread, path, argv, envp, start); rc < 0) return rc;
    // The new image reuses the old one's addresses, so every translated block
    // of the replaced image has to go: it now decodes to different code.
    InvalidateGuestCode(AddressSpace::Get().ArenaBase(), AddressSpace::Get().ArenaSize());
    thread.cpu = start;
    thread.name = path;
    SetPendingResume(start.pc, start.x[0]);
    // cpu.cpp will overwrite pc/x0 with the post-SVC values; the pending
    // resume above restores the new image's context one iteration later.
    thread.cpu.pc = start.pc - kResumeBias;
    return static_cast<int64_t>(start.x[0]);
  }
  result = SysFiles(thread, nr, args, handled);
  if (handled) return result;
  result = SysMemory(thread, nr, args, handled);
  if (handled) return result;
  result = SysThreads(thread, nr, args, handled);
  if (handled) return result;
  result = SysSignals(thread, nr, args, handled);
  if (handled) return result;
  result = SysIpc(thread, nr, args, handled);
  if (handled) return result;
  result = SysNet(thread, nr, args, handled);
  if (handled) return result;
  result = SysMisc(thread, nr, args, handled);
  if (handled) return result;

  // Unknown numbers are noisy on purpose: a system image that needs one of
  // them will otherwise fail far away from the cause.  Only the first few
  // occurrences are reported so a loop cannot flood the terminal.
  static int reported[8] = {0};
  static uint64_t reported_nr[8] = {0};
  for (int i = 0; i < 8; ++i) {
    if (reported_nr[i] == nr) {
      if (reported[i] < 3) {
        std::fprintf(stderr, "[phx] unimplemented syscall %llu (%s) tid=%d\n", (unsigned long long)nr,
                     SyscallName(nr), thread.tid);
        ++reported[i];
      }
      return -ENOSYS_;
    }
  }
  for (int i = 0; i < 8; ++i) {
    if (reported_nr[i] == 0) {
      reported_nr[i] = nr;
      reported[i] = 1;
      std::fprintf(stderr, "[phx] unimplemented syscall %llu (%s) tid=%d\n", (unsigned long long)nr,
                   SyscallName(nr), thread.tid);
      break;
    }
  }
  return -ENOSYS_;
}

}  // namespace phx
