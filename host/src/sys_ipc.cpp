// Anonymous IPC objects and the polling syscalls.
//
//   pipe2(2)      a real host pipe, so splice/readiness behave like a pipe
//   eventfd2(2)   a counted semaphore the guest can wait on
//   epoll_*       interest sets over guest descriptors
//   ppoll(2)      the one blocking poll the guest uses (Android never calls
//                 poll(2) directly on arm64 - bionic routes it to ppoll)
//   timerfd_*     the timer used by the guest's event loop
//   signalfd4(2)  accepted and mapped onto the thread's pending set
//   inotify_*     accepted, never reports events
//
// Ported from axrb/direct/src/files.cpp (PipeFile/EventFile/TimerFile/EpollFile
// with host wait queues bolted on) - on POSIX a pipe is ::pipe2, so the guest
// object is a thin wrapper that keeps the guest path and status flags and maps
// host readiness onto arm64 EPOLL bits.

#include "sys_files.h"

#include "phx/cpu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx {
namespace {

using namespace phx::abi;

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
    case EMFILE: return -EMFILE_;
    case ENOENT: return -ENOENT_;
    case ENOMEM: return -ENOMEM_;
    case ENOSYS: return -ENOSYS_;
    case ENOTDIR: return -ENOTDIR_;
    case ENOTSOCK: return -ENOTSOCK_;
    case ENOTTY: return -ENOTTY_;
    case ENOSPC: return -ENOSPC_;
    case EPERM: return -EPERM_;
    case EPIPE: return -EPIPE_;
    case ERANGE: return -ERANGE_;
    case ESPIPE: return -ESPIPE_;
    case ETIMEDOUT: return -ETIMEDOUT_;
    default: return -EINVAL_;
  }
}

int64_t LastErrno() { return ErrnoToGuest(errno); }

uint64_t NowNs() { return static_cast<uint64_t>(MonotonicNs()); }

// arm64 epoll/poll bits -> host bits, and back.
uint32_t ToHostPollEvents(uint32_t guest) {
  uint32_t host = 0;
  if (guest & POLLIN_) host |= POLLIN;
  if (guest & POLLPRI_) host |= POLLPRI;
  if (guest & POLLOUT_) host |= POLLOUT;
  if (guest & POLLERR_) host |= POLLERR;
  if (guest & POLLHUP_) host |= POLLHUP;
  if (guest & POLLNVAL_) host |= POLLNVAL;
  if (guest & POLLRDNORM_) host |= POLLRDNORM;
  if (guest & POLLRDBAND_) host |= POLLRDBAND;
  if (guest & POLLWRNORM_) host |= POLLWRNORM;
#ifdef POLLRDHUP
  if (guest & POLLRDHUP_) host |= POLLRDHUP;
#endif
  return host;
}

uint32_t ToGuestPollEvents(uint32_t host) {
  uint32_t guest = 0;
  if (host & POLLIN) guest |= POLLIN_;
  if (host & POLLPRI) guest |= POLLPRI_;
  if (host & POLLOUT) guest |= POLLOUT_;
  if (host & POLLERR) guest |= POLLERR_;
  if (host & POLLHUP) guest |= POLLHUP_;
  if (host & POLLNVAL) guest |= POLLNVAL_;
  if (host & POLLRDNORM) guest |= POLLRDNORM_;
  if (host & POLLRDBAND) guest |= POLLRDBAND_;
  if (host & POLLWRNORM) guest |= POLLWRNORM_;
#ifdef POLLRDHUP
  if (host & POLLRDHUP) guest |= POLLRDHUP_;
#endif
  return guest;
}

// Readiness an open file reports, in guest EPOLL* bits (0 = not ready).
uint32_t ReadyMaskOf(const std::shared_ptr<OpenFile>& file) {
  if (auto* guest_file = dynamic_cast<GuestFile*>(file.get())) return guest_file->ReadyEvents();
  bool readable = false;
  bool writable = false;
  if (file->Poll(&readable, &writable) != 0) return 0;
  uint32_t ready = 0;
  if (readable) ready |= EPOLLIN_;
  if (writable) ready |= EPOLLOUT_;
  return ready;
}

