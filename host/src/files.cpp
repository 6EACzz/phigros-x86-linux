// Open files, descriptors and the guest file syscalls.
//
// Every guest file descriptor names one OpenFile (see include/phx/runtime.h).
// There are four kinds of them:
//
//   * a real file on the host (pread/pwrite, fstat, poll);
//   * a synthetic file the sysroot layer generates (/proc/self/maps, ...);
//   * a device node (/dev/null, /dev/zero, /dev/urandom);
//   * an anonymous object (pipe, socketpair, eventfd, epoll set) - those live
//     in sys_ipc.cpp / sys_net.cpp, this file only routes descriptors to them.
//
// Ported from axrb/direct/src/files.cpp (Win32 handles, SetFilePointerEx-based
// positional reads, BCryptGenRandom for the random device, a hand-written pipe
// buffer) to POSIX: files are plain fds, the random device is getrandom(2), and
// positional I/O is pread/pwrite.  The guest-visible half - descriptor numbers,
// *at() path resolution, dirent records, the fcntl/ioctl surface - is the same.

#include "sys_files.h"

#include "sys_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx {
namespace {

using namespace phx::abi;

// ---------------------------------------------------------------------------
// errno and flag translation

int64_t ErrnoToGuest(int code) {
  switch (code) {
    case EACCES: return -EACCES_;
    case EAGAIN: return -EAGAIN_;
    case EBADF: return -EBADF_;
    case EBUSY: return -EBUSY_;
    case EEXIST: return -EEXIST_;
    case EFAULT: return -EFAULT_;
    case EFBIG: return -EFBIG_;
    case EINTR: return -EINTR_;
    case EINVAL: return -EINVAL_;
    case EIO: return -EIO_;
    case EISDIR: return -EISDIR_;
    case ELOOP: return -ELOOP_;
    case EMFILE: return -EMFILE_;
    case ENAMETOOLONG: return -ENAMETOOLONG_;
    case ENFILE: return -ENFILE_;
    case ENOENT: return -ENOENT_;
    case ENOMEM: return -ENOMEM_;
    case ENOSPC: return -ENOSPC_;
    case ENOSYS: return -ENOSYS_;
    case ENOTDIR: return -ENOTDIR_;
    case ENOTEMPTY: return -ENOTEMPTY_;
    case ENOTSOCK: return -ENOTSOCK_;
    case ENOTTY: return -ENOTTY_;
    case EOVERFLOW: return -EOVERFLOW_;
    case EPERM: return -EPERM_;
    case EPIPE: return -EPIPE_;
    case EROFS: return -EROFS_;
    case ESPIPE: return -ESPIPE_;
    case ETIMEDOUT: return -ETIMEDOUT_;
    case EXDEV: return -EXDEV_;
    case EOPNOTSUPP: return -EOPNOTSUPP_;
    case ENOBUFS: return -ENOBUFS_;
    default: return -EINVAL_;
  }
}

int64_t LastErrno() { return ErrnoToGuest(errno); }

constexpr int kMaxFd = 65536;
// FdEntry::flags holds close-on-exec as bit 0, the way fcntl(F_GETFD) reports
// it; the open flags live on the OpenFile itself.
constexpr uint32_t kFdCloexec = 1;

// fds 0..2 exist before the guest opens anything; they are synthesized once so
// fcntl(F_GETFL) and the file position stay consistent across all users.
std::mutex& StdioLock() {
  static std::mutex lock;
  return lock;
}
std::shared_ptr<OpenFile> g_stdio[3];

// Guest open flags -> host open flags.  The two ABIs agree on every bit used
// here, but the map is spelled out so a future divergence cannot slip through.
int HostOpenFlags(uint32_t flags) {
  int host = 0;
  switch (flags & O_ACCMODE_) {
    case O_WRONLY_: host = O_WRONLY; break;
    case O_RDWR_: host = O_RDWR; break;
    default: host = O_RDONLY; break;
  }
  if (flags & O_CREAT_) host |= O_CREAT;
  if (flags & O_EXCL_) host |= O_EXCL;
  if (flags & O_NOCTTY_) host |= O_NOCTTY;
  if (flags & O_TRUNC_) host |= O_TRUNC;
  if (flags & O_APPEND_) host |= O_APPEND;
  if (flags & O_NONBLOCK_) host |= O_NONBLOCK;
  if (flags & O_DSYNC_) host |= O_DSYNC;
  if (flags & O_DIRECTORY_) host |= O_DIRECTORY;
  if (flags & O_NOFOLLOW_) host |= O_NOFOLLOW;
  if (flags & O_CLOEXEC_) host |= O_CLOEXEC;
#ifdef O_PATH
  if (flags & O_PATH_) host |= O_PATH;
#endif
  return host;
}

uint64_t NowNs() { return static_cast<uint64_t>(MonotonicNs()); }

// The status flags a descriptor reports through fcntl(F_GETFL): the access
// mode plus the flags that can be changed after open.
uint32_t DerivableStatusFlags(uint32_t open_flags) {
  return open_flags & (O_ACCMODE_ | O_APPEND_ | O_NONBLOCK_ | O_DIRECT_ | O_DSYNC_);
}

}  // namespace

// ---------------------------------------------------------------------------
// GuestFile: the extra state the public OpenFile interface has no room for.

uint32_t FileStatusFlags(const std::shared_ptr<OpenFile>& file) {
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  return guest ? guest->StatusFlags() : O_RDONLY_;
}

void SetFileStatusFlags(const std::shared_ptr<OpenFile>& file, uint32_t flags) {
  if (auto* guest = dynamic_cast<GuestFile*>(file.get())) guest->SetStatusFlags(flags);
}

const std::string& FileGuestPath(const std::shared_ptr<OpenFile>& file) {
  static const std::string empty;
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  return guest ? guest->guest_path : empty;
}

void SetFileGuestPath(const std::shared_ptr<OpenFile>& file, const std::string& path) {
  if (auto* guest = dynamic_cast<GuestFile*>(file.get())) guest->guest_path = path;
}

bool FileNonBlocking(const std::shared_ptr<OpenFile>& file) {
  return (FileStatusFlags(file) & O_NONBLOCK_) != 0;
}

int64_t FileGetDents(const std::shared_ptr<OpenFile>& file, void* buf, uint64_t len) {
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  if (!guest) return -ENOTDIR_;
  return guest->GetDents(buf, len);
}

int64_t FileTruncate(const std::shared_ptr<OpenFile>& file, uint64_t length) {
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  if (!guest) return -EINVAL_;
  return guest->Truncate(length);
}

int64_t FileReadyMask(const std::shared_ptr<OpenFile>& file) {
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  if (guest) return guest->ReadyEvents();
  bool readable = false;
  bool writable = false;
  if (file->Poll(&readable, &writable) != 0) return 0;
  return (readable ? EPOLLIN_ : 0) | (writable ? EPOLLOUT_ : 0);
}

void CloseGuestFile(const std::shared_ptr<OpenFile>& file) {
  auto* guest = dynamic_cast<GuestFile*>(file.get());
  if (guest) guest->OnClose();
}

// ---------------------------------------------------------------------------
// FdTable

