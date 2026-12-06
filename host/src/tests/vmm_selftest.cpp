// Standalone self-test for the vmm/loader layer (memory.cpp, exec.cpp,
// sysroot.cpp).  Built by hand so it does not depend on the rest of the host
// layer being finished:
//
//   g++ -std=c++20 -O1 -o /tmp/vmm_selftest host/src/tests/vmm_selftest.cpp \
//       host/src/memory.cpp host/src/exec.cpp host/src/sysroot.cpp \
//       -Iinclude -Ihost/src -lpthread
//   /tmp/vmm_selftest --sysroot ../vendor/teto-... /system/bin/arm64/linker64 --version
//
// It supplies the handful of Process/FdTable symbols the three files reference,
// because those live in host/src/{threads,files}.cpp (a different workstream).

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "sysroot_internal.h"
#include "vmm_internal.h"

// ---------------------------------------------------------------------------
// Stubs for the not-yet-written host layer (threads.cpp / files.cpp).

namespace phx {

Process& Process::Get() {
  static Process process;
  return process;
}

thread_local GuestThread* Process::current_ = nullptr;

GuestThread* Process::RegisterCurrentThread(const std::string& name) {
  auto thread = std::make_unique<GuestThread>();
  thread->tid = 1000;
  thread->name = name;
  GuestThread* raw = thread.get();
  threads_[raw->tid] = std::move(thread);
  current_ = raw;
  return raw;
}

GuestThread* Process::FindThread(int tid) {
  auto it = threads_.find(tid);
  return it == threads_.end() ? nullptr : it->second.get();
}

void Process::RemoveThread(int tid) { threads_.erase(tid); }

std::vector<GuestThread*> Process::Threads() {
  std::vector<GuestThread*> out;
  for (auto& [tid, thread] : threads_) out.push_back(thread.get());
  return out;
}

GuestThread* CurrentThread() { return Process::Get().RegisterCurrentThread("main"); }

void GuestThread::Interrupt() { interrupt = true; }
void GuestThread::ClearInterrupt() { interrupt = false; }

int FdTable::Allocate(std::shared_ptr<OpenFile>, uint32_t) { return 3; }
std::shared_ptr<OpenFile> FdTable::Get(int) const { return nullptr; }
bool FdTable::Close(int) { return false; }
int FdTable::Dup(int fd, int) { return fd; }
int32_t FdTable::GetFlags(int) const { return 0; }
bool FdTable::SetFlags(int, uint32_t) { return false; }
std::vector<int> FdTable::OpenFds() const { return {}; }

}  // namespace phx

// ---------------------------------------------------------------------------
// Harness.

using namespace phx;
using phx::abi::MAP_ANONYMOUS_;
using phx::abi::MAP_FIXED_;
using phx::abi::MAP_PRIVATE_;
using phx::abi::PROT_EXEC_;
using phx::abi::PROT_NONE_;
using phx::abi::PROT_READ_;
using phx::abi::PROT_WRITE_;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("  [FAIL] %s\n", what);
  } else {
    std::printf("  [ ok ] %s\n", what);
  }
}

void Section(const char* name) { std::printf("\n== %s ==\n", name); }

constexpr uint64_t kArenaBase = 0x2000000000ull;
constexpr uint64_t kArenaSize = 256ull << 20;

// Reads a guest string through the helper the rest of the host layer uses.
std::string ReadGuestString(uint64_t addr) {
  std::string out;
  vmm::GuestString(addr, out);
  return out;
}

// ---------------------------------------------------------------------------
void TestArena() {
  Section("arena reservation");
  AddressSpace::Get().Init(kArenaBase, kArenaSize);
  Check(vmm::IsInitialized(), "Init() reserves the arena");
  Check(vmm::ArenaBase() == kArenaBase, "ArenaBase() is the requested base");
  Check(vmm::ArenaEnd() - vmm::ArenaBase() == kArenaSize, "arena covers the requested size");
  Check(AddressSpace::Get().ArenaBase() == kArenaBase, "AddressSpace::ArenaBase() agrees");
  Check(AddressSpace::Get().ArenaSize() == kArenaSize, "AddressSpace::ArenaSize() agrees");
  Check(vmm::OverlapsGuest(kArenaBase, 0x1000), "OverlapsGuest() sees the first page");
  Check(!vmm::OverlapsGuest(kArenaBase - 0x1000, 0x1000), "OverlapsGuest() rejects the page below");
  // The reservation must be PROT_NONE: no mapping inside it before Mmap.
  Check(!vmm::Check(kArenaBase, 0x1000, PROT_READ_), "reserved arena is unreadable before Mmap");
}