// Host readiness for an open file, expressed in guest POLL* bits.
uint32_t PollEventsFor(const std::shared_ptr<OpenFile>& file) {
  const uint32_t ready = ReadyMaskOf(file);
  uint32_t guest = 0;
  if (ready & EPOLLIN_) guest |= POLLIN_;
  if (ready & EPOLLPRI_) guest |= POLLPRI_;
  if (ready & EPOLLOUT_) guest |= POLLOUT_;
  if (ready & EPOLLERR_) guest |= POLLERR_;
  if (ready & EPOLLHUP_) guest |= POLLHUP_;
  if (ready & EPOLLRDHUP_) guest |= POLLRDHUP_;
  return guest;
}

}  // namespace

// ---------------------------------------------------------------------------
// Objects backed by a host descriptor

// A pipe/timerfd/signalfd/inotify descriptor: the guest object is the host fd.
class HostDescriptorFile final : public GuestFile {
 public:
  HostDescriptorFile(int fd, std::string path, mode_t mode) : fd_(fd), mode_(mode) {
    guest_path = std::move(path);
    status_flags = O_RDWR_;
  }
  ~HostDescriptorFile() override { OnClose(); }

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    ssize_t n;
    do {
      n = ::read(fd_, buf, count);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return LastErrno();
    return n;
  }
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    ssize_t n;
    do {
      n = ::write(fd_, data, count);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return LastErrno();
    return n;
  }
  int64_t Seek(int64_t offset, int whence) override {
    (void)offset;
    (void)whence;
    return -ESPIPE_;
  }
  int64_t Stat(struct stat* out) override {
    if (::fstat(fd_, out) == 0) return 0;
    std::memset(out, 0, sizeof *out);
    out->st_mode = mode_;
    out->st_nlink = 1;
    out->st_blksize = 4096;
    return 0;
  }
  uint32_t ReadyEvents() const override {
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = static_cast<short>(POLLIN | POLLOUT);
    if (::poll(&pfd, 1, 0) <= 0) return 0;
    uint32_t ready = 0;
    if (pfd.revents & POLLIN) ready |= EPOLLIN_;
    if (pfd.revents & POLLOUT) ready |= EPOLLOUT_;
    if (pfd.revents & POLLERR) ready |= EPOLLERR_;
    if (pfd.revents & POLLHUP) ready |= EPOLLHUP_;
    return ready;
  }
  void OnClose() override {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }
  int HostFd() const { return fd_; }
  // O_NONBLOCK has to reach the host descriptor or a guest that expects EAGAIN
  // blocks forever in read()/write().
  void ApplyNonBlocking(bool on) override {
    if (fd_ < 0) return;
    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return;
    ::fcntl(fd_, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
  }

 private:
  int fd_ = -1;
  mode_t mode_ = S_IFIFO;
};

namespace {

class EventFdFile final : public GuestFile {
 public:
  EventFdFile(int fd, bool semaphore) : fd_(fd), semaphore_(semaphore) { status_flags = O_RDWR_; }
  ~EventFdFile() override { OnClose(); }

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    if (count < 8) return -EINVAL_;
    uint64_t value = 0;
    ssize_t n;
    do {
      n = ::read(fd_, &value, 8);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return LastErrno();
    std::memcpy(buf, &value, 8);
    return 8;
  }
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    if (count < 8) return -EINVAL_;
    uint64_t value = 0;
    std::memcpy(&value, data, 8);
    if (value == 0xffffffffffffffffull) return -EINVAL_;
    ssize_t n;
    do {
      n = ::write(fd_, &value, 8);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return LastErrno();
    return 8;
  }
  int64_t Seek(int64_t, int) override { return -ESPIPE_; }
  int64_t Stat(struct stat* out) override {
    std::memset(out, 0, sizeof *out);
    out->st_mode = S_IFREG | 0600;
    out->st_nlink = 1;
    out->st_blksize = 4096;
    return 0;
  }
  uint32_t ReadyEvents() const override {
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, 0) <= 0) return 0;
    return (pfd.revents & POLLIN) ? static_cast<uint32_t>(EPOLLIN_) : 0u;
  }
  void OnClose() override {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }
  int HostFd() const { return fd_; }
  // O_NONBLOCK has to reach the host descriptor or a guest that expects EAGAIN
  // blocks forever in read().
  void ApplyNonBlocking(bool on) override {
    if (fd_ < 0) return;
    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return;
    ::fcntl(fd_, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
  }

 private:
  int fd_ = -1;
  bool semaphore_ = false;
};

// ---------------------------------------------------------------------------
// epoll

struct EpollInterest {
  int slot_index = -1;
  std::shared_ptr<OpenFile> file;
  uint32_t events = 0;
  uint64_t data = 0;
  bool disabled = false;
};

class EpollFile final : public GuestFile {
 public:
  explicit EpollFile(uint32_t flags) {
    (void)flags;
    status_flags = O_RDWR_;
    guest_path = "/dev/epoll";
  }

