// The socket layer.
//
// Guest sockets are host sockets: both are Linux, and arm64 and x86_64 agree on
// the sockaddr layouts for the families Android uses (AF_UNIX, AF_INET,
// AF_INET6, AF_NETLINK), on `struct msghdr` once the 32-bit pad is filled in,
// and on the SOL_SOCKET option numbers.  So each descriptor is a thin wrapper
// that keeps the guest's status flags, maps readiness to arm64 EPOLL bits, and
// translates the two structures where the kernel ABI differs:
//
//   * recvfrom/accept/getpeername write a socklen_t, and the guest's is 32-bit;
//   * AF_UNIX sockets on arm64 use the same path layout, but the sun_path is
//     not NUL-terminated for abstract sockets, so lengths matter.
//
// Anything the game does not need (netlink dumps, packet sockets) still works
// where the host allows it; the bindings are unprivileged either way.

#include "sys_files.h"

#include "phx/cpu.h"

#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx {
namespace {

using namespace phx::abi;

int64_t NetErrno(int code) {
  switch (code) {
    case EACCES: return -EACCES_;
    case EADDRINUSE: return -EADDRINUSE_;
    case EADDRNOTAVAIL: return -EADDRNOTAVAIL_;
    case EAFNOSUPPORT: return -EAFNOSUPPORT_;
    case EAGAIN: return -EAGAIN_;
    case EBADF: return -EBADF_;
    case ECONNABORTED: return -ECONNABORTED_;
    case ECONNREFUSED: return -ECONNREFUSED_;
    case ECONNRESET: return -ECONNRESET_;
    case EDESTADDRREQ: return -EDESTADDRREQ_;
    case EFAULT: return -EFAULT_;
    case EINPROGRESS: return -EINPROGRESS_;
    case EINTR: return -EINTR_;
    case EINVAL: return -EINVAL_;
    case EISCONN: return -EISCONN_;
    case EMFILE: return -EMFILE_;
    case EMSGSIZE: return -EMSGSIZE_;
    case ENETUNREACH: return -ENETUNREACH_;
    case ENOBUFS: return -ENOBUFS_;
    case ENOMEM: return -ENOMEM_;
    case ENOPROTOOPT: return -ENOPROTOOPT_;
    case ENOTCONN: return -ENOTCONN_;
    case ENOTSOCK: return -ENOTSOCK_;
    case EOPNOTSUPP: return -EOPNOTSUPP_;
    case EPIPE: return -EPIPE_;
    case EPROTONOSUPPORT: return -EPROTONOSUPPORT_;
    case ETIMEDOUT: return -ETIMEDOUT_;
    default: return -EINVAL_;
  }
}

int64_t LastErrno() { return NetErrno(errno); }

uint32_t ToGuestEvents(short host) {
  uint32_t guest = 0;
  if (host & POLLIN) guest |= EPOLLIN_;
  if (host & POLLPRI) guest |= EPOLLPRI_;
  if (host & POLLOUT) guest |= EPOLLOUT_;
  if (host & POLLERR) guest |= EPOLLERR_;
  if (host & POLLHUP) guest |= EPOLLHUP_;
  if (host & POLLRDNORM) guest |= EPOLLRDNORM_;
  if (host & POLLWRNORM) guest |= EPOLLWRNORM_;
#ifdef POLLRDHUP
  if (host & POLLRDHUP) guest |= EPOLLRDHUP_;
#endif
  return guest;
}

// A guest descriptor that is a host socket.
class SocketFile final : public GuestFile {
 public:
  SocketFile(int fd, int domain, int type) : fd_(fd), domain_(domain), type_(type) {
    guest_path = "/dev/socket";
    status_flags = O_RDWR_;
  }
  ~SocketFile() override { OnClose(); }

  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    ssize_t n;
    do {
      n = ::recv(fd_, buf, count, 0);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? LastErrno() : static_cast<int64_t>(n);
  }
  int64_t Write(const void* data, uint64_t count, uint64_t offset, bool positioned) override {
    (void)offset;
    (void)positioned;
    ssize_t n;
    do {
      n = ::send(fd_, data, count, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? LastErrno() : static_cast<int64_t>(n);
  }
  int64_t Seek(int64_t, int) override { return -ESPIPE_; }
  // O_NONBLOCK has to reach the host descriptor or a guest that expects EAGAIN
  // blocks forever in recv()/send().
  void ApplyNonBlocking(bool on) override {
    if (fd_ < 0) return;
    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return;
    ::fcntl(fd_, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
  }
  int64_t Stat(struct stat* out) override {
    struct stat host {};
    if (::fstat(fd_, &host) == 0) {
      *out = host;
      return 0;
    }
    std::memset(out, 0, sizeof *out);
    out->st_mode = S_IFSOCK | 0777;
    out->st_nlink = 1;
    out->st_blksize = 4096;
    return 0;
  }
  int64_t Poll(bool* readable, bool* writable) override {
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN | POLLOUT;
    if (::poll(&pfd, 1, 0) < 0) return LastErrno();
    *readable = (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
    *writable = (pfd.revents & POLLOUT) != 0;
    return 0;
  }
  uint32_t ReadyEvents() const override {
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN | POLLOUT;
    if (::poll(&pfd, 1, 0) <= 0) return 0;
    return ToGuestEvents(pfd.revents);
  }
  void OnClose() override {
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
  }
  int HostFd() const { return fd_; }
  int Domain() const { return domain_; }
  int Type() const { return type_; }

 private:
  int fd_ = -1;
  int domain_ = AF_UNIX;
  int type_ = SOCK_STREAM;
};

}  // namespace

std::shared_ptr<OpenFile> MakeSocketFile(int host_fd) {
  return std::make_shared<SocketFile>(host_fd, AF_UNIX, SOCK_STREAM);
}

bool FileIsSocket(const std::shared_ptr<OpenFile>& file) {
  return dynamic_cast<SocketFile*>(file.get()) != nullptr;
}

namespace {

SocketFile* AsSocket(const std::shared_ptr<OpenFile>& file) {
  return dynamic_cast<SocketFile*>(file.get());
}

// Opt-in tracing for the socket layer (PHX_TRACE_NET=1).  Diagnostics for a hang
// in a background HTTP thread are otherwise invisible: the guest does not log
// its own socket calls, so a request that never completes leaves no trace at
// all.  Only addresses and flags are printed, never payload.
bool TraceSockets() {
  static const bool on = std::getenv("PHX_TRACE_NET") != nullptr;
  return on;
}

// Copies a guest sockaddr into host form.  The two are byte-identical for the
// families we care about; the length is clamped to what the guest claims so a
// truncated address cannot make the host read past it.
int64_t ReadSockaddr(GuestThread& thread, uint64_t addr, uint64_t len, struct sockaddr_storage& out,
                     socklen_t& out_len) {
  if (addr == 0) {
    out_len = 0;
    return 0;
  }
  if (len > sizeof out) return -EINVAL_;
  std::memset(&out, 0, sizeof out);
  if (!GuestRead(addr, &out, static_cast<size_t>(len))) return -EFAULT_;
  out_len = static_cast<socklen_t>(len);
  return 0;
}

// Writes a host sockaddr back to the guest, with the arm64 32-bit length.
int64_t WriteSockaddr(uint64_t addr, uint64_t len_addr, const struct sockaddr_storage& in,
                      socklen_t len) {
  if (addr) {
    const uint64_t copy = std::min<uint64_t>(len, sizeof in);
    if (!GuestWrite(addr, &in, static_cast<size_t>(copy))) return -EFAULT_;
  }
  if (len_addr) {
    uint32_t guest_len = static_cast<uint32_t>(len);
    if (!GuestWriteObj(len_addr, guest_len)) return -EFAULT_;
  }
  return 0;
}

// struct msghdr, arm64 layout: the long list is the same as the host's but the
// pointer fields are 64-bit on both, so a straight copy works provided the
// iovec and control lengths are validated.
int64_t ReadMsgHdr(uint64_t addr, struct msghdr& out) {
  out = {};
  kmsghdr guest{};
  if (!GuestReadObj(addr, guest)) return -EFAULT_;
  if (guest.msg_iov) {
    if (guest.msg_iovlen > 1024) return -EINVAL_;
    std::vector<kiovec> vec(static_cast<size_t>(guest.msg_iovlen));
    if (!GuestRead(guest.msg_iov, vec.data(), vec.size() * sizeof(kiovec))) return -EFAULT_;
    out.msg_iovlen = vec.size();
    out.msg_iov = reinterpret_cast<struct iovec*>(vec.data());
  }
  out.msg_name = reinterpret_cast<void*>(guest.msg_name);
  out.msg_namelen = guest.msg_namelen;
  out.msg_control = reinterpret_cast<void*>(guest.msg_control);
  out.msg_controllen = static_cast<size_t>(guest.msg_controllen);
  return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// Syscalls

int64_t SysNet(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 198: {  // socket
      const int domain = static_cast<int>(a[0]);
      // Only the low four bits are the socket type; SOCK_NONBLOCK and
      // SOCK_CLOEXEC ride in the same argument and MUST NOT be masked away.
      // Masking them was a real bug: the host descriptor came back blocking, so
      // a guest that asked for a non-blocking socket and polls for EAGAIN
      // instead blocked forever, and its request hung with no error anywhere.
      const int type = static_cast<int>(a[1]) & 0xf;
      const uint32_t extra = static_cast<uint32_t>(a[1]) & ~(0xfu);
      const int protocol = static_cast<int>(a[2]);
      // Android asks for a few socket types the host kernel may not have
      // (SOCK_SEQPACKET on AF_UNIX is fine, netlink dump sockets are not), so a
      // failure is reported rather than guessed at.
      const int host = ::socket(domain, type, protocol);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      auto file = std::make_shared<SocketFile>(host, domain, type);
      file->status_flags = O_RDWR_;
      // Honour SOCK_NONBLOCK (and SOCK_CLOEXEC, already applied above) so the
      // descriptor the guest gets behaves like the one it asked for.
      if (extra & SOCK_NONBLOCK_) {
        file->SetStatusFlags(O_RDWR_ | O_NONBLOCK_);
      }
      if (TraceSockets()) {
        std::fprintf(stderr, "[phx] net: socket(domain=%d type=%d proto=%d) guest_flags=0x%x nonblock=%d\n",
                     domain, type, protocol, static_cast<unsigned>(a[1]),
                     (extra & SOCK_NONBLOCK_) ? 1 : 0);
      }
      return Process::Get().fds().Allocate(file, 0);
    }
    case 199: {  // socketpair
      const int domain = static_cast<int>(a[0]);
      const int type = static_cast<int>(a[1]) & 0xf;
      const uint32_t extra = static_cast<uint32_t>(a[1]) & ~(0xfu);
      const int protocol = static_cast<int>(a[2]);
      int hosts[2] = {-1, -1};
      if (::socketpair(domain, type, protocol, hosts) != 0) return LastErrno();
      ::fcntl(hosts[0], F_SETFD, FD_CLOEXEC);
      ::fcntl(hosts[1], F_SETFD, FD_CLOEXEC);
      int32_t guest[2] = {-1, -1};
      auto first = std::make_shared<SocketFile>(hosts[0], domain, type);
      auto second = std::make_shared<SocketFile>(hosts[1], domain, type);
      // Same SOCK_NONBLOCK handling as socket(): without it a non-blocking
      // socketpair stays blocking and its readers hang instead of seeing EAGAIN.
      if (extra & SOCK_NONBLOCK_) {
        first->SetStatusFlags(O_RDWR_ | O_NONBLOCK_);
        second->SetStatusFlags(O_RDWR_ | O_NONBLOCK_);
      }
      const int fd0 = Process::Get().fds().Allocate(first, 0);
      const int fd1 = Process::Get().fds().Allocate(second, 0);
      if (fd0 < 0 || fd1 < 0) return -EMFILE_;
      guest[0] = fd0;
      guest[1] = fd1;
      if (!GuestWrite(a[3], guest, sizeof guest)) return -EFAULT_;
      return 0;
    }
    case 200: {  // bind
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage addr {};
      socklen_t len = 0;
      if (int64_t e = ReadSockaddr(thread, a[1], a[2], addr, len)) return e;
      if (::bind(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&addr), len) != 0) return LastErrno();
      return 0;
    }
    case 201: {  // listen
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      if (::listen(socket->HostFd(), static_cast<int>(a[1])) != 0) return LastErrno();
      return 0;
    }
    case 202: {  // accept
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage peer {};
      socklen_t peer_len = sizeof peer;
      int host = ::accept(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      if (int64_t e = WriteSockaddr(a[1], a[2], peer, peer_len)) return e;
      auto file = std::make_shared<SocketFile>(host, socket->Domain(), socket->Type());
      return Process::Get().fds().Allocate(file, 0);
    }
    case 242: {  // accept4
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage peer {};
      socklen_t peer_len = sizeof peer;
      int host = ::accept4(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&peer), &peer_len,
                           (static_cast<uint32_t>(a[3]) & O_NONBLOCK_) ? SOCK_NONBLOCK : 0);
      if (host < 0) return LastErrno();
      ::fcntl(host, F_SETFD, FD_CLOEXEC);
      if (int64_t e = WriteSockaddr(a[1], a[2], peer, peer_len)) return e;
      auto file = std::make_shared<SocketFile>(host, socket->Domain(), socket->Type());
      // accept4's flags are applied to the host descriptor above, but the guest
      // file must report them too or fcntl(F_GETFL) lies about the new socket.
      if (static_cast<uint32_t>(a[3]) & O_NONBLOCK_) {
        file->SetStatusFlags(O_RDWR_ | O_NONBLOCK_);
      }
      return Process::Get().fds().Allocate(file, 0);
    }
    case 203: {  // connect
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage addr {};
      socklen_t len = 0;
      if (int64_t e = ReadSockaddr(thread, a[1], a[2], addr, len)) return e;
      const int rc = ::connect(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&addr), len);
      if (TraceSockets()) {
        // EINPROGRESS on a non-blocking socket is normal and means "still
        // connecting"; on a socket that is wrongly blocking it would instead
        // sit here until the peer answers, which is exactly the hang this
        // tracing exists to catch.
        char text[64] = "?";
        if (addr.ss_family == AF_INET) {
          const auto* in = reinterpret_cast<const struct sockaddr_in*>(&addr);
          ::inet_ntop(AF_INET, &in->sin_addr, text, sizeof text);
        } else if (addr.ss_family == AF_INET6) {
          const auto* in6 = reinterpret_cast<const struct sockaddr_in6*>(&addr);
          ::inet_ntop(AF_INET6, &in6->sin6_addr, text, sizeof text);
        }
        std::fprintf(stderr, "[phx] net: connect(fd=%llu %s) -> %d errno=%d (%s)\n",
                     static_cast<unsigned long long>(a[0]), text, rc, rc != 0 ? errno : 0,
                     rc != 0 ? std::strerror(errno) : "ok");
      }
      if (rc != 0) return LastErrno();
      return 0;
    }
    case 204: {  // getsockname
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage addr {};
      socklen_t len = sizeof addr;
      if (::getsockname(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) return LastErrno();
      return WriteSockaddr(a[1], a[2], addr, len);
    }
    case 205: {  // getpeername
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage addr {};
      socklen_t len = sizeof addr;
      if (::getpeername(socket->HostFd(), reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) return LastErrno();
      return WriteSockaddr(a[1], a[2], addr, len);
    }
    case 206: {  // sendto
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct sockaddr_storage addr {};
      socklen_t len = 0;
      if (int64_t e = ReadSockaddr(thread, a[4], a[5], addr, len)) return e;
      std::vector<uint8_t> buffer(static_cast<size_t>(a[2]));
      if (!GuestRead(a[1], buffer.data(), buffer.size())) return -EFAULT_;
      ssize_t sent = ::sendto(socket->HostFd(), buffer.data(), buffer.size(),
                              MSG_NOSIGNAL | ((a[3] & MSG_DONTWAIT_) ? MSG_DONTWAIT : 0),
                              len ? reinterpret_cast<struct sockaddr*>(&addr) : nullptr, len);
      if (sent < 0) return LastErrno();
      return sent;
    }
    case 207: {  // recvfrom
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      std::vector<uint8_t> buffer(static_cast<size_t>(a[2]));
      struct sockaddr_storage addr {};
      socklen_t len = sizeof addr;
      ssize_t got = ::recvfrom(socket->HostFd(), buffer.data(), buffer.size(),
                               (a[3] & MSG_DONTWAIT_) ? MSG_DONTWAIT : 0,
                               a[4] ? reinterpret_cast<struct sockaddr*>(&addr) : nullptr, &len);
      if (got < 0) return LastErrno();
      if (!GuestWrite(a[1], buffer.data(), static_cast<size_t>(got))) return -EFAULT_;
      if (a[4]) {
        if (int64_t e = WriteSockaddr(a[4], a[5], addr, len)) return e;
      }
      return got;
    }
    case 208: {  // setsockopt
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      const int level = static_cast<int>(a[1]);
      const int option = static_cast<int>(a[2]);
      std::vector<uint8_t> value(static_cast<size_t>(a[4]));
      if (a[4] && !GuestRead(a[3], value.data(), value.size())) return -EFAULT_;
      if (::setsockopt(socket->HostFd(), level, option, value.data(), static_cast<socklen_t>(value.size())) != 0)
        return LastErrno();
      return 0;
    }
    case 209: {  // getsockopt
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      const int level = static_cast<int>(a[1]);
      const int option = static_cast<int>(a[2]);
      uint32_t guest_len_in = 0;
      if (!GuestReadObj(a[4], guest_len_in)) return -EFAULT_;
      if (guest_len_in > 65536) return -EINVAL_;
      std::vector<uint8_t> value(static_cast<size_t>(guest_len_in));
      socklen_t len = static_cast<socklen_t>(guest_len_in);
      if (::getsockopt(socket->HostFd(), level, option, value.data(), &len) != 0) return LastErrno();
      if (!GuestWrite(a[3], value.data(), len)) return -EFAULT_;
      uint32_t guest_len = len;
      if (!GuestWriteObj(a[4], guest_len)) return -EFAULT_;
      return 0;
    }
    case 210: {  // shutdown
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      if (::shutdown(socket->HostFd(), static_cast<int>(a[1])) != 0) return LastErrno();
      return 0;
    }
    case 211: {  // sendmsg
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct msghdr msg {};
      if (int64_t e = ReadMsgHdr(a[1], msg)) return e;
      // Gather the guest iovecs into one buffer: the host may block on a
      // partial write, and a short send would otherwise split the message.
      std::vector<uint8_t> buffer;
      const auto* vec = static_cast<const kiovec*>(static_cast<const void*>(msg.msg_iov));
      for (size_t i = 0; i < msg.msg_iovlen; ++i) {
        const size_t at = buffer.size();
        buffer.resize(at + static_cast<size_t>(vec[i].len));
        if (!GuestRead(vec[i].base, buffer.data() + at, static_cast<size_t>(vec[i].len))) return -EFAULT_;
      }
      ssize_t sent = ::send(socket->HostFd(), buffer.data(), buffer.size(),
                            MSG_NOSIGNAL | ((a[2] & MSG_DONTWAIT_) ? MSG_DONTWAIT : 0));
      if (sent < 0) return LastErrno();
      return sent;
    }
    case 212: {  // recvmsg
      auto socket = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!socket) return -ENOTSOCK_;
      struct msghdr msg {};
      if (int64_t e = ReadMsgHdr(a[1], msg)) return e;
      std::vector<uint8_t> buffer(65536);
      ssize_t got = ::recv(socket->HostFd(), buffer.data(), buffer.size(),
                           (a[2] & MSG_DONTWAIT_) ? MSG_DONTWAIT : 0);
      if (got < 0) return LastErrno();
      // Hand the bytes out across the guest iovecs.
      const auto* vec = static_cast<const kiovec*>(static_cast<const void*>(msg.msg_iov));
      size_t left = static_cast<size_t>(got);
      size_t done = 0;
      for (size_t i = 0; i < msg.msg_iovlen && left > 0; ++i) {
        const size_t take = std::min<size_t>(static_cast<size_t>(vec[i].len), left);
        if (!GuestWrite(vec[i].base, buffer.data() + done, take)) return -EFAULT_;
        done += take;
        left -= take;
      }
      kmsghdr guest{};
      if (!GuestReadObj(a[1], guest)) return -EFAULT_;
      guest.msg_controllen = 0;
      guest.msg_namelen = 0;
      guest.msg_flags = 0;
      if (!GuestWriteObj(a[1], guest)) return -EFAULT_;
      return got;
    }
    case 41: {  // sendfile (arm64 number); used to hand a file to a socket
      auto out = AsSocket(LookupFd(static_cast<int>(a[0])));
      if (!out) return -ENOTSOCK_;
      auto in = LookupFd(static_cast<int>(a[1]));
      if (!in) return -EBADF_;
      std::vector<uint8_t> buffer(65536);
      const int64_t read = in->Read(buffer.data(), buffer.size(), a[2], true);
      if (read < 0) return read;
      ssize_t sent = ::send(out->HostFd(), buffer.data(), static_cast<size_t>(read), MSG_NOSIGNAL);
      if (sent < 0) return LastErrno();
      if (a[3]) {
        uint64_t offset = a[2] + static_cast<uint64_t>(sent);
        if (!GuestWriteObj(a[3], offset)) return -EFAULT_;
      }
      return sent;
    }
    default:
      handled = false;
      return -ENOSYS_;
  }
}

}  // namespace phx