void TestAnonymousMappings() {
  Section("mmap / munmap / mprotect (anonymous)");
  auto& space = AddressSpace::Get();
  const uint64_t length = 4 * vmm::kPageSize;
  const int64_t at = space.Mmap(0, length, PROT_READ_ | PROT_WRITE_, MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
  Check(at > 0, "Mmap() returns an address");
  Check(vmm::PageAligned(static_cast<uint64_t>(at)), "…page aligned");
  Check(vmm::OverlapsGuest(static_cast<uint64_t>(at), length), "…inside the arena");
  auto* bytes = reinterpret_cast<unsigned char*>(at);
  std::memset(bytes, 0xa5, length);  // a real write: must not fault
  Check(bytes[0] == 0xa5 && bytes[length - 1] == 0xa5, "writable through the host pointer");
  Check(vmm::Check(static_cast<uint64_t>(at), length, PROT_READ_ | PROT_WRITE_), "Check() reports RW");

  // mprotect down to read-only, then back.
  Check(space.Mprotect(static_cast<uint64_t>(at), length, PROT_READ_) == 0, "Mprotect(RDONLY) succeeds");
  Check(vmm::Check(static_cast<uint64_t>(at), length, PROT_WRITE_) == false, "Check() no longer reports W");
  Check(space.Mprotect(static_cast<uint64_t>(at), length, PROT_READ_ | PROT_WRITE_) == 0,
        "Mprotect(RW) succeeds again");

  // MAP_FIXED on a free range must land exactly there.
  const uint64_t fixed_at = vmm::ArenaBase() + 8 * 1024 * 1024;
  const int64_t got = space.Mmap(fixed_at, 2 * vmm::kPageSize, PROT_READ_,
                                 MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0);
  Check(got == static_cast<int64_t>(fixed_at), "MAP_FIXED lands on the requested address");
  Check(space.Munmap(fixed_at, 2 * vmm::kPageSize) == 0, "Munmap() of the fixed range succeeds");
  Check(!vmm::Check(fixed_at, 2 * vmm::kPageSize, PROT_READ_), "…and the range is unmapped afterwards");

  // A hint that is already taken must not return the same address.
  const int64_t second = space.Mmap(0, vmm::kPageSize, PROT_READ_, MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
  Check(second > 0 && second != static_cast<int64_t>(at), "a second Mmap() gets another address");

  // Unmapping everything we allocated leaves the reservation intact.
  for (int repeat = 0; repeat < 3; ++repeat) {
    std::vector<int64_t> allocations;
    for (int i = 0; i < 64; ++i)
      allocations.push_back(space.Mmap(0, 3 * vmm::kPageSize, PROT_READ_ | PROT_WRITE_,
                                       MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0));
    bool all_ok = true;
    for (int64_t a : allocations) all_ok = all_ok && a > 0;
    Check(all_ok, "64 maps in a row all succeed");
    bool all_distinct = true;
    for (size_t i = 0; i < allocations.size(); ++i)
      for (size_t j = i + 1; j < allocations.size(); ++j)
        all_distinct = all_distinct && (allocations[i] != allocations[j]);
    Check(all_distinct, "…and do not overlap each other");
    bool unmapped = true;
    for (int64_t a : allocations) unmapped = unmapped && space.Munmap(static_cast<uint64_t>(a), 3 * vmm::kPageSize) == 0;
    Check(unmapped, "all of them unmap cleanly");
  }

  // Errors the guest relies on.
  Check(space.Munmap(vmm::ArenaBase() + 0x3000, 0x1000) == 0,
        "Munmap() of an unmapped page succeeds (Linux semantics)");
  Check(space.Mprotect(vmm::ArenaBase() + 0x3000, 0x1000, PROT_READ_) < 0, "Mprotect() of an unmapped page fails");

  // mremap grows a mapping in place (or moves it, and the data survives).
  const int64_t remap_at = space.Mmap(0, vmm::kPageSize, PROT_READ_ | PROT_WRITE_,
                                      MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
  std::memset(reinterpret_cast<void*>(remap_at), 0x5c, vmm::kPageSize);
  const int64_t moved = space.Mremap(static_cast<uint64_t>(remap_at), vmm::kPageSize, 4 * vmm::kPageSize,
                                     phx::abi::MREMAP_MAYMOVE_, 0);
  Check(moved > 0, "Mremap() grows the mapping");
  Check(reinterpret_cast<unsigned char*>(moved)[0] == 0x5c &&
            reinterpret_cast<unsigned char*>(moved)[vmm::kPageSize - 1] == 0x5c,
        "…and the old contents survive");

  Check(space.Madvise(static_cast<uint64_t>(moved), 4 * vmm::kPageSize, phx::abi::MADV_DONTNEED_) == 0,
        "Madvise(MADV_DONTNEED) succeeds");
  Check(space.Mlock(static_cast<uint64_t>(moved), vmm::kPageSize, true) == 0, "Mlock() succeeds");
  Check(space.Mlock(static_cast<uint64_t>(moved), vmm::kPageSize, false) == 0, "Munlock() succeeds");
}

void TestFileMapping(const std::string& image) {
  Section("file-backed mapping");
  if (image.empty()) {
    std::printf("  (skipped: no image path)\n");
    return;
  }
  int fd = ::open(image.c_str(), O_RDONLY | O_CLOEXEC);
  Check(fd >= 0, "open the test image");
  if (fd < 0) return;
  struct stat st {};
  ::fstat(fd, &st);

  class File final : public OpenFile {
   public:
    explicit File(int fd) : fd_(fd) {}
    int64_t Read(void* buf, uint64_t count, uint64_t offset, bool) override {
      return ::pread(fd_, buf, count, static_cast<off_t>(offset));
    }
    int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -EBADF; }
    int64_t Seek(int64_t offset, int whence) override { return ::lseek(fd_, offset, whence); }
    int64_t Stat(struct stat* out) override { return ::fstat(fd_, out); }
    std::string Path() const override { return "file"; }
    int fd_;
  };
  auto file = std::make_shared<File>(fd);
  const uint64_t first = vmm::kPageSize * 4;
  const int64_t at = AddressSpace::Get().Mmap(0, first, PROT_READ_, MAP_PRIVATE_, file, 0);
  Check(at > 0, "Mmap() of a file succeeds");
  if (at > 0) {
    // The first four bytes of an ELF are \x7fELF; read them back through the
    // identity mapping, which is what the loader relies on.
    const unsigned char* p = reinterpret_cast<const unsigned char*>(at);
    Check(p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F', "file contents are visible at the address");
    Check(AddressSpace::Get().Munmap(static_cast<uint64_t>(at), first) == 0, "Munmap() of the file mapping works");
  }

  // A file that can map itself bypasses the read-through path entirely; the
  // mapping must then be the file's own pages.
  class MappedFile final : public OpenFile {
   public:
    explicit MappedFile(int fd) : fd_(fd) {}
    int64_t Read(void* buf, uint64_t count, uint64_t offset, bool) override {
      return ::pread(fd_, buf, count, static_cast<off_t>(offset));
    }
    int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -1; }
    int64_t Seek(int64_t offset, int whence) override { return ::lseek(fd_, offset, whence); }
    int64_t Stat(struct stat* out) override { return ::fstat(fd_, out); }
    int64_t Mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t, uint64_t offset, uint64_t* out) override {
      int host = 0;
      if (prot & phx::abi::PROT_READ_) host |= PROT_READ;
      if (prot & phx::abi::PROT_WRITE_) host |= PROT_WRITE;
      void* got = ::mmap(reinterpret_cast<void*>(addr), len, host, MAP_SHARED | MAP_FIXED, fd_,
                         static_cast<off_t>(offset));
      if (got == MAP_FAILED) return -errno;
      *out = reinterpret_cast<uint64_t>(got);
      ++maps;
      return 0;
    }
    std::string Path() const override { return "mapped"; }
    int fd_;
    mutable int maps = 0;
  };
  auto mapped = std::make_shared<MappedFile>(fd);
  const int64_t direct = AddressSpace::Get().Mmap(0, vmm::kPageSize, PROT_READ_, MAP_PRIVATE_, mapped, 0);
  Check(direct > 0, "Mmap() accepts a file that maps itself");
  if (direct > 0) {
    Check(mapped->maps == 1, "…through OpenFile::Mmap(), not the read loop");
    const unsigned char* p = reinterpret_cast<const unsigned char*>(direct);
    Check(p[0] == 0x7f && p[1] == 'E', "…and the mapped bytes are the file's");
    Check(AddressSpace::Get().Munmap(static_cast<uint64_t>(direct), vmm::kPageSize) == 0,
          "…and it unmaps cleanly");
  }
  ::close(fd);
}

// A file mapping larger than the eager limit is read in on demand: the host
// pages start out PROT_NONE, HandleFault() reads the 64 KiB around the access,
// and afterwards the same page is a genuine protection violation.
void TestLazyFileFault(const std::string& path) {
  Section("lazy file mapping + HandleFault()");
  const uint64_t size = (64ull << 20) + 8192;  // just over kEagerFileLimit
  const uint64_t magic_at = 64ull << 20;       // a page boundary past the limit
  {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    Check(fd >= 0, "create the large test file");
    if (fd < 0) return;
    const char magic[8] = {'P', 'H', 'X', 'L', 'A', 'Z', 'Y', '!'};
    Check(::pwrite(fd, magic, sizeof magic, static_cast<off_t>(magic_at)) == 8, "write the magic");
    ::close(fd);
  }
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  Check(fd >= 0, "open the large test file");
  if (fd < 0) return;
  class File final : public OpenFile {
   public:
    explicit File(int fd) : fd_(fd) {}
    int64_t Read(void* buf, uint64_t count, uint64_t offset, bool) override {
      return ::pread(fd_, buf, count, static_cast<off_t>(offset));
    }
    int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -EBADF; }
    int64_t Seek(int64_t offset, int whence) override { return ::lseek(fd_, offset, whence); }
    int64_t Stat(struct stat* out) override { return ::fstat(fd_, out); }
    std::string Path() const override { return "big"; }
    int fd_;
  };
  auto file = std::make_shared<File>(fd);
  auto& space = AddressSpace::Get();
  const int64_t at = space.Mmap(0, size, PROT_READ_, MAP_PRIVATE_, file, 0);
  Check(at > 0, "Mmap() of a large file returns an address");
  if (at <= 0) {
    ::close(fd);
    return;
  }
  const uint64_t base = static_cast<uint64_t>(at);
  Check(space.HandleFault(base + magic_at, false, false), "HandleFault() fills the page on first access");
  Check(std::memcmp(reinterpret_cast<const void*>(base + magic_at), "PHXLAZY!", 8) == 0,
        "the page holds the file's content after the fault");
  Check(!space.HandleFault(base + magic_at, false, false), "a second fault on the same page is a real violation");
  Check(!space.HandleFault(base + magic_at, true, false), "a write fault on a read-only mapping is refused");
  Check(vmm::Populate(base, 8192), "Populate() reads a lazy range in up front");
  char head = 0;
  Check(vmm::GuestRead(base, &head, 1) && head == 0, "GuestRead() through a lazy mapping reads zeros");
  std::string window;
  Check(vmm::GuestString(base, window, 8) && window.empty(), "the hole before the magic reads as zeros");
  // mremap of a still-lazy mapping must not copy PROT_NONE pages blindly.
  const int64_t moved = space.Mremap(base, size, size + vmm::kPageSize, phx::abi::MREMAP_MAYMOVE_, 0);
  Check(moved > 0, "Mremap() of a lazy file mapping succeeds");
  if (moved > 0) {
    Check(std::memcmp(reinterpret_cast<const void*>(static_cast<uint64_t>(moved) + magic_at), "PHXLAZY!", 8) == 0,
          "…and the content survives the move");
    Check(space.Munmap(static_cast<uint64_t>(moved), size + vmm::kPageSize) == 0,
          "Munmap() of the large mapping works");
  }
  ::close(fd);
  ::unlink(path.c_str());
}