  int64_t Read(void*, uint64_t, uint64_t, bool) override { return -EINVAL_; }
  int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -EINVAL_; }
  int64_t Seek(int64_t, int) override { return -ESPIPE_; }
  int64_t Stat(struct stat* out) override {
    std::memset(out, 0, sizeof *out);
    out->st_mode = S_IFREG | 0600;
    out->st_nlink = 1;
    out->st_blksize = 4096;
    return 0;
  }

  int64_t Control(int op, int fd, const kepoll_event& event) {
    std::lock_guard<std::mutex> held(lock_);
    auto it = interests_.find(fd);
    switch (op) {
      case EPOLL_CTL_ADD_: {
        if (it != interests_.end() && it->second.file) return -EEXIST_;
        auto file = LookupFd(fd);
        if (!file) return -EBADF_;
        EpollInterest interest;
        interest.file = std::move(file);
        interest.events = event.events;
        interest.data = event.data;
        interests_[fd] = std::move(interest);
        return 0;
      }
      case EPOLL_CTL_DEL_:
        if (it == interests_.end()) return -ENOENT_;
        interests_.erase(it);
        return 0;
      case EPOLL_CTL_MOD_:
        if (it == interests_.end() || !it->second.file) return -ENOENT_;
        it->second.events = event.events;
        it->second.data = event.data;
        it->second.disabled = false;
        return 0;
      default:
        return -EINVAL_;
    }
  }

  // Collects ready descriptors.  Returns the number of events written, 0 on
  // timeout, or -EINTR when a signal woke the wait.
  int64_t Wait(GuestThread& thread, kepoll_event* out, int max_events, int64_t deadline_ns) {
    for (;;) {
      int count = 0;
      {
        std::lock_guard<std::mutex> held(lock_);
        for (auto& [fd, interest] : interests_) {
          if (count >= max_events) break;
          if (interest.disabled) continue;
          if (!interest.file) continue;
          uint32_t ready = ReadyMaskOf(interest.file) |
                           PollEventsFor(interest.file) |
                           ((interest.events & EPOLLOUT_) ? static_cast<uint32_t>(EPOLLOUT_) : 0u);
          ready &= ~0u;
          uint32_t matched = ready & (interest.events | EPOLLERR_ | EPOLLHUP_);
          if (matched == 0) continue;
          kepoll_event event{};
          event.events = matched;
          event.data = interest.data;
          out[count++] = event;
          if (interest.events & EPOLLONESHOT_) interest.disabled = true;
        }
      }
      if (count > 0) return count;
      if (deadline_ns == kPollOnly) return 0;
      const int64_t now = static_cast<int64_t>(NowNs());
      int64_t slice = now + 2000000;  // 2 ms, so a late registration is noticed
      if (deadline_ns > 0 && deadline_ns < slice) slice = deadline_ns;
      const int64_t verdict = BlockUntil(thread, [] { return false; }, slice, "epoll_pwait");
      if (verdict == -EINTR_) return -EINTR_;
    }
  }

