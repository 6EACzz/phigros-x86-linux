// The concrete OpenFile implementations the kernel layer uses.
//
// include/phx/runtime.h deliberately exposes a small OpenFile interface (read,
// write, seek, stat, poll, ioctl) because that is all the loader, the address
// space and the platform layers need.  The syscall layer needs more: the guest
// path a descriptor came from, its O_APPEND/O_NONBLOCK status flags, dirent
// iteration, truncation, an "on close" hook (pipes), and a readiness mask for
// epoll.  GuestFile adds exactly those, and everything here derives from it.
//
// Split out of files.cpp so sys_ipc.cpp (pipes, eventfd, epoll) and sys_net.cpp
// (socketpair) can define their own kinds without duplicating the base.
#pragma once

#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "sys_internal.h"

namespace phx {

// The extra interface the kernel needs from an open file.
class GuestFile : public OpenFile {
 public:
  uint32_t StatusFlags() const { return status_flags; }
  void SetStatusFlags(uint32_t flags) {
    const bool was = (status_flags & abi::O_NONBLOCK_) != 0;
    status_flags = flags;
    // O_NONBLOCK is a property of the underlying host descriptor, not just a
    // number the guest can read back.  Storing it without applying it leaves
    // every descriptor blocking, so a guest that sets O_NONBLOCK and then waits
    // for EAGAIN instead blocks forever in recv()/read(): the game never sees a
    // reply and the request hangs with no error anywhere.  This was the cause of
    // "login succeeded, then nothing happens" -- TapTap's own HTTP client made a
    // non-blocking socket, the host kept it blocking, and its read never
    // returned.
    const bool now = (flags & abi::O_NONBLOCK_) != 0;
    if (was != now) ApplyNonBlocking(now);
  }

  // Pushes O_NONBLOCK onto the host descriptor.  Only the subclasses that own a
  // real host fd override this; generated files have no descriptor to change.
  virtual void ApplyNonBlocking(bool on) { (void)on; }

  // Epoll/ppoll readiness, in abi::EPOLL* bits (0 = not ready).
  virtual uint32_t ReadyEvents() const { return 0; }
  // getdents64 records; -ENOTDIR_ for a non-directory.
  virtual int64_t GetDents(void* buf, uint64_t len) {
    (void)buf;
    (void)len;
    return -abi::ENOTDIR_;
  }
  virtual int64_t Truncate(uint64_t length) {
    (void)length;
    return -abi::EINVAL_;
  }
  // Called once when the last descriptor referring to this file is closed.
  virtual void OnClose() {}

  // Guest path this descriptor names ("" for anonymous objects).
  std::string guest_path;
  // O_APPEND/O_NONBLOCK/access mode, as fcntl(F_GETFL) reports them.
  uint32_t status_flags = 0;
};

// A file on the host filesystem.
class PosixFile final : public GuestFile {
 public:
  PosixFile(int fd, std::string path, bool directory, uint32_t status);
  ~PosixFile() override;

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t Stat(struct stat* out) override;
  int64_t Ioctl(uint64_t request, uint64_t arg) override;
  int64_t Poll(bool* readable, bool* writable) override;
  uint32_t ReadyEvents() const override;
  int64_t GetDents(void* buf, uint64_t len) override;
  int64_t Truncate(uint64_t length) override;
  void OnClose() override;
  bool IsDirectory() const override { return directory_; }
  std::string Path() const override { return guest_path; }

 private:
  int fd_ = -1;
  bool directory_ = false;
  uint64_t position_ = 0;
  std::mutex lock_;
  // Directory listing, filled on the first getdents64.
  mutable std::mutex dents_lock_;
  std::vector<DirEntryInfo> dents_;
  int64_t dents_index_ = 0;
  bool dents_loaded_ = false;
};

// Generated content: /proc/self/maps, /proc/self/cmdline, linkerconfig, ...
class MemoryFile final : public GuestFile {
 public:
  MemoryFile(std::string content, uint64_t ino);
  explicit MemoryFile(std::string content);

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t ReadAt(void* buf, uint64_t count, uint64_t offset);
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t Stat(struct stat* out) override;
  uint32_t ReadyEvents() const override { return abi::EPOLLIN_; }
  void Append(const std::string& more) { content_ += more; }
  const std::string& content() const { return content_; }

 private:
  std::string content_;
  uint64_t ino_ = 1;
  uint64_t position_ = 0;
};

// /dev/null, /dev/zero, /dev/random, /dev/urandom.
class DeviceFile final : public GuestFile {
 public:
  DeviceFile(std::string name, std::string path);

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t Stat(struct stat* out) override;
  int64_t Ioctl(uint64_t request, uint64_t arg) override;
  uint32_t ReadyEvents() const override { return abi::EPOLLIN_ | abi::EPOLLOUT_; }

 private:
  std::string name_;
};

// fds 0..2, synthesized before the guest opens anything.
class StdioFileImpl final : public GuestFile {
 public:
  explicit StdioFileImpl(int fd);

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t Stat(struct stat* out) override;
  uint32_t ReadyEvents() const override;

 private:
  int fd_ = -1;
};

// A generated directory (no host fd): lists from the guest namespace.
class SyntheticDirFile final : public GuestFile {
 public:
  explicit SyntheticDirFile(std::string path);

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t Stat(struct stat* out) override;
  int64_t GetDents(void* buf, uint64_t len) override;
  bool IsDirectory() const override { return true; }
  std::string Path() const override { return guest_path; }

 private:
  mutable std::mutex lock_;
  std::vector<DirEntryInfo> entries_;
  int64_t index_ = 0;
  bool loaded_ = false;
};

// Implemented in sys_ipc.cpp / sys_net.cpp; declared as open types so the
// file layer can hand out descriptor slots without knowing about them.
std::shared_ptr<OpenFile> MakeSocketFile(int host_fd);
bool FileIsSocket(const std::shared_ptr<OpenFile>& file);

// Puts `file` at exactly descriptor `target` (dup2/dup3), closing whatever was
// there.  FdTable::Allocate() hands out the lowest free slot, so slots below
// `target` are claimed temporarily and released again.
int InstallFileAt(FdTable& table, int target, std::shared_ptr<OpenFile> file, uint32_t flags);

}  // namespace phx
