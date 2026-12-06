// Internal interfaces shared by the host kernel emulation:
//   kernel.cpp   - syscall dispatch, memory and misc syscalls
//   files.cpp    - open file descriptions, descriptors, devices, pipes/epoll
//   vfs.cpp      - guest path namespace, directory listing, kstat layout
//   threads.cpp  - time, blocking, futexes, thread lifecycle
//   signals.cpp  - guest signal delivery, host fault handler, sigreturn
//
// Nothing here is part of the public engine interface (include/phx/runtime.h);
// these are agreements between the five implementation files above.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "sysroot_internal.h"
#include "vmm_internal.h"

namespace phx {

// ---------------------------------------------------------------------------
// Time (nanoseconds, threads.cpp)

int64_t MonotonicNs();
int64_t RealtimeNs();

// ---------------------------------------------------------------------------
// Guest memory.
//
// Guest addresses are host addresses (identity mapping), so a validated guest
// pointer can be handed straight to ::read/::write.  Validation goes through
// phx::vmm so a bad pointer returns -EFAULT instead of taking the process down.

inline bool GuestRead(uint64_t addr, void* out, size_t len) { return vmm::GuestRead(addr, out, len); }
inline bool GuestWrite(uint64_t addr, const void* in, size_t len) {
  return vmm::GuestWrite(addr, in, len);
}
inline bool GuestReadString(uint64_t addr, std::string& out, size_t max_len = 65536) {
  return vmm::GuestString(addr, out, max_len);
}

template <typename T>
bool GuestReadObj(uint64_t addr, T& out) {
  return GuestRead(addr, &out, sizeof(T));
}
template <typename T>
bool GuestWriteObj(uint64_t addr, const T& in) {
  return GuestWrite(addr, &in, sizeof(T));
}

// ---------------------------------------------------------------------------
// Blocking support.

// deadline_ns: 0 = wait forever, -1 = poll once, >0 = absolute monotonic ns.
constexpr int64_t kNoDeadline = 0;
constexpr int64_t kPollOnly = -1;

// Waits until ready() is true.  Returns 0, -EINTR (a signal is pending for the
// thread) or -ETIMEDOUT.  The predicate runs with the thread's wait lock held.
int64_t BlockUntil(GuestThread& thread, const std::function<bool()>& ready, int64_t deadline_ns,
                   const char* why);

// True when a signal is pending and not blocked.
bool SignalReady(GuestThread& thread);

// A set of threads to wake when some object changes state.
class WaitQueue {
 public:
  void Add(GuestThread* thread);
  void Remove(GuestThread* thread);
  void WakeAll();
  void WakeOne();