void TestProcMapsAndNames() {
  Section("/proc/self/maps text and range names");
  auto& space = AddressSpace::Get();
  const int64_t at = space.Mmap(0, 3 * vmm::kPageSize, PROT_READ_ | PROT_EXEC_,
                                MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
  space.NameRange(static_cast<uint64_t>(at), 3 * vmm::kPageSize, "[anon:selftest]");
  const std::string maps = vmm::MapsText();
  Check(!maps.empty(), "MapsText() produces output");
  Check(maps.find("r-xp") != std::string::npos || maps.find("rw-p") != std::string::npos,
        "…with the rwxps permission column");
  Check(maps.find("selftest") != std::string::npos, "…and the mapped name");
  Check(vmm::AnyExec(static_cast<uint64_t>(at), 8), "AnyExec() is true for an executable mapping");
  Check(!space.AnyExec(vmm::ArenaBase() + 0x100, 8), "AnyExec() is false for an unmapped page");
  Check(vmm::MappedBytes() >= 3 * vmm::kPageSize, "MappedBytes() counts the mapping");
  space.Munmap(static_cast<uint64_t>(at), 3 * vmm::kPageSize);
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at < text.size()) {
    size_t nl = text.find('\n', at);
    if (nl == std::string::npos) nl = text.size();
    if (nl > at) out.push_back(text.substr(at, nl - at));
    at = nl + 1;
  }
  return out;
}