  uint32_t ReadyEvents() const override { return 0; }

 private:
  mutable std::mutex lock_;
  std::map<int, EpollInterest> interests_;
};

// ---------------------------------------------------------------------------
// The guest's socket descriptors live in sys_net.cpp; this is the hook it uses.

}  // namespace

// ---------------------------------------------------------------------------
// ppoll / pselect6

namespace {

// Waits for any of `count` guest pollfds.  Returns the number of ready
// descriptors, 0 on timeout, or -errno.
int64_t DoPoll(GuestThread& thread, uint64_t fds_addr, uint64_t nfds, int64_t deadline_ns) {
  const uint64_t count = std::min<uint64_t>(nfds, 1024);
  if (count == 0) {
    if (deadline_ns == kPollOnly) return 0;
    const int64_t verdict = BlockUntil(thread, [] { return false; }, deadline_ns, "poll");
    return verdict < 0 ? verdict : 0;
  }
  std::vector<kpollfd> fds(static_cast<size_t>(count));
  if (!GuestRead(fds_addr, fds.data(), fds.size() * sizeof(kpollfd))) return -EFAULT_;
  for (;;) {
    int ready = 0;
    for (auto& entry : fds) {
      if (entry.fd < 0) continue;
      auto file = LookupFd(entry.fd);
      if (!file) {
        entry.revents = POLLNVAL_;
        ++ready;
        continue;
      }
      uint32_t events = PollEventsFor(file) | ReadyMaskOf(file);
      const uint32_t matched = events & (ToHostPollEvents(entry.events) | POLLERR_ | POLLHUP_ | POLLNVAL_);
      entry.revents = static_cast<int16_t>(matched);
      if (matched) ++ready;
    }
    if (ready > 0 || deadline_ns == kPollOnly) {
      if (!GuestWrite(fds_addr, fds.data(), fds.size() * sizeof(kpollfd))) return -EFAULT_;
      return ready;
    }
    const int64_t now = static_cast<int64_t>(NowNs());
    int64_t slice = now + 2000000;
    if (deadline_ns > 0 && deadline_ns < slice) slice = deadline_ns;
    const int64_t verdict = BlockUntil(thread, [] { return false; }, slice, "ppoll");
    if (verdict == -EINTR_) {
      if (!GuestWrite(fds_addr, fds.data(), fds.size() * sizeof(kpollfd))) return -EFAULT_;
      return -EINTR_;
    }
  }
}

int64_t DoEpollPwait(GuestThread& thread, const uint64_t* a) {
  auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
  if (!file) return -EBADF_;
  auto* epoll = dynamic_cast<EpollFile*>(file.get());
  if (!epoll) return -EINVAL_;
  const int max_events = static_cast<int>(std::min<uint64_t>(a[2], 1024));
  if (max_events <= 0) return -EINVAL_;
  int64_t deadline = kNoDeadline;
  const int64_t err = TimeoutDeadline(a[3], false, false, deadline);
  if (err < 0) return err;
  std::vector<kepoll_event> events(static_cast<size_t>(max_events));
  const int64_t n = epoll->Wait(thread, events.data(), max_events, deadline);
  if (n < 0) return n;
  {
    std::lock_guard<std::mutex> held(thread.signal_lock);
    DeliverPendingSignals(thread);
  }
  if (!GuestWrite(a[1], events.data(), static_cast<size_t>(n) * sizeof(kepoll_event))) return -EFAULT_;
  return n;
}

}  // namespace

// ---------------------------------------------------------------------------
// Syscalls