// Linux always hands out the lowest free descriptor, and dup2/dup3 rely on
// that: they fill the slots below their target so the next allocation lands
// exactly where the caller asked.  So scan from 3 every time.
int FdTable::Allocate(std::shared_ptr<OpenFile> file, uint32_t flags) {
  if (!file) return -EBADF_;
  std::lock_guard<std::mutex> held(lock_);
  for (int fd = 3; fd < kMaxFd; ++fd) {
    if (entries_.find(fd) != entries_.end()) continue;
    FdEntry entry;
    entry.file = std::move(file);
    entry.flags = flags;
    entry.used = true;
    entries_[fd] = std::move(entry);
    next_ = fd + 1;
    return fd;
  }
  return -EMFILE_;
}

std::shared_ptr<OpenFile> FdTable::Get(int fd) const {
  std::lock_guard<std::mutex> held(lock_);
  auto it = entries_.find(fd);
  return it == entries_.end() ? nullptr : it->second.file;
}

bool FdTable::Close(int fd) {
  std::shared_ptr<OpenFile> file;
  {
    std::lock_guard<std::mutex> held(lock_);
    auto it = entries_.find(fd);
    if (it == entries_.end()) return false;
    file = it->second.file;
    entries_.erase(it);
  }
  CloseGuestFile(file);
  return true;
}

int FdTable::Dup(int fd, int min_fd) {
  std::lock_guard<std::mutex> held(lock_);
  auto it = entries_.find(fd);
  if (it == entries_.end()) return -EBADF_;
  if (min_fd < 3) min_fd = 3;  // 0..2 are the guest's stdio
  for (int candidate = min_fd; candidate < kMaxFd; ++candidate) {
    if (entries_.find(candidate) != entries_.end()) continue;
    FdEntry entry = it->second;
    entry.flags &= ~static_cast<uint32_t>(kFdCloexec);
    entries_[candidate] = std::move(entry);
    return candidate;
  }
  return -EMFILE_;
}

int32_t FdTable::GetFlags(int fd) const {
  std::lock_guard<std::mutex> held(lock_);
  auto it = entries_.find(fd);
  return it == entries_.end() ? -EBADF_ : static_cast<int32_t>(it->second.flags);
}

bool FdTable::SetFlags(int fd, uint32_t flags) {
  std::lock_guard<std::mutex> held(lock_);
  auto it = entries_.find(fd);
  if (it == entries_.end()) return false;
  it->second.flags = flags;
  return true;
}

std::vector<int> FdTable::OpenFds() const {
  std::lock_guard<std::mutex> held(lock_);
  std::vector<int> out;
  for (auto& entry : entries_) out.push_back(entry.first);
  return out;
}

// ---------------------------------------------------------------------------
// Synthesized stdio

std::shared_ptr<OpenFile> StdioFile(int fd) {
  if (fd < 0 || fd > 2) return nullptr;
  std::lock_guard<std::mutex> held(StdioLock());
  if (!g_stdio[fd]) g_stdio[fd] = std::make_shared<StdioFileImpl>(fd);
  return g_stdio[fd];
}

namespace {

// Stand-in used to occupy a descriptor slot while dup2/dup3 walks up to its
// target; it is never visible to the guest.
class PlaceholderFile final : public GuestFile {
 public:
  int64_t Read(void*, uint64_t, uint64_t, bool) override { return -EBADF_; }
  int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -EBADF_; }
  int64_t Seek(int64_t, int) override { return -EBADF_; }
  int64_t Stat(struct stat* out) override {
    std::memset(out, 0, sizeof *out);
    return -EBADF_;
  }
};

std::mutex& g_sync_lock = *new std::mutex();

}  // namespace

int InstallFileAt(FdTable& table, int target, std::shared_ptr<OpenFile> file, uint32_t flags) {
  if (!file) return -EBADF_;
  if (target < 3 || target >= kMaxFd) return -EBADF_;
  table.Close(target);
  // Fill every free slot below the target so the next hand-out lands exactly
  // there; FdTable::Allocate() always picks the lowest free descriptor.
  std::vector<int> fillers;
  std::vector<std::shared_ptr<OpenFile>> occupied;
  for (int fd = 3; fd < target; ++fd) {
    if (table.Get(fd)) {
      occupied.push_back(table.Get(fd));
      continue;
    }
    const int placed = table.Allocate(std::make_shared<PlaceholderFile>(), 0);
    if (placed != fd) {
      for (int filler : fillers) table.Close(filler);
      if (placed >= 0) table.Close(placed);
      return placed < 0 ? placed : -EMFILE_;
    }
    fillers.push_back(placed);
  }
  const int final_fd = table.Allocate(file, flags);
  for (int filler : fillers) table.Close(filler);
  if (final_fd < 0) return final_fd;
  if (final_fd != target) {
    table.Close(final_fd);
    return -EMFILE_;
  }
  return target;
}

std::shared_ptr<OpenFile> LookupFd(int fd) {
  auto file = Process::Get().fds().Get(fd);
  if (file) return file;
  return StdioFile(fd);
}

// ---------------------------------------------------------------------------
// Real host file

PosixFile::PosixFile(int fd, std::string path, bool directory, uint32_t status)
    : fd_(fd), directory_(directory) {
  guest_path = std::move(path);
  status_flags = status;
}
PosixFile::~PosixFile() { OnClose(); }

int64_t PosixFile::Read(void* buf, uint64_t count, uint64_t offset, bool positioned) {
  if (directory_) return -EISDIR_;
  if (count == 0) return 0;
  if (positioned) {
    ssize_t n;
    do {
      n = ::pread(fd_, buf, count, static_cast<off_t>(offset));
    } while (n < 0 && errno == EINTR);
    return n < 0 ? LastErrno() : static_cast<int64_t>(n);
  }
  std::lock_guard<std::mutex> held(lock_);
  // The guest position lives in position_, not in the host fd's own offset:
  // Seek() only updates position_.  Reading with ::read would therefore ignore
  // every guest lseek and hand Unity zero-filled buffer tails (it re-reads the
  // same bytes over and over and then hits EOF).  pread at position_ keeps the
  // two in sync without needing the fd offset at all.
  ssize_t n;
  do {
    n = ::pread(fd_, buf, count, static_cast<off_t>(position_));
  } while (n < 0 && errno == EINTR);
  if (n < 0) return LastErrno();
  position_ += static_cast<uint64_t>(n);
  return n;
}

int64_t PosixFile::Write(const void* data, uint64_t count, uint64_t offset, bool positioned) {
  if (directory_) return -EISDIR_;
  if (count == 0) return 0;
  if (positioned) {
    ssize_t n;
    do {
      n = ::pwrite(fd_, data, count, static_cast<off_t>(offset));
    } while (n < 0 && errno == EINTR);
    return n < 0 ? LastErrno() : static_cast<int64_t>(n);
  }
  std::lock_guard<std::mutex> held(lock_);
  // Same reasoning as Read above: the guest position is position_, so pwrite.
  ssize_t n;
  do {
    n = ::pwrite(fd_, data, count, static_cast<off_t>(position_));
  } while (n < 0 && errno == EINTR);
  if (n < 0) return LastErrno();
  position_ += static_cast<uint64_t>(n);
  return n;
}