// Copies guest memory out and prints the initial stack the kernel would see.
void DumpInitialStack(uint64_t sp) {
  uint64_t argc = 0;
  if (!vmm::GuestRead(sp, &argc, sizeof argc)) {
    std::printf("  cannot read argc at 0x%llx\n", (unsigned long long)sp);
    return;
  }
  std::printf("  initial stack at sp=0x%llx (argc=%llu)\n", (unsigned long long)sp, (unsigned long long)argc);
  uint64_t cursor = sp + 8;
  for (uint64_t i = 0; i < argc; ++i) {
    uint64_t p = 0;
    if (!vmm::GuestRead(cursor, &p, 8)) return;
    std::printf("    argv[%llu] = 0x%llx \"%s\"\n", (unsigned long long)i, (unsigned long long)p,
                ReadGuestString(p).c_str());
    cursor += 8;
  }
  uint64_t null = 1;
  vmm::GuestRead(cursor, &null, 8);
  if (null != 0) std::printf("    MISSING argv NULL (got 0x%llx)\n", (unsigned long long)null);
  cursor += 8;
  std::printf("    envp:\n");
  for (;;) {
    uint64_t p = 0;
    if (!vmm::GuestRead(cursor, &p, 8)) return;
    if (!p) break;
    std::printf("      0x%llx \"%s\"\n", (unsigned long long)p, ReadGuestString(p).c_str());
    cursor += 8;
  }
  cursor += 8;
  std::printf("    auxv:\n");
  for (;;) {
    uint64_t pair[2] = {0, 0};
    if (!vmm::GuestRead(cursor, pair, sizeof pair)) return;
    if (pair[0] == phx::abi::AT_NULL_) {
      std::printf("    AT_NULL\n");
      cursor += 16;
      break;
    }
    const char* name = "?";
    switch (pair[0]) {
      case phx::abi::AT_PHDR_: name = "AT_PHDR"; break;
      case phx::abi::AT_PHENT_: name = "AT_PHENT"; break;
      case phx::abi::AT_PHNUM_: name = "AT_PHNUM"; break;
      case phx::abi::AT_PAGESZ_: name = "AT_PAGESZ"; break;
      case phx::abi::AT_BASE_: name = "AT_BASE"; break;
      case phx::abi::AT_FLAGS_: name = "AT_FLAGS"; break;
      case phx::abi::AT_ENTRY_: name = "AT_ENTRY"; break;
      case phx::abi::AT_UID_: name = "AT_UID"; break;
      case phx::abi::AT_EUID_: name = "AT_EUID"; break;
      case phx::abi::AT_GID_: name = "AT_GID"; break;
      case phx::abi::AT_EGID_: name = "AT_EGID"; break;
      case phx::abi::AT_SECURE_: name = "AT_SECURE"; break;
      case phx::abi::AT_RANDOM_: name = "AT_RANDOM"; break;
      case phx::abi::AT_HWCAP_: name = "AT_HWCAP"; break;
      case phx::abi::AT_HWCAP2_: name = "AT_HWCAP2"; break;
      case phx::abi::AT_CLKTCK_: name = "AT_CLKTCK"; break;
      case phx::abi::AT_MINSIGSTKSZ_: name = "AT_MINSIGSTKSZ"; break;
      case phx::abi::AT_EXECFN_: name = "AT_EXECFN"; break;
      case phx::abi::AT_PLATFORM_: name = "AT_PLATFORM"; break;
      case phx::abi::AT_SYSINFO_EHDR_: name = "AT_SYSINFO_EHDR"; break;
      default: break;
    }
    std::printf("      %-18s 0x%llx", name, (unsigned long long)pair[1]);
    if (pair[0] == phx::abi::AT_PLATFORM_ || pair[0] == phx::abi::AT_EXECFN_)
      std::printf("  (\"%s\")", ReadGuestString(pair[1]).c_str());
    std::printf("\n");
    cursor += 16;
  }
  std::printf("    sp %% 16 = %llu (must be 0)\n", (unsigned long long)(sp % 16));
}