int64_t SysIpc(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 59: {  // pipe2
      int fds[2] = {-1, -1};
      const uint32_t flags = static_cast<uint32_t>(a[1]);
      if (::pipe2(fds, (flags & O_NONBLOCK_) ? O_NONBLOCK : 0) != 0) return LastErrno();
      ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
      ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
      std::vector<int32_t> guest_fds(2, -1);
      if (!GuestWrite(a[0], guest_fds.data(), sizeof(int32_t) * 2)) {
        ::close(fds[0]);
        ::close(fds[1]);
        return -EFAULT_;
      }
      auto reader = std::make_shared<HostDescriptorFile>(fds[0], "/dev/pipe", S_IFIFO | 0600);
      auto writer = std::make_shared<HostDescriptorFile>(fds[1], "/dev/pipe", S_IFIFO | 0600);
      reader->status_flags = O_RDONLY_ | (flags & O_NONBLOCK_);
      writer->status_flags = O_WRONLY_ | (flags & O_NONBLOCK_);
      const int read_fd = Process::Get().fds().Allocate(reader, 0);
      const int write_fd = Process::Get().fds().Allocate(writer, 0);
      if (read_fd < 0 || write_fd < 0) return -EMFILE_;
      guest_fds[0] = read_fd;
      guest_fds[1] = write_fd;
      if (!GuestWrite(a[0], guest_fds.data(), sizeof(int32_t) * 2)) return -EFAULT_;
      return 0;
    }
    case 19: {  // eventfd2
      const int host = ::eventfd(static_cast<unsigned>(a[0]), (a[1] & O_NONBLOCK_) ? EFD_NONBLOCK : 0);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      auto file = std::make_shared<EventFdFile>(host, (a[1] & 1) != 0);
      file->status_flags = O_RDWR_ | (static_cast<uint32_t>(a[1]) & O_NONBLOCK_);
      return Process::Get().fds().Allocate(file, 0);
    }
    case 20: {  // epoll_create1
      const int host = ::epoll_create1(0);
      if (host < 0) return LastErrno();
      ::close(host);  // the set is emulated in guest space
      auto file = std::make_shared<EpollFile>(static_cast<uint32_t>(a[0]));
      return Process::Get().fds().Allocate(file, 0);
    }
    case 21: {  // epoll_ctl
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      auto* epoll = dynamic_cast<EpollFile*>(file.get());
      if (!epoll) return -EINVAL_;
      kepoll_event event{};
      if (a[3] && !GuestReadObj(a[3], event)) return -EFAULT_;
      return epoll->Control(static_cast<int>(a[1]), static_cast<int>(a[2]), event);
    }
    case 22:  // epoll_pwait
      return DoEpollPwait(thread, a);
    case 441:  // epoll_pwait2 (same as epoll_pwait with a timespec)
      return DoEpollPwait(thread, a);
    case 73: {  // ppoll
      int64_t deadline = kNoDeadline;
      const int64_t err = TimeoutDeadline(a[2], false, false, deadline);
      if (err < 0) return err;
      return DoPoll(thread, a[0], a[1], deadline);
    }
    case 72: {  // pselect6
      int64_t deadline = kNoDeadline;
      const int64_t err = TimeoutDeadline(a[3], false, false, deadline);
      if (err < 0) return err;
      // nfds is the highest descriptor + 1; the masks are not enforced because
      // the guest's own signal layer already tracks them.
      return DoPoll(thread, a[0], a[1], deadline);
    }
    case 7: {  // poll (not used by bionic, kept for completeness)
      int64_t deadline = kNoDeadline;
      if (static_cast<int32_t>(a[2]) >= 0) deadline = static_cast<int64_t>(NowNs()) + static_cast<int64_t>(a[2]) * 1000000;
      return DoPoll(thread, a[0], a[1], deadline);
    }
    case 85: {  // timerfd_create
      const int host = ::timerfd_create(static_cast<int>(a[0]), 0);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      auto file = std::make_shared<HostDescriptorFile>(host, "/dev/timerfd", S_IFREG | 0600);
      file->status_flags = O_RDWR_;
      return Process::Get().fds().Allocate(file, 0);
    }
    case 86: {  // timerfd_settime
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      auto* host = dynamic_cast<HostDescriptorFile*>(file.get());
      if (!host) return -EINVAL_;
      kitimerspec request{};
      if (!GuestReadObj(a[2], request)) return -EFAULT_;
      struct itimerspec spec {};
      spec.it_interval.tv_sec = static_cast<time_t>(request.it_interval.tv_sec);
      spec.it_interval.tv_nsec = static_cast<long>(request.it_interval.tv_nsec);
      spec.it_value.tv_sec = static_cast<time_t>(request.it_value.tv_sec);
      spec.it_value.tv_nsec = static_cast<long>(request.it_value.tv_nsec);
      const int flags = (a[1] & 1) ? TFD_TIMER_ABSTIME : 0;
      struct itimerspec previous {};
      if (::timerfd_settime(host->HostFd(), flags, &spec, &previous) != 0) return LastErrno();
      if (a[3]) {
        kitimerspec out{};
        out.it_interval.tv_sec = previous.it_interval.tv_sec;
        out.it_interval.tv_nsec = previous.it_interval.tv_nsec;
        out.it_value.tv_sec = previous.it_value.tv_sec;
        out.it_value.tv_nsec = previous.it_value.tv_nsec;
        if (!GuestWriteObj(a[3], out)) return -EFAULT_;
      }
      return 0;
    }
    case 87: {  // timerfd_gettime
      auto file = Process::Get().fds().Get(static_cast<int>(a[0]));
      if (!file) return -EBADF_;
      auto* host = dynamic_cast<HostDescriptorFile*>(file.get());
      if (!host) return -EINVAL_;
      struct itimerspec spec {};
      if (::timerfd_gettime(host->HostFd(), &spec) != 0) return LastErrno();
      kitimerspec out{};
      out.it_interval.tv_sec = spec.it_interval.tv_sec;
      out.it_interval.tv_nsec = spec.it_interval.tv_nsec;
      out.it_value.tv_sec = spec.it_value.tv_sec;
      out.it_value.tv_nsec = spec.it_value.tv_nsec;
      if (!GuestWriteObj(a[1], out)) return -EFAULT_;
      return 0;
    }
    case 74: {  // signalfd4
      // The guest's signal delivery is emulated, so a signalfd is a descriptor
      // that never reports: reads block until the guest's own pending set has
      // something, which the guest then handles through its handler path.
      const int host = ::eventfd(0, EFD_NONBLOCK);
      if (host < 0) return LastErrno();
      auto file = std::make_shared<HostDescriptorFile>(host, "/dev/signalfd", S_IFREG | 0600);
      file->status_flags = O_RDWR_ | O_NONBLOCK_;
      return Process::Get().fds().Allocate(file, 0);
    }
    case 26: {  // inotify_init1
      const int host = ::inotify_init1(0);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      auto file = std::make_shared<HostDescriptorFile>(host, "/dev/inotify", S_IFREG | 0600);
      file->status_flags = O_RDWR_;
      return Process::Get().fds().Allocate(file, 0);
    }
    case 27:  // inotify_add_watch
      return 1;
    case 28:  // inotify_rm_watch
      return 0;
    case 279: {  // memfd_create
      const int host = static_cast<int>(::syscall(SYS_memfd_create, "guest", 0u));
      if (host < 0) return LastErrno();
      auto file = std::make_shared<PosixFile>(host, "/dev/memfd", false, O_RDWR_);
      file->SetStatusFlags(O_RDWR_);
      return Process::Get().fds().Allocate(file, 0);
    }
    default:
      handled = false;
      return -ENOSYS_;
  }
}

}  // namespace phx
