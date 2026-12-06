// Core runtime types shared by the Linux host layer (kernel emulation) and the
// CPU engines.  Guest addresses are identity-mapped into this process: a guest
// pointer is a valid host pointer.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <sys/stat.h>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace phx {

using GuestAddr = uint64_t;

struct Vec128 {
  uint64_t lo = 0, hi = 0;
};

// Complete arm64 user register state, as saved around host calls, signal
// frames and thread creation.
struct CpuContext {
  uint64_t x[31] = {};
  uint64_t sp = 0;
  uint64_t pc = 0;
  uint32_t pstate = 0;
  uint32_t fpcr = 0;
  uint32_t fpsr = 0;
  uint64_t tpidr = 0;  // TPIDR_EL0 (TLS base)
  alignas(16) Vec128 v[32] = {};
};

class OpenFile;

// One contiguous arena handed out to guest mappings.  Identity mapping means
// the guest address is the host address, so the arena must be reserved in the
// host address space up front.
class AddressSpace {
 public:
  static AddressSpace& Get();

  // Reserves [base, base+size) PROT_NONE so that later MAP_FIXED guest
  // mappings never collide with host libraries.
  void Init(uint64_t base, uint64_t size);

  // Linux mmap semantics.  Returns a guest address or -errno.
  int64_t Mmap(uint64_t addr_hint, uint64_t length, uint32_t prot, uint32_t flags,
               std::shared_ptr<OpenFile> file, uint64_t offset);
  int64_t Munmap(uint64_t addr, uint64_t length);
  int64_t Mprotect(uint64_t addr, uint64_t length, uint32_t prot);
  int64_t Mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint32_t flags, uint64_t new_addr);
  int64_t Madvise(uint64_t addr, uint64_t length, int advice);
  int64_t Mlock(uint64_t addr, uint64_t length, bool lock);

  // Called from the host SIGSEGV handler.  Returns true when the fault was a
  // lazy commit inside the guest arena and execution can resume.
  bool HandleFault(uint64_t addr, bool write, bool execute);

  // True when [addr, addr+len) is inside a mapping with PROT_EXEC.
  bool AnyExec(uint64_t addr, uint64_t len) const;

  // True if any page of [addr, addr+len) is mapped with any protection.
  bool AnyMapped(uint64_t addr, uint64_t len) const;
  // Diagnostic: name an anonymous range (shows in /proc/self/maps on host).
  void NameRange(uint64_t addr, uint64_t len, const std::string& name);

  uint64_t ArenaBase() const { return arena_base_; }
  uint64_t ArenaSize() const { return arena_size_; }

 private:
  uint64_t arena_base_ = 0;
  uint64_t arena_size_ = 0;
};

// ---------------------------------------------------------------------------
// File descriptors.

class OpenFile {
 public:
  virtual ~OpenFile() = default;
  virtual int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) = 0;
  virtual int64_t Write(const void* buf, uint64_t count, uint64_t offset, bool positioned) = 0;
  virtual int64_t Seek(int64_t offset, int whence) = 0;
  virtual int64_t Stat(struct ::stat* out) = 0;  // host struct stat (::stat avoids phx::stat)
  virtual bool IsDirectory() const { return false; }
  virtual int64_t Mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, uint64_t offset, uint64_t* out_addr) {
    return -38;  // ENOSYS
  }
  virtual int64_t Ioctl(uint64_t request, uint64_t arg) { return -25; }  // ENOTTY
  virtual int64_t Poll(bool* readable, bool* writable) { *readable = false; *writable = false; return 0; }
  virtual std::string Path() const { return {}; }
};

struct FdEntry {
  std::shared_ptr<OpenFile> file;
  uint32_t flags = 0;   // O_CLOEXEC etc.
  bool used = false;
};

class FdTable {
 public:
  int Allocate(std::shared_ptr<OpenFile> file, uint32_t flags = 0);
  std::shared_ptr<OpenFile> Get(int fd) const;
  bool Close(int fd);
  int Dup(int fd, int min_fd);
  int32_t GetFlags(int fd) const;
  bool SetFlags(int fd, uint32_t flags);
  std::vector<int> OpenFds() const;

 private:
  mutable std::mutex lock_;
  std::map<int, FdEntry> entries_;
  int next_ = 3;
};

// ---------------------------------------------------------------------------
// Threads.

class GuestThread {
 public:
  int tid = 0;
  std::string name = "main";
  CpuContext cpu;
  uint64_t clear_child_tid = 0;
  uint64_t robust_list = 0;
  uint64_t robust_list_len = 0;

  // Signals.
  std::mutex signal_lock;
  uint64_t sigmask = ~0ull;
  std::atomic<uint64_t> pending{0};
  std::deque<int> pending_signals;
  std::atomic<bool> in_handler{false};

  // Blocking support: everything interruptible sleeps on this condition.
  std::mutex wait_lock;
  std::condition_variable wait_cv;
  std::atomic<bool> interrupt{false};
  std::atomic<const char*> blocked_in{nullptr};

  void Interrupt();
  void ClearInterrupt();
};

class Process {
 public:
  static Process& Get();

  AddressSpace& space() { return AddressSpace::Get(); }
  FdTable& fds() { return fds_; }

  // Registers the calling host thread as a guest thread.
  GuestThread* RegisterCurrentThread(const std::string& name);
  GuestThread* FindThread(int tid);
  void RemoveThread(int tid);
  std::vector<GuestThread*> Threads();

  std::string program_name;
  std::vector<std::string> argv;
  std::vector<std::string> envp;

  // Root of the mounted Android system tree (host path of guest '/').
  std::string sysroot;
  std::string data_dir;
  std::string apk_path;

 private:
  FdTable fds_;
  std::mutex threads_lock_;
  std::map<int, std::unique_ptr<GuestThread>> threads_;
  int next_tid_ = 1000;
  static thread_local GuestThread* current_;
};

GuestThread* CurrentThread();

// ---------------------------------------------------------------------------
// Kernel entry points implemented by host/src/*.cpp.

// Executes a guest program from the start: loads the ELF (and its arm64
// interpreter), builds the initial stack, and returns the first register
// state.  Implemented in exec.cpp.
int64_t ExecProgram(GuestThread& thread, const std::string& path, const std::vector<std::string>& argv,
                    const std::vector<std::string>& envp, CpuContext& start);

// Linux arm64 syscall dispatch.  Returns the syscall result (x0) or -errno.
int64_t HandleSyscall(GuestThread& thread, uint64_t nr, const uint64_t args[6]);

// Host SIGSEGV/SIGBUS handler installation (first-touch commits + engine
// fault recovery).  Implemented in memory.cpp.
void InstallFaultHandler();

}  // namespace phx