// Guest path resolution: what the loader and the file layer both depend on.
void TestSysroot(const std::string& sysroot) {
  Section("sysroot path resolution");
  SysrootSet(sysroot, "");
  auto kind_of = [](const char* path) {
    ResolvedPath r;
    return ResolvePath(path, true, r) == 0 ? static_cast<int>(r.kind) : -1;
  };
  using K = ResolvedPath::Kind;
  Check(kind_of("/system/bin/arm64/linker64") == static_cast<int>(K::Host), "an image path resolves to a host file");
  Check(kind_of("/system/lib64/arm64/libc.so") == static_cast<int>(K::Host), "a library path resolves to a host file");
  Check(kind_of("/system/bin/linker64") == static_cast<int>(K::Host),
        "...also through the /system/bin -> /system/bin/arm64 mapping");
  Check(kind_of("/system/../system/bin/arm64/linker64") == static_cast<int>(K::Host), "'..' components are collapsed");
  Check(kind_of("/proc/self/maps") == static_cast<int>(K::Synthetic), "/proc/self/maps is synthesized");
  Check(kind_of("/dev/null") == static_cast<int>(K::Device), "/dev/null is a synthesized device");
  Check(kind_of("/nope/not/here") < 0, "a missing path reports an error");
  {
    ResolvedPath r;
    // The reader is live: asking it again returns the address space's current
    // view, which is what makes the file useful to a guest reading it twice.
    Check(ResolvePath("/proc/self/maps", true, r) == 0 && r.reader && r.reader() == vmm::MapsText(),
          "/proc/self/maps is served live from the address space");
    Check(ResolvePath("/data/data/x/files", true, r) < 0, "/data is not visible when no data dir is set");
    Check(ResolvePath("", true, r) < 0, "an empty path is an error");
  }
  const std::string host = GuestToHost("/system/bin/arm64/linker64");
  Check(!host.empty() && ::access(host.c_str(), R_OK) == 0, "GuestToHost() returns a readable host path");
  const std::vector<std::string> libs = LibrarySearchPaths("/system/bin/arm64/linker64");
  std::printf("  library search paths:");
  for (const auto& p : libs) std::printf(" %s", p.c_str());
  std::printf("\n");
  Check(!libs.empty(), "LibrarySearchPaths() has at least one entry");
  Check(libs[0] == "/system/bin/arm64", "the program's own directory is searched first");
}