 private:
  std::mutex lock_;
  std::vector<GuestThread*> waiters_;
};

// ---------------------------------------------------------------------------
// Futexes (threads.cpp)

int64_t FutexWake(uint64_t address, int count, uint32_t bitset);
int64_t DoFutex(GuestThread& thread, uint64_t uaddr, int op, uint32_t val, uint64_t timeout_uaddr,
                uint64_t uaddr2, uint32_t val3);
// Reads an arm64 timespec timeout and converts it to a BlockUntil deadline.
int64_t TimeoutDeadline(uint64_t timespec_uaddr, bool absolute, bool realtime, int64_t& deadline_ns);

// ---------------------------------------------------------------------------
// Threads (threads.cpp)

uint32_t GuestUid();
uint32_t GuestGid();
int GuestPid();
int GuestCpuCount();

// clone(2) for thread creation (CLONE_VM|CLONE_THREAD family only).
int CreateGuestThread(GuestThread& parent, uint64_t flags, uint64_t newsp, uint64_t ptid, uint64_t tls,
                      uint64_t ctid);
// The tail end of a thread: robust futex list, then CLONE_CHILD_CLEARTID.
void FinishThread(GuestThread& thread);
// Registry for clone(2) children (Process only owns the main thread).
int AllocateGuestTid();
bool RegisterGuestThread(std::unique_ptr<GuestThread> thread);

// Thread syscalls: futex, clone, exit, tid/pid, sleeps, sched_*.
int64_t SysThreads(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);

// ---------------------------------------------------------------------------
// vfs.cpp: the guest path namespace.
//
// Path strings are always absolute and normalized here; ResolvePath (host
// sysroot layer) decides what backs them.

// Joins `path` onto `base` and removes "." / ".." textually.
std::string NormalizeGuestPath(const std::string& base, const std::string& path);
// The parent directory of a guest path ("/" for top level).
std::string ParentGuestPath(const std::string& guest_path);
// The final component of a guest path ("" for "/").
std::string BaseGuestPath(const std::string& guest_path);

struct DirEntryInfo {
  std::string name;
  uint8_t type = abi::DT_UNKNOWN_;
  uint64_t ino = 0;
};

// Lists a guest directory: no "." / ".."; children in stable host order.
int64_t ReadGuestDirectory(const std::string& guest_path, const ResolvedPath& resolved,
                           std::vector<DirEntryInfo>& out);

// Converts a host struct stat to the arm64 kernel layout.
void StatToKstat(const struct stat& in, abi::kstat& out);
// Fills a host struct stat from a guest path (follow = resolve the last link).
int64_t StatGuestPath(const std::string& guest_path, bool follow, struct stat* out);
// The symlink target of a guest path itself (guest namespace string).
int64_t ReadGuestLink(const std::string& guest_path, std::string& target);
// statfs(2) fields for a guest path.
int64_t StatfsGuestPath(const std::string& guest_path, abi::kstatfs* out);

// A stable inode number for a guest path.
uint64_t InodeForGuestPath(const std::string& guest_path);

// Emits getdents64 records.  `at(index, name, type, ino)` returns false past
// the end.  Returns bytes written into `out` (may stop at a record boundary to
// respect `cap`), and advances `index`.
int64_t EmitDirents(uint8_t* out, uint64_t cap, int64_t& index,
                    const std::function<bool(int64_t, std::string&, uint8_t&, uint64_t&)>& at);

// ---------------------------------------------------------------------------
// files.cpp

// Synthesized stdio for fds 0..2 (FdTable has no way to pre-install them).
std::shared_ptr<OpenFile> StdioFile(int fd);
// fd lookup that falls back to stdio for 0..2.
std::shared_ptr<OpenFile> LookupFd(int fd);

// Resolves a path argument (dirfd + guest pointer) to an absolute guest path.
int64_t ResolveAtPath(GuestThread& thread, int dirfd, uint64_t path_addr, std::string& out,
                      bool allow_empty = false);
// Absolute guest path of a directory descriptor (for *at() calls).
int64_t GuestPathOfFd(int fd, std::string& out);

int64_t OpenGuestPath(const std::string& path, uint32_t flags, uint32_t mode,
                      std::shared_ptr<OpenFile>& out);
int64_t RemoveGuestPath(const std::string& path, bool directory);
int64_t MakeGuestDir(const std::string& path, uint32_t mode);
int64_t RenameGuestPath(const std::string& from, const std::string& to, uint32_t flags);
int64_t AccessGuestPath(const std::string& path, uint32_t mode);

// The status flags (O_APPEND, O_NONBLOCK, access mode) of an open file.
uint32_t FileStatusFlags(const std::shared_ptr<OpenFile>& file);
void SetFileStatusFlags(const std::shared_ptr<OpenFile>& file, uint32_t flags);
// The guest path an open file came from ("" for pipes/devices).
const std::string& FileGuestPath(const std::shared_ptr<OpenFile>& file);
void SetFileGuestPath(const std::shared_ptr<OpenFile>& file, const std::string& path);
// Directory listing of an open file (getdents64); -ENOTDIR when not a dir.
int64_t FileGetDents(const std::shared_ptr<OpenFile>& file, void* buf, uint64_t len);
// Truncate an open file.
int64_t FileTruncate(const std::shared_ptr<OpenFile>& file, uint64_t length);
bool FileNonBlocking(const std::shared_ptr<OpenFile>& file);

int64_t SysFiles(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);
// host/src/sys_ipc.cpp: pipes, eventfd, epoll, poll/ppoll, timerfd/signalfd.
int64_t SysIpc(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);
// host/src/sys_net.cpp: socket(2) family.
int64_t SysNet(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);

// ---------------------------------------------------------------------------
// signals.cpp

int64_t SysSignals(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);
// Queues a signal for a thread (kill/tgkill and synchronous faults).
int64_t SendSignal(GuestThread& target, int signal, const abi::ksiginfo& info);
// A synchronous fault in guest code: deliver to the guest handler when one is
// installed, otherwise report and terminate the process with 128+signal.
// Returns true when a frame was pushed (thread->cpu is the handler state).
bool RaiseGuestFault(GuestThread& thread, int signal, int code, uint64_t address);
// The address of the arm64 sigreturn trampoline (mov x8, #139; svc #0).
uint64_t SigreturnTrampoline();
// cpu.cpp overwrites cpu.pc/x0 after every syscall, so a syscall that installs a
// whole new user context (execve, rt_sigreturn) records it here and
// DeliverPendingSignals re-applies it at the top of the next loop iteration.
void SetPendingResume(uint64_t pc, uint64_t x0);

// ---------------------------------------------------------------------------
// kernel.cpp

int64_t SysMemory(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);
int64_t SysMisc(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled);
const char* SyscallName(uint64_t nr);
// Marks guest code as changed so engines drop translated blocks.
void InvalidateGuestCode(uint64_t addr, uint64_t size);
// cpu.cpp resumes a syscall by writing pc = svc_pc + 4 and x0 = result after
// HandleSyscall returns.  A syscall that replaces the whole context (execve,
// rt_sigreturn) must therefore leave pc at (target - 4) and return the target
// x0 so those two writes land on the intended state.
constexpr uint64_t kResumeBias = 4;

}  // namespace phx