int64_t PosixFile::Seek(int64_t offset, int whence) {
  std::lock_guard<std::mutex> held(lock_);
  off_t base = 0;
  switch (whence) {
    case 0: base = 0; break;
    case 1: base = static_cast<off_t>(position_); break;
    case 2: {
      struct stat st {};
      if (::fstat(fd_, &st) != 0) return LastErrno();
      base = st.st_size;
      break;
    }
    case 3: {  // SEEK_DATA: this filesystem view reports no holes
      struct stat st {};
      if (::fstat(fd_, &st) != 0) return LastErrno();
      if (offset >= st.st_size) return -ENXIO_;
      position_ = static_cast<uint64_t>(offset);
      return offset;
    }
    case 4: {  // SEEK_HOLE: the whole file is data, so the hole is EOF
      struct stat st {};
      if (::fstat(fd_, &st) != 0) return LastErrno();
      if (offset > st.st_size) return -ENXIO_;
      position_ = static_cast<uint64_t>(st.st_size);
      return st.st_size;
    }
    default: return -EINVAL_;
  }
  const int64_t target = static_cast<int64_t>(base) + offset;
  if (target < 0) return -EINVAL_;
  position_ = static_cast<uint64_t>(target);
  return target;
}

int64_t PosixFile::Stat(struct stat* out) {
  if (::fstat(fd_, out) != 0) return LastErrno();
  return 0;
}

int64_t PosixFile::Ioctl(uint64_t request, uint64_t arg) {
  switch (request) {
    case TCGETS_:
    case TIOCGWINSZ_:
    case FIONREAD_:
    case FIONBIO_:
    case FIOCLEX_:
    case FIONCLEX_:
      return 0;
    default: return -ENOTTY_;
  }
}