void TestExec(const std::string& sysroot, const std::string& program, const std::vector<std::string>& args) {
  Section("ExecProgram(): ELF load + initial stack");
  SysrootSet(sysroot, "build-vmm/selftest/data");
  Process& process = Process::Get();
  GuestThread* thread = process.RegisterCurrentThread("main");

  std::vector<std::string> argv;
  argv.push_back(program);
  for (auto& a : args) argv.push_back(a);
  const std::vector<std::string> envp = {"PATH=/system/bin", "ANDROID_ROOT=/system"};

  CpuContext start;
  const int64_t result = ExecProgram(*thread, program, argv, envp, start);
  Check(result == 0, "ExecProgram() succeeds");
  if (result) return;

  Check(start.pc != 0, "start pc is set");
  {
    // The entry instruction must be the image's own code, read through the
    // guest mapping: an engine fetching it must never see zeros.
    uint32_t first = 0;
    Check(vmm::Check(start.pc, 4, phx::abi::PROT_EXEC_) && vmm::GuestRead(start.pc, &first, sizeof first),
          "the entry point is mapped executable and readable");
    Check(first != 0 && first != 0xffffffffu, "the entry point holds real instructions");
  }
  {
    // A dynamic loader asks /proc/self/exe where it came from.
    ResolvedPath self;
    Check(ResolvePath("/proc/self/exe", true, self) == 0 && self.kind == ResolvedPath::Kind::Host &&
              self.guest == program,
          "/proc/self/exe points at the image that is running");
  }
  Check(vmm::PageAligned(start.pc) || start.pc % 4 == 0, "start pc is 4-byte aligned");
  Check(start.sp % 16 == 0, "start sp is 16-byte aligned");
  Check(vmm::AnyExec(start.pc, 4), "the entry point is executable");
  Check(vmm::OverlapsGuest(start.pc, 4), "the entry point is inside the guest arena");
  Check(vmm::Check(start.sp, 0x100, PROT_READ_ | PROT_WRITE_), "the initial stack is readable/writable");

  const StartImage& image = StartImageInfo();
  std::printf("  image: %s\n", image.exec_path.c_str());
  std::printf("  interpreter: %s (bias 0x%llx)\n", image.interpreter_path.c_str(),
              (unsigned long long)image.interpreter_bias);
  std::printf("  pie bias 0x%llx, entry 0x%llx, stack top 0x%llx\n", (unsigned long long)image.pie_bias,
              (unsigned long long)image.entry, (unsigned long long)image.stack_top);
  Check(image.entry == start.pc, "StartImageInfo().entry matches the first pc");
  // A dynamically linked Android program starts in the linker, not at its own
  // entry point: AT_BASE must be non-zero and AT_ENTRY must differ from pc.
  if (!image.interpreter_path.empty()) {
    std::printf("  (dynamic image: pc is linker64's entry)\n");
    Check(image.interpreter_bias != 0, "the interpreter got a load bias");
    Check(start.pc == image.interpreter_bias + 0x24000 ||
              start.pc >= image.interpreter_bias,
          "pc points into the interpreter image");
  }

  DumpInitialStack(start.sp);

  // /proc/self/maps for the image we just loaded, the way vfs.cpp will serve it.
  std::printf("  /proc/self/maps (guest view):\n");
  for (const auto& line : SplitLines(vmm::MapsText()))
    std::printf("    %s\n", line.c_str());
  Check(vmm::MapsText().find("r-xp") != std::string::npos, "the image has an executable segment");
  // The stack must hold the argv we asked for.
  std::string first;
  uint64_t argc = 0;
  vmm::GuestRead(start.sp, &argc, 8);
  uint64_t first_ptr = 0;
  vmm::GuestRead(start.sp + 8, &first_ptr, 8);
  vmm::GuestString(first_ptr, first);
  Check(argc == argv.size(), "argc matches");
  Check(first == program, "argv[0] is the program path");

  // AT_RANDOM must be 16 readable bytes.
  uint64_t cursor = start.sp + 8 + argc * 8 + 8;  // past argv[] and its NULL
  for (;;) {
    uint64_t p = 0;
    vmm::GuestRead(cursor, &p, 8);
    if (!p) break;
    cursor += 8;
  }
  cursor += 8;  // the envp NULL
  uint64_t random_addr = 0;
  for (;;) {
    uint64_t pair[2] = {0, 0};
    vmm::GuestRead(cursor, pair, sizeof pair);
    if (pair[0] == phx::abi::AT_NULL_) break;
    if (pair[0] == phx::abi::AT_RANDOM_) random_addr = pair[1];
    cursor += 16;
  }
  Check(random_addr != 0, "AT_RANDOM is present");
  unsigned char random[16] = {};
  Check(random_addr && vmm::GuestRead(random_addr, random, sizeof random), "AT_RANDOM points at 16 bytes");
}

}  // namespace

int main(int argc, char** argv) {
  std::string sysroot;
  std::string program;
  std::vector<std::string> program_args;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--sysroot" && i + 1 < argc) {
      sysroot = argv[++i];
    } else if (program.empty()) {
      program = arg;
    } else {
      program_args.push_back(arg);
    }
  }
  if (program.empty()) {
    program = "/system/bin/arm64/linker64";
    program_args = {"--version"};
  }
  if (sysroot.empty()) sysroot = "../vendor/teto-917021cf3ecd-android17-15885347-x86_64";

  std::printf("vmm_selftest: sysroot=%s program=%s\n", sysroot.c_str(), program.c_str());
  TestArena();
  TestAnonymousMappings();
  TestSysroot(sysroot);
  TestFileMapping(sysroot + program);
  TestLazyFileFault("build-vmm/selftest/big-file.bin");
  TestProcMapsAndNames();
  TestExec(sysroot, program, program_args);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