int64_t PosixFile::Poll(bool* readable, bool* writable) {
  *readable = false;
  *writable = false;
  struct pollfd pfd {};
  pfd.fd = fd_;
  pfd.events = static_cast<short>(POLLIN | POLLOUT);
  if (::poll(&pfd, 1, 0) <= 0) return 0;
  *readable = (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
  *writable = (pfd.revents & POLLOUT) != 0;
  return 0;
}

uint32_t PosixFile::ReadyEvents() const {
  if (fd_ < 0) return 0;
  struct pollfd pfd {};
  pfd.fd = fd_;
  pfd.events = static_cast<short>(POLLIN | POLLOUT | POLLRDHUP);
  if (::poll(&pfd, 1, 0) <= 0) return 0;
  uint32_t ready = 0;
  if (pfd.revents & POLLIN) ready |= EPOLLIN_;
  if (pfd.revents & POLLOUT) ready |= EPOLLOUT_;
  if (pfd.revents & POLLERR) ready |= EPOLLERR_;
  if (pfd.revents & POLLHUP) ready |= EPOLLHUP_;
#ifdef POLLRDHUP
  if (pfd.revents & POLLRDHUP) ready |= EPOLLRDHUP_;
#endif
  return ready;
}

int64_t PosixFile::GetDents(void* buf, uint64_t len) {
  if (!directory_) return -ENOTDIR_;
  {
    std::lock_guard<std::mutex> held(dents_lock_);
    if (!dents_loaded_) {
      ResolvedPath resolved;
      if (ResolvePath(guest_path, true, resolved) != 0) return -ENOENT_;
      if (ReadGuestDirectory(guest_path, resolved, dents_) != 0) return -ENOTDIR_;
      dents_loaded_ = true;
      dents_index_ = 0;
    }
  }
  std::lock_guard<std::mutex> held(dents_lock_);
  // "." and ".." come first, as on a real filesystem.
  const std::string self = ".";
  const std::string parent = "..";
  auto at = [&](int64_t index, std::string& name, uint8_t& type, uint64_t& ino) {
    if (index == 0) {
      name = self;
      type = DT_DIR_;
      ino = InodeForGuestPath(guest_path);
      return true;
    }
    if (index == 1) {
      name = parent;
      type = DT_DIR_;
      ino = InodeForGuestPath(ParentGuestPath(guest_path));
      return true;
    }
    const int64_t rest = index - 2;
    if (rest < 0 || rest >= static_cast<int64_t>(dents_.size())) return false;
    const DirEntryInfo& entry = dents_[rest];
    name = entry.name;
    type = entry.type;
    ino = entry.ino;
    return true;
  };
  return EmitDirents(static_cast<uint8_t*>(buf), len, dents_index_, at);
}

int64_t PosixFile::Truncate(uint64_t length) {
  if (directory_) return -EISDIR_;
  if (::ftruncate(fd_, static_cast<off_t>(length)) != 0) return LastErrno();
  return 0;
}

void PosixFile::OnClose() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

// ---------------------------------------------------------------------------
// Synthetic content

MemoryFile::MemoryFile(std::string content, uint64_t ino)
    : content_(std::move(content)), ino_(ino) {
  status_flags = O_RDONLY_;
}

MemoryFile::MemoryFile(std::string content) : content_(std::move(content)), ino_(1) {
  status_flags = O_RDONLY_;
}

int64_t MemoryFile::Write(const void*, uint64_t, uint64_t, bool) { return -EBADF_; }

int64_t MemoryFile::Stat(struct stat* out) {
  std::memset(out, 0, sizeof *out);
  out->st_mode = S_IFREG | 0444;
  out->st_nlink = 1;
  out->st_size = static_cast<off_t>(content_.size());
  out->st_blksize = 4096;
  out->st_blocks = static_cast<blkcnt_t>((content_.size() + 511) / 512);
  out->st_ino = static_cast<ino_t>(ino_);
  out->st_dev = 3;
  const time_t now = ::time(nullptr);
  out->st_atime = now;
  out->st_mtime = now;
  out->st_ctime = now;
  return 0;
}

int64_t MemoryFile::Read(void* buf, uint64_t count, uint64_t offset, bool positioned) {
  if (std::getenv("PHX_DBG_MEMF")) {
    std::fprintf(stderr, "[memf] this=%p path=%s read count=%llu off=%llu positioned=%d pos=%llu size=%zu\n",
                 (void*)this, guest_path.c_str(), (unsigned long long)count,
                 (unsigned long long)offset, (int)positioned,
                 (unsigned long long)position_, content_.size());
  }
  // Regular-file semantics: pread(2) is allowed and must not disturb the file
  // position.  Returning ESPIPE here made every serialized asset that Unity
  // preads out of an APK look truncated ("corrupted", "Mismatched
  // serialization"), while the same file read through the staged tree worked.
  if (positioned) return ReadAt(buf, count, offset);
  if (position_ >= content_.size()) return 0;
  const uint64_t n = std::min<uint64_t>(count, content_.size() - position_);
  std::memcpy(buf, content_.data() + position_, n);
  position_ += n;
  return static_cast<int64_t>(n);
}

int64_t MemoryFile::ReadAt(void* buf, uint64_t count, uint64_t offset) {
  if (offset >= content_.size()) return 0;
  const uint64_t n = std::min<uint64_t>(count, content_.size() - offset);
  std::memcpy(buf, content_.data() + offset, n);
  return static_cast<int64_t>(n);
}

int64_t MemoryFile::Seek(int64_t offset, int whence) {
  if (std::getenv("PHX_DBG_MEMF")) {
    std::fprintf(stderr, "[memf] this=%p path=%s seek off=%lld whence=%d pos_before=%llu\n",
                 (void*)this, guest_path.c_str(), (long long)offset, whence,
                 (unsigned long long)position_);
  }
  int64_t base = 0;
  switch (whence) {
    case 0: base = 0; break;
    case 1: base = static_cast<int64_t>(position_); break;
    case 2: base = static_cast<int64_t>(content_.size()); break;
    default: return -EINVAL_;
  }
  const int64_t target = base + offset;
  if (target < 0) return -EINVAL_;
  position_ = static_cast<uint64_t>(target);
  return target;
}

// ---------------------------------------------------------------------------
// Devices

DeviceFile::DeviceFile(std::string name, std::string path) : name_(std::move(name)) {
  guest_path = std::move(path);
  status_flags = O_RDWR_;
}

int64_t DeviceFile::Write(const void*, uint64_t count, uint64_t, bool) {
  // /dev/null swallows writes, /dev/zero and the random devices refuse them.
  if (name_ == "null" || name_ == "full") return static_cast<int64_t>(count);
  return -EINVAL_;
}

int64_t DeviceFile::Seek(int64_t, int) { return 0; }

int64_t DeviceFile::Stat(struct stat* out) {
  std::memset(out, 0, sizeof *out);
  out->st_mode = S_IFCHR | 0666;
  out->st_nlink = 1;
  out->st_blksize = 4096;
  if (name_ == "null") out->st_rdev = 0x0103;
  else if (name_ == "zero") out->st_rdev = 0x0105;
  else if (name_ == "full") out->st_rdev = 0x0107;
  else if (name_ == "random") out->st_rdev = 0x0108;
  else out->st_rdev = 0x0109;
  return 0;
}

int64_t DeviceFile::Read(void* buf, uint64_t count, uint64_t offset, bool positioned) {
  (void)offset;
  (void)positioned;
  if (count == 0) return 0;
  if (name_ == "null" || name_ == "full") return 0;
  if (name_ == "zero") {
    std::memset(buf, 0, count);
    return static_cast<int64_t>(count);
  }
  uint8_t* out = static_cast<uint8_t*>(buf);
  uint64_t left = count;
  while (left > 0) {
    const ssize_t n = ::getrandom(out, left, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return LastErrno();
    }
    out += n;
    left -= static_cast<uint64_t>(n);
  }
  return static_cast<int64_t>(count);
}

int64_t DeviceFile::Ioctl(uint64_t request, uint64_t arg) {
  switch (request) {
    case FIONBIO_:
    case FIOCLEX_:
    case FIONCLEX_:
      return 0;
    default: return -ENOTTY_;
  }
}

// ---------------------------------------------------------------------------
// Synthesized stdio

StdioFileImpl::StdioFileImpl(int fd) : fd_(fd) {
  status_flags = fd == 0 ? O_RDONLY_ : O_RDWR_;
  guest_path = fd == 0 ? "/dev/stdin" : (fd == 1 ? "/dev/stdout" : "/dev/stderr");
}

int64_t StdioFileImpl::Read(void* buf, uint64_t count, uint64_t offset, bool positioned) {
  (void)offset;
  (void)positioned;
  ssize_t n;
  do {
    n = ::read(fd_, buf, count);
  } while (n < 0 && errno == EINTR);
  if (n < 0) return LastErrno();
  return n;
}

int64_t StdioFileImpl::Write(const void* data, uint64_t count, uint64_t offset, bool positioned) {
  (void)offset;
  (void)positioned;
  ssize_t n;
  do {
    n = ::write(fd_, data, count);
  } while (n < 0 && errno == EINTR);
  if (n < 0) return LastErrno();
  return n;
}

int64_t StdioFileImpl::Seek(int64_t offset, int whence) {
  (void)offset;
  (void)whence;
  return -ESPIPE_;
}

int64_t StdioFileImpl::Stat(struct stat* out) {
  if (::fstat(fd_, out) == 0) return 0;
  // A closed or redirected stdio still exists as far as the guest is concerned.
  std::memset(out, 0, sizeof *out);
  out->st_mode = S_IFCHR | 0620;
  out->st_rdev = (fd_ == 0) ? 0x0500 : 0x0501;
  out->st_blksize = 1024;
  return 0;
}

uint32_t StdioFileImpl::ReadyEvents() const {
  struct pollfd pfd {};
  pfd.fd = fd_;
  pfd.events = static_cast<short>(POLLIN | POLLOUT);
  if (::poll(&pfd, 1, 0) <= 0) return 0;
  uint32_t ready = 0;
  if (pfd.revents & POLLIN) ready |= EPOLLIN_;
  if (pfd.revents & POLLOUT) ready |= EPOLLOUT_;
  if (pfd.revents & (POLLHUP | POLLERR)) ready |= EPOLLHUP_;
  return ready;
}

// ---------------------------------------------------------------------------
// Generated directories

SyntheticDirFile::SyntheticDirFile(std::string path) {
  guest_path = std::move(path);
  status_flags = O_RDONLY_;
}

int64_t SyntheticDirFile::Read(void* buf, uint64_t count, uint64_t offset, bool positioned) {
  (void)buf;
  (void)count;
  (void)offset;
  (void)positioned;
  return -EISDIR_;
}

int64_t SyntheticDirFile::Write(const void* data, uint64_t count, uint64_t offset, bool positioned) {
  (void)data;
  (void)count;
  (void)offset;
  (void)positioned;
  return -EISDIR_;
}

int64_t SyntheticDirFile::Seek(int64_t offset, int whence) {
  (void)offset;
  (void)whence;
  return -EISDIR_;
}

int64_t SyntheticDirFile::Stat(struct stat* out) {
  std::memset(out, 0, sizeof *out);
  out->st_mode = S_IFDIR | 0555;
  out->st_nlink = 2;
  out->st_ino = static_cast<ino_t>(InodeForGuestPath(guest_path));
  out->st_blksize = 4096;
  return 0;
}

int64_t SyntheticDirFile::GetDents(void* buf, uint64_t len) {
  std::lock_guard<std::mutex> held(lock_);
  if (!loaded_) {
    ResolvedPath resolved;
    if (ResolvePath(guest_path, true, resolved) != 0) return -ENOENT_;
    if (ReadGuestDirectory(guest_path, resolved, entries_) != 0) return -ENOTDIR_;
    loaded_ = true;
    index_ = 0;
  }
  auto at = [&](int64_t index, std::string& name, uint8_t& type, uint64_t& ino) {
    if (index == 0) {
      name = ".";
      type = DT_DIR_;
      ino = InodeForGuestPath(guest_path);
      return true;
    }
    if (index == 1) {
      name = "..";
      type = DT_DIR_;
      ino = InodeForGuestPath(ParentGuestPath(guest_path));
      return true;
    }
    const int64_t rest = index - 2;
    if (rest < 0 || rest >= static_cast<int64_t>(entries_.size())) return false;
    name = entries_[rest].name;
    type = entries_[rest].type;
    ino = entries_[rest].ino;
    return true;
  };
  return EmitDirents(static_cast<uint8_t*>(buf), len, index_, at);
}

// ---------------------------------------------------------------------------
// Path handling

namespace {

// The guest path an *at() call refers to: absolute paths pass through,
// AT_FDCWD uses the guest cwd, and a directory descriptor uses its own path.
int64_t ResolveRelative(GuestThread& thread, int dirfd, const std::string& path, std::string& out,
                        bool allow_empty) {
  if (path.empty()) {
    if (!allow_empty) return -ENOENT_;
    return GuestPathOfFd(dirfd, out);
  }
  // URI-style paths ("jar:file://...!/assets/...", "file:///...") must reach
  // the sysroot resolver untouched: normalising them would collapse "//" and
  // turn the scheme into a directory component.  Unity sometimes hands them
  // over with a leading slash ("/jar:file:///..."), which is why the scheme is
  // detected after the slashes rather than at offset 0.
  {
    const size_t first = path.find_first_not_of('/');
    const std::string tail = first == std::string::npos ? std::string() : path.substr(first);
    if (tail.rfind("jar:file:", 0) == 0 || tail.rfind("file:", 0) == 0) {
      out = tail;
      return 0;
    }
  }
  if (path[0] == '/') {
    out = NormalizeGuestPath("/", path);
    return 0;
  }
  std::string base;
  if (dirfd == AT_FDCWD_) {
    base = "/";
    const char* cwd = std::getenv("PHX_GUEST_CWD");
    if (cwd && *cwd) base = cwd;
  } else {
    const int64_t err = GuestPathOfFd(dirfd, base);
    if (err != 0) return err;
  }
  out = NormalizeGuestPath(base, path);
  return 0;
}

}  // namespace

int64_t ResolveAtPath(GuestThread& thread, int dirfd, uint64_t path_addr, std::string& out, bool allow_empty) {
  std::string raw;
  if (!GuestReadString(path_addr, raw)) return -EFAULT_;
  return ResolveRelative(thread, dirfd, raw, out, allow_empty);
}

int64_t GuestPathOfFd(int fd, std::string& out) {
  auto file = LookupFd(fd);
  if (!file) return -EBADF_;
  const std::string& path = FileGuestPath(file);
  if (path.empty()) return -ENOTDIR_;
  out = path;
  return 0;
}

// ---------------------------------------------------------------------------
// Open

std::shared_ptr<OpenFile> MakeGuestFile(const std::string& guest_path, const ResolvedPath& resolved,
                                        uint32_t flags) {
  switch (resolved.kind) {
    case ResolvedPath::Kind::Host: {
      int host_flags = HostOpenFlags(flags);
      const bool directory = resolved.is_dir;
      if (directory && (flags & O_ACCMODE_) != O_RDONLY_) return nullptr;
      if (directory) host_flags &= ~O_CREAT;
      int fd = ::open(resolved.host.c_str(), host_flags, 0666);
      if (fd < 0 && directory && (flags & O_RDONLY_) == O_RDONLY_) {
        // open(O_RDONLY) on a directory works everywhere, but keep the path
        // when a host quirk says otherwise.
        fd = ::open(resolved.host.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      }
      if (fd < 0) return nullptr;
      return std::make_shared<PosixFile>(fd, guest_path, directory, DerivableStatusFlags(flags));
    }
    case ResolvedPath::Kind::Synthetic: {
      std::string content;
      if (resolved.reader) content = resolved.reader();
      auto file = std::make_shared<MemoryFile>(std::move(content), InodeForGuestPath(guest_path));
      file->guest_path = guest_path;
      file->status_flags = O_RDONLY_;
      return file;
    }
    case ResolvedPath::Kind::Device: {
      auto file = std::make_shared<DeviceFile>(resolved.device, guest_path);
      file->status_flags = (flags & O_ACCMODE_) | (flags & O_NONBLOCK_);
      return file;
    }
    case ResolvedPath::Kind::SyntheticDir:
    case ResolvedPath::Kind::Symlink:
    case ResolvedPath::Kind::None:
    default:
      return nullptr;
  }
}

int64_t OpenGuestPath(const std::string& path, uint32_t flags, uint32_t mode,
                      std::shared_ptr<OpenFile>& out) {
  (void)mode;
  if (getenv("PHX_TRACE_OPEN")) fprintf(stderr, "[open] %s\n", path.c_str());
  ResolvedPath resolved;
  const bool follow = (flags & O_NOFOLLOW_) == 0;
  const int64_t err = ResolvePath(path, follow, resolved);
  if (err == 0) {
    switch (resolved.kind) {
      case ResolvedPath::Kind::None:
        return -ENOENT_;
      case ResolvedPath::Kind::SyntheticDir:
        // A generated directory is readable but has no host fd; give it a
        // directory object that lists from the guest namespace.
        if ((flags & O_ACCMODE_) != O_RDONLY_) return -EISDIR_;
        {
          auto file = std::make_shared<SyntheticDirFile>(path);
          file->guest_path = path;
          file->status_flags = O_RDONLY_;
          out = std::move(file);
          return 0;
        }
      case ResolvedPath::Kind::Symlink:
        return -ELOOP_;
      default:
        break;
    }
    if (resolved.read_only && (flags & O_ACCMODE_) != O_RDONLY_ && !(flags & O_PATH_)) return -EROFS_;
    auto file = MakeGuestFile(path, resolved, flags);
    if (!file) return errno ? LastErrno() : -EACCES_;
    out = std::move(file);
    return 0;
  }
  if (err != -ENOENT_) return err;

  // Creating a new file: only inside a writable tree, and only as a plain file.
  if (!(flags & O_CREAT_)) return -ENOENT_;
  std::string host;
  {
    ResolvedPath parent;
    const std::string dir = ParentGuestPath(path);
    const int64_t parent_err = ResolvePath(dir, true, parent);
    if (parent_err != 0) return parent_err;
    if (parent.kind != ResolvedPath::Kind::Host || parent.read_only) return -EROFS_;
    host = parent.host + "/" + BaseGuestPath(path);
  }
  const int fd = ::open(host.c_str(), HostOpenFlags(flags) | O_CLOEXEC, 0666);
  if (fd < 0) return LastErrno();
  out = std::make_shared<PosixFile>(fd, path, false, DerivableStatusFlags(flags));
  return 0;
}

// ---------------------------------------------------------------------------
// Directory and namespace mutation

int64_t RemoveGuestPath(const std::string& path, bool directory) {
  ResolvedPath resolved;
  int64_t err = ResolvePath(path, false, resolved);
  if (err != 0) return err;
  if (resolved.kind != ResolvedPath::Kind::Host) return -EROFS_;
  if (resolved.read_only) return -EROFS_;
  if (resolved.is_dir != directory) return directory ? -ENOTDIR_ : -EISDIR_;
  const int rc = directory ? ::rmdir(resolved.host.c_str()) : ::unlink(resolved.host.c_str());
  return rc == 0 ? 0 : LastErrno();
}

int64_t MakeGuestDir(const std::string& path, uint32_t mode) {
  ResolvedPath existing;
  if (ResolvePath(path, false, existing) == 0 && existing.kind != ResolvedPath::Kind::None) {
    return -EEXIST_;
  }
  ResolvedPath parent;
  const std::string dir = ParentGuestPath(path);
  const int64_t err = ResolvePath(dir, true, parent);
  if (err != 0) return err;
  if (parent.kind != ResolvedPath::Kind::Host || parent.read_only) return -EROFS_;
  const std::string host = parent.host + "/" + BaseGuestPath(path);
  if (::mkdir(host.c_str(), mode & 07777) != 0) return LastErrno();
  return 0;
}

int64_t RenameGuestPath(const std::string& from, const std::string& to, uint32_t flags) {
  (void)flags;
  ResolvedPath source;
  ResolvedPath target_parent;
  const int64_t err = ResolvePath(from, false, source);
  if (err != 0) return err;
  if (source.kind != ResolvedPath::Kind::Host) return -EROFS_;
  if (source.read_only) return -EROFS_;
  const int64_t parent_err = ResolvePath(ParentGuestPath(to), true, target_parent);
  if (parent_err != 0) return parent_err;
  if (target_parent.kind != ResolvedPath::Kind::Host || target_parent.read_only) return -EROFS_;
  const std::string dest = target_parent.host + "/" + BaseGuestPath(to);
  if (::rename(source.host.c_str(), dest.c_str()) != 0) return LastErrno();
  return 0;
}

int64_t AccessGuestPath(const std::string& path, uint32_t mode) {
  ResolvedPath resolved;
  const int64_t err = ResolvePath(path, true, resolved);
  if (err != 0) return err;
  if (resolved.kind == ResolvedPath::Kind::None) return -ENOENT_;
  if (resolved.read_only && (mode & 2)) return -EROFS_;  // W_OK
  // Existence is all a sandboxed guest can be told: the host's own ids decide
  // the rest, and the guest runs with the host user's permissions.
  return 0;
}

// ---------------------------------------------------------------------------
// Syscalls

namespace {

int64_t SysOpenAt(GuestThread& thread, const uint64_t* a) {
  std::string path;
  const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path,
                                    (a[3] & AT_EMPTY_PATH_) != 0);
  if (err != 0) return err;
  std::shared_ptr<OpenFile> file;
  const int64_t open_err = OpenGuestPath(path, static_cast<uint32_t>(a[2]), static_cast<uint32_t>(a[3]), file);
  if (open_err != 0) return open_err;
  const uint32_t entry_flags = (a[2] & O_CLOEXEC_) ? kFdCloexec : 0u;
  return Process::Get().fds().Allocate(std::move(file), entry_flags);
}

int64_t WriteToFile(const std::shared_ptr<OpenFile>& file, const void* data, uint64_t count) {
  const uint64_t position = 0;
  const bool positioned = false;
  int64_t written = 0;
  auto* bytes = static_cast<const uint8_t*>(data);
  while (static_cast<uint64_t>(written) < count) {
    const int64_t n = file->Write(bytes + written, count - static_cast<uint64_t>(written), position + written,
                                  positioned);
    if (n == -EINTR_) continue;
    if (n < 0) return written > 0 ? written : n;
    if (n == 0) break;
    written += n;
  }
  return written;
}

int64_t ReadFromFile(const std::shared_ptr<OpenFile>& file, void* data, uint64_t count) {
  // A single read, exactly like the kernel: pipes, sockets and character
  // devices return what is available rather than waiting for the whole request.
  for (;;) {
    const int64_t n = file->Read(data, count, 0, false);
    if (n == -EINTR_) continue;
    return n;
  }
}

int64_t SysReadv(GuestThread& thread, const uint64_t* a, bool pread) {
  auto file = LookupFd(static_cast<int>(a[0]));
  if (!file) return -EBADF_;
  std::vector<kiovec> vectors(static_cast<size_t>(std::min<uint64_t>(a[2], 1024)));
  if (!vectors.empty() && !GuestRead(a[1], vectors.data(), vectors.size() * sizeof(kiovec))) return -EFAULT_;
  int64_t total = 0;
  uint64_t base = pread ? a[3] : 0;
  for (auto& vector : vectors) {
    if (vector.len == 0) continue;
    std::vector<uint8_t> buffer(static_cast<size_t>(vector.len));
    const int64_t n = file->Read(buffer.data(), vector.len, base + static_cast<uint64_t>(total), pread);
    if (n < 0) {
      if (total > 0) break;
      return n;
    }
    if (!GuestWrite(vector.base, buffer.data(), static_cast<size_t>(n))) return -EFAULT_;
    total += n;
    if (static_cast<uint64_t>(n) < vector.len) break;
  }
  return total;
}

int64_t SysWritev(GuestThread& thread, const uint64_t* a, bool pwrite) {
  (void)thread;
  auto file = LookupFd(static_cast<int>(a[0]));
  if (!file) return -EBADF_;
  std::vector<kiovec> vectors(static_cast<size_t>(std::min<uint64_t>(a[2], 1024)));
  if (!vectors.empty() && !GuestRead(a[1], vectors.data(), vectors.size() * sizeof(kiovec))) return -EFAULT_;
  int64_t total = 0;
  const uint64_t base = pwrite ? a[3] : 0;
  for (auto& vector : vectors) {
    if (vector.len == 0) continue;
    std::vector<uint8_t> buffer(static_cast<size_t>(vector.len));
    if (!GuestRead(vector.base, buffer.data(), buffer.size())) return -EFAULT_;
    const int64_t n = file->Write(buffer.data(), buffer.size(), base + static_cast<uint64_t>(total), pwrite);
    if (n < 0) {
      if (total > 0) break;
      return n;
    }
    total += n;
    if (static_cast<uint64_t>(n) < vector.len) break;
  }
  return total;
}

int64_t SysGetdents64(GuestThread& thread, const uint64_t* a) {
  (void)thread;
  auto file = LookupFd(static_cast<int>(a[0]));
  if (!file) return -EBADF_;
  const uint64_t len = a[2];
  if (len == 0) return -EINVAL_;
  std::vector<uint8_t> buffer(static_cast<size_t>(len));
  const int64_t n = FileGetDents(file, buffer.data(), len);
  if (n < 0) return n;
  if (!GuestWrite(a[1], buffer.data(), static_cast<size_t>(n))) return -EFAULT_;
  return n;
}

int64_t SysFcntl(GuestThread& thread, const uint64_t* a) {
  (void)thread;
  const int fd = static_cast<int>(a[0]);
  const int cmd = static_cast<int>(a[1]);
  auto file = LookupFd(fd);
  if (!file) return -EBADF_;
  switch (cmd) {
    case F_DUPFD_:
    case F_DUPFD_CLOEXEC_: {
      // FdTable::Dup copies the shared_ptr and the per-descriptor flags.
      const int new_fd = Process::Get().fds().Dup(fd, static_cast<int>(a[2]));
      if (new_fd < 0) return new_fd;
      Process::Get().fds().SetFlags(new_fd, cmd == F_DUPFD_CLOEXEC_ ? 1u : 0u);
      return new_fd;
    }
    case F_GETFD: {
      const int32_t entry_flags = Process::Get().fds().GetFlags(fd);
      return entry_flags;  // -EBADF_ when the descriptor only exists as stdio
    }
    case F_SETFD:
      Process::Get().fds().SetFlags(fd, static_cast<uint32_t>(a[2]));
      return 0;
    case F_GETFL:
      return static_cast<int64_t>(FileStatusFlags(file));
    case F_SETFL: {
      const uint32_t keep = FileStatusFlags(file) & ~(O_APPEND_ | O_NONBLOCK_ | O_DSYNC_ | O_DIRECT_);
      const uint32_t next = keep | (static_cast<uint32_t>(a[2]) & (O_APPEND_ | O_NONBLOCK_ | O_DSYNC_ | O_DIRECT_));
      SetFileStatusFlags(file, next);
      return 0;
    }
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
      // No guest file is ever locked by another guest process; report "unlocked".
      if (cmd == F_GETLK) {
        kflock lock{};
        if (!GuestRead(a[2], &lock, sizeof lock)) return -EFAULT_;
        lock.l_type = 2;  // F_UNLCK
        GuestWrite(a[2], &lock, sizeof lock);
      }
      return 0;
    case F_GETOWN:
      return 0;
    case F_SETOWN:
      return 0;
    case F_GETPIPE_SZ_:
      return 65536;
    case F_SETPIPE_SZ_:
      return 65536;
    case F_SETLEASE_:
    case F_GETLEASE_:
      return -EINVAL_;
    default:
      return -EINVAL_;
  }
}

int64_t SysIoctl(GuestThread& thread, const uint64_t* a) {
  (void)thread;
  auto file = LookupFd(static_cast<int>(a[0]));
  if (!file) return -EBADF_;
  const uint64_t request = a[1];
  const uint64_t arg = a[2];
  switch (request) {
    case FIONBIO_: {
      uint32_t value = 0;
      if (!GuestRead(arg, &value, sizeof value)) return -EFAULT_;
      const uint32_t flags = FileStatusFlags(file);
      SetFileStatusFlags(file, value ? (flags | O_NONBLOCK_) : (flags & ~O_NONBLOCK_));
      return 0;
    }
    case FIOCLEX_: {
      if (Process::Get().fds().GetFlags(static_cast<int>(a[0])) >= 0)
        Process::Get().fds().SetFlags(static_cast<int>(a[0]), 1);
      return 0;
    }
    case FIONCLEX_: {
      if (Process::Get().fds().GetFlags(static_cast<int>(a[0])) >= 0)
        Process::Get().fds().SetFlags(static_cast<int>(a[0]), 0);
      return 0;
    }
    case FIONREAD_: {
      struct stat st {};
      if (file->Stat(&st) == 0 && S_ISREG(st.st_mode)) {
        const int64_t position = file->Seek(0, 1);
        const uint32_t available = static_cast<uint32_t>(std::max<int64_t>(0, st.st_size - position));
        if (!GuestWrite(arg, &available, sizeof available)) return -EFAULT_;
        return 0;
      }
      const uint32_t zero = 0;
      if (!GuestWrite(arg, &zero, sizeof zero)) return -EFAULT_;
      return 0;
    }
    case TIOCGWINSZ_: {
      // 80x24, the size every non-tty consumer assumes.
      struct {
        uint16_t rows, cols, xpixel, ypixel;
      } size {24, 80, 0, 0};
      if (!GuestWrite(arg, &size, sizeof size)) return -EFAULT_;
      return 0;
    }
    case TCGETS_: {
      // A neutral termios: the guest only checks whether the call succeeds.
      struct {
        uint32_t iflag, oflag, cflag, lflag;
        uint8_t line;
        uint8_t cc[19];
      } termios {};
      termios.cflag = 0xbf;
      termios.cc[6] = 1;   // VMIN
      termios.cc[5] = 0;   // VTIME
      if (!GuestWrite(arg, &termios, sizeof termios)) return -EFAULT_;
      return 0;
    }
    default: {
      int64_t rc = file->Ioctl(request, arg);
      if (rc == 0) return 0;
      return rc;
    }
  }
}

}  // namespace

int64_t SysFiles(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 56:  // openat
      return SysOpenAt(thread, a);
    case 57:  // close
      return Process::Get().fds().Close(static_cast<int>(a[0])) ? 0 : -EBADF_;
    case 62: {  // lseek
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      return file->Seek(static_cast<int64_t>(a[1]), static_cast<int>(a[2]));
    }
    case 63: {  // read
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      const uint64_t count = a[2];
      if (count == 0) return 0;
      std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(count, 1u << 20)));
      const int64_t n = ReadFromFile(file, buffer.data(), buffer.size());
      if (n < 0) return n;
      if (!GuestWrite(a[1], buffer.data(), static_cast<size_t>(n))) return -EFAULT_;
      return n;
    }
    case 64: {  // write
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      const uint64_t count = a[2];
      if (count == 0) return 0;
      std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(count, 1u << 20)));
      if (!GuestRead(a[1], buffer.data(), buffer.size())) return -EFAULT_;
      return file->Write(buffer.data(), buffer.size(), 0, false);
    }
    case 65:  // readv
      return SysReadv(thread, a, false);
    case 66:  // writev
      return SysWritev(thread, a, false);
    case 67:  // pread64
    case 69: {  // preadv
      if (nr == 69) return SysReadv(thread, a, true);
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      const uint64_t count = a[2];
      std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(count, 1u << 20)));
      const int64_t n = file->Read(buffer.data(), buffer.size(), a[3], true);
      if (n < 0) return n;
      if (!GuestWrite(a[1], buffer.data(), static_cast<size_t>(n))) return -EFAULT_;
      return n;
    }
    case 68:  // pwrite64
    case 70: {  // pwritev
      if (nr == 70) return SysWritev(thread, a, true);
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      const uint64_t count = a[2];
      std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(count, 1u << 20)));
      if (!GuestRead(a[1], buffer.data(), buffer.size())) return -EFAULT_;
      return file->Write(buffer.data(), buffer.size(), a[3], true);
    }
    case 45:  // truncate
    case 46: {  // ftruncate
      if (nr == 45) {
        std::string path;
        const int64_t err = ResolveAtPath(thread, AT_FDCWD_, a[0], path);
        if (err != 0) return err;
        std::shared_ptr<OpenFile> file;
        const int64_t open_err = OpenGuestPath(path, O_WRONLY_, 0, file);
        if (open_err != 0) return open_err;
        return FileTruncate(file, a[1]);
      }
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      return FileTruncate(file, a[1]);
    }
    case 61:  // getdents64
      return SysGetdents64(thread, a);
    case 78: {  // readlinkat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      std::string target;
      const int64_t link_err = ReadGuestLink(path, target);
      if (link_err != 0) return link_err;
      const uint64_t cap = a[3];
      const uint64_t n = std::min<uint64_t>(cap, target.size());
      if (!GuestWrite(a[2], target.data(), static_cast<size_t>(n))) return -EFAULT_;
      return static_cast<int64_t>(n);
    }
    case 79: {  // newfstatat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path, (a[3] & AT_EMPTY_PATH_) != 0);
      if (err != 0) return err;
      struct stat st {};
      const bool follow = (a[3] & AT_SYMLINK_NOFOLLOW_) == 0;
      const int64_t stat_err = StatGuestPath(path, follow, &st);
      if (stat_err != 0) return stat_err;
      kstat out{};
      StatToKstat(st, out);
      if (!GuestWriteObj(a[2], out)) return -EFAULT_;
      return 0;
    }
    case 80: {  // fstat
      auto file = LookupFd(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      struct stat st {};
      const int64_t stat_err = file->Stat(&st);
      if (stat_err != 0) return stat_err;
      // Guest identity is the path, not the host inode.
      const std::string& path = FileGuestPath(file);
      if (!path.empty()) {
        st.st_ino = static_cast<ino_t>(InodeForGuestPath(path));
        st.st_dev = 3;
      }
      kstat out{};
      StatToKstat(st, out);
      if (!GuestWriteObj(a[1], out)) return -EFAULT_;
      return 0;
    }
    case 43: {  // statfs
      std::string path;
      const int64_t err = ResolveAtPath(thread, AT_FDCWD_, a[0], path);
      if (err != 0) return err;
      kstatfs out{};
      const int64_t fs_err = StatfsGuestPath(path, &out);
      if (fs_err != 0) return fs_err;
      if (!GuestWriteObj(a[1], out)) return -EFAULT_;
      return 0;
    }
    case 44: {  // fstatfs
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      kstatfs out{};
      const std::string& path = FileGuestPath(file);
      if (!path.empty() && StatfsGuestPath(path, &out) != 0) {
        std::memset(&out, 0, sizeof out);
        out.f_type = 0x01021994;  // TMPFS_MAGIC
        out.f_bsize = 4096;
        out.f_frsize = 4096;
        out.f_namelen = 255;
      }
      if (!GuestWriteObj(a[1], out)) return -EFAULT_;
      return 0;
    }
    case 52: {  // fchmod
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      const std::string& path = FileGuestPath(file);
      if (path.empty()) return 0;
      ResolvedPath resolved;
      const int64_t err = ResolvePath(path, true, resolved);
      if (err != 0) return err;
      if (resolved.kind != ResolvedPath::Kind::Host) return -EROFS_;
      return ::chmod(resolved.host.c_str(), static_cast<mode_t>(a[1])) == 0 ? 0 : LastErrno();
    }
    case 53: {  // fchmodat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      ResolvedPath resolved;
      const int64_t rerr = ResolvePath(path, true, resolved);
      if (rerr != 0) return rerr;
      if (resolved.kind != ResolvedPath::Kind::Host) return -EROFS_;
      return ::chmod(resolved.host.c_str(), static_cast<mode_t>(a[2])) == 0 ? 0 : LastErrno();
    }
    case 54:  // fchownat (ignored: the sandbox has one identity)
      return 0;
    case 55:  // fchown
      return 0;
    case 29:  // ioctl
      return SysIoctl(thread, a);
    case 25:  // fcntl
      return SysFcntl(thread, a);
    case 23: {  // dup
      const int fd = static_cast<int>(a[0]);
      if (!LookupFd(fd)) return -EBADF_;
      return Process::Get().fds().Dup(fd, 0);
    }
    case 24: {  // dup3
      const int fd = static_cast<int>(a[0]);
      const int target = static_cast<int>(a[1]);
      if (fd == target) return -EINVAL_;
      auto file = LookupFd(fd);
      if (!file) return -EBADF_;
      return InstallFileAt(Process::Get().fds(), target, file, (a[2] & O_CLOEXEC_) ? kFdCloexec : 0u);
    }
    case 34: {  // mkdirat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      return MakeGuestDir(path, static_cast<uint32_t>(a[2]));
    }
    case 35: {  // unlinkat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      return RemoveGuestPath(path, (a[2] & AT_REMOVEDIR_) != 0);
    }
    case 38: {  // renameat
      std::string from;
      std::string to;
      int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], from);
      if (err != 0) return err;
      err = ResolveAtPath(thread, static_cast<int>(a[2]), a[3], to);
      if (err != 0) return err;
      return RenameGuestPath(from, to, 0);
    }
    case 276: {  // renameat2
      std::string from2;
      std::string to2;
      int64_t rerr = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], from2);
      if (rerr != 0) return rerr;
      rerr = ResolveAtPath(thread, static_cast<int>(a[2]), a[3], to2);
      if (rerr != 0) return rerr;
      return RenameGuestPath(from2, to2, static_cast<uint32_t>(a[4]));
    }
    case 36: {  // symlinkat
      std::string target;
      std::string link;
      if (!GuestReadString(a[0], target)) return -EFAULT_;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[1]), a[2], link);
      if (err != 0) return err;
      // Only guest-internal links are representable: record the target.
      (void)target;
      (void)link;
      return -EPERM_;
    }
    case 48: {  // faccessat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      return AccessGuestPath(path, static_cast<uint32_t>(a[2]));
    }
    case 17: {  // getcwd
      std::string cwd = "/";
      const char* env = std::getenv("PHX_GUEST_CWD");
      if (env && *env) cwd = env;
      if (a[1] < cwd.size() + 1) return -ERANGE_;
      if (!GuestWrite(a[0], cwd.c_str(), cwd.size() + 1)) return -EFAULT_;
      return static_cast<int64_t>(cwd.size() + 1);
    }
    case 49:  // chdir
    case 50: {  // fchdir
      std::string path;
      if (nr == 49) {
        const int64_t err = ResolveAtPath(thread, AT_FDCWD_, a[0], path);
        if (err != 0) return err;
      } else {
        const int64_t err = GuestPathOfFd(static_cast<int>(a[0]), path);
        if (err != 0) return err;
      }
      ResolvedPath resolved;
      const int64_t err = ResolvePath(path, true, resolved);
      if (err != 0) return err;
      if (!resolved.is_dir) return -ENOTDIR_;
      ::setenv("PHX_GUEST_CWD", path.c_str(), 1);
      return 0;
    }
    case 82:  // fsync
    case 83:  // fdatasync
    case 81:  // sync
    case 84:  // sync_file_range
      return 0;
    case 88: {  // utimensat
      std::string path;
      const int64_t err = ResolveAtPath(thread, static_cast<int>(a[0]), a[1], path);
      if (err != 0) return err;
      ResolvedPath resolved;
      if (ResolvePath(path, (a[3] & AT_SYMLINK_NOFOLLOW_) == 0, resolved) != 0) return -ENOENT_;
      if (resolved.kind != ResolvedPath::Kind::Host || resolved.read_only) return -EROFS_;
      ktimespec times[2] = {};
      if (a[2]) {
        if (!GuestRead(a[2], times, sizeof times)) return -EFAULT_;
      }
      struct timespec host_times[2] = {};
      for (int i = 0; i < 2; ++i) {
        host_times[i].tv_sec = times[i].tv_sec;
        host_times[i].tv_nsec = times[i].tv_nsec;
      }
      const int flags = a[2] ? 0 : UTIME_NOW;
      (void)flags;
      if (a[2] == 0) {
        host_times[0].tv_nsec = UTIME_NOW;
        host_times[1].tv_nsec = UTIME_NOW;
      }
      if (::utimensat(AT_FDCWD, resolved.host.c_str(), host_times, 0) != 0) return LastErrno();
      return 0;
    }
    default:
      handled = false;
      return -ENOSYS_;
  }
}

}  // namespace phx
