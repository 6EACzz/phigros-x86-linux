// The guest path namespace: what a guest path resolves to, how big it is, what
// it looks like in the arm64 kernel's struct stat, and how a directory is
// listed.
//
// Path *mapping* (sysroot -> host directory, /proc synthesis, /dev nodes) is
// host/src/sysroot_internal.h (owned by the VFS/loader workstream); this file
// is the layer above it that the syscall implementations talk to: normalize,
// stat, readlink, statfs, getdents64 records.
//
// Ported from axrb/direct/src/vfs.cpp (Windows mount table + synthetic nodes).
// The Windows version had to build a whole mount table because NT paths look
// nothing like guest paths; on Linux ResolvePath already answers "what backs
// this guest path", so what is left here is Linux semantics on top of it.

#include "sys_internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"

namespace phx {
namespace {

using namespace phx::abi;

constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;
constexpr int kMaxSymlinkHops = 8;

uint64_t Fnv1a(const std::string& text) {
  uint64_t hash = kFnvOffset;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= kFnvPrime;
  }
  return hash;
}

bool StartsWith(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

// Splits on '/' and drops empty components.
std::vector<std::string> SplitPath(const std::string& path) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= path.size()) {
    size_t slash = path.find('/', start);
    if (slash == std::string::npos) slash = path.size();
    if (slash > start) parts.emplace_back(path, start, slash - start);
    start = slash + 1;
  }
  return parts;
}

uint8_t DirentTypeForMode(uint32_t mode) {
  switch (mode & S_IFMT_) {
    case S_IFIFO_: return DT_FIFO_;
    case S_IFCHR_: return DT_CHR_;
    case S_IFDIR_: return DT_DIR_;
    case S_IFBLK_: return DT_BLK_;
    case S_IFREG_: return DT_REG_;
    case S_IFLNK_: return DT_LNK_;
    case S_IFSOCK_: return DT_SOCK_;
    default: return DT_UNKNOWN_;
  }
}

// Guest ownership: the system image is root-owned, /data belongs to the app.
void GuestOwnerForPath(const std::string& guest_path, uint32_t& uid, uint32_t& gid) {
  if (StartsWith(guest_path, "/data")) {
    uid = GuestUid();
    gid = GuestGid();
  } else if (StartsWith(guest_path, "/sdcard") || StartsWith(guest_path, "/storage")) {
    uid = GuestUid();
    gid = GuestGid();
  } else {
    uid = 0;
    gid = 0;
  }
}

// Synthetic files are read-only: 0444 files, 0555 directories.
void FillSyntheticStat(uint32_t mode, int64_t size, uint64_t ino, struct stat* out) {
  std::memset(out, 0, sizeof *out);
  out->st_mode = mode;
  out->st_nlink = ((mode & S_IFMT_) == S_IFDIR_) ? 2 : 1;
  out->st_ino = static_cast<ino_t>(ino);
  out->st_dev = 0x3;
  out->st_size = static_cast<off_t>(size);
  out->st_blksize = 4096;
  out->st_blocks = (size + 511) / 512;
  out->st_atime = out->st_mtime = out->st_ctime = ::time(nullptr);
}

}  // namespace

// ---------------------------------------------------------------------------
// Path arithmetic

std::string NormalizeGuestPath(const std::string& base, const std::string& path) {
  std::vector<std::string> parts;
  if (path.empty() || path[0] != '/') {
    // Relative: start from the base directory.
    for (auto& part : SplitPath(base)) parts.push_back(part);
  }
  for (auto& part : SplitPath(path)) {
    if (part == ".") continue;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }
  std::string out;
  out.reserve(path.size() + 1);
  for (auto& part : parts) {
    out.push_back('/');
    out += part;
  }
  if (out.empty()) out = "/";
  return out;
}

std::string ParentGuestPath(const std::string& guest_path) {
  const size_t slash = guest_path.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return "/";
  return guest_path.substr(0, slash);
}

std::string BaseGuestPath(const std::string& guest_path) {
  const size_t slash = guest_path.find_last_of('/');
  if (slash == std::string::npos) return guest_path;
  return guest_path.substr(slash + 1);
}

uint64_t InodeForGuestPath(const std::string& guest_path) {
  // Stable across calls and distinct enough that the guest's directory cache
  // (bionic's readdir d_ino checks) sees a consistent picture.
  return (Fnv1a(guest_path) & 0x7fffffffffffull) | 1ull;
}

// ---------------------------------------------------------------------------
// stat

void StatToKstat(const struct stat& in, kstat& out) {
  std::memset(&out, 0, sizeof out);
  out.st_dev = in.st_dev;
  out.st_ino = in.st_ino;
  out.st_mode = static_cast<uint32_t>(in.st_mode);
  out.st_nlink = static_cast<uint32_t>(in.st_nlink);
  out.st_uid = in.st_uid;
  out.st_gid = in.st_gid;
  out.st_rdev = in.st_rdev;
  out.st_size = in.st_size;
  out.st_blksize = static_cast<int32_t>(in.st_blksize ? in.st_blksize : 4096);
  out.st_blocks = in.st_blocks;
  out.st_atime_sec = in.st_atim.tv_sec;
  out.st_atime_nsec = static_cast<uint64_t>(in.st_atim.tv_nsec);
  out.st_mtime_sec = in.st_mtim.tv_sec;
  out.st_mtime_nsec = static_cast<uint64_t>(in.st_mtim.tv_nsec);
  out.st_ctime_sec = in.st_ctim.tv_sec;
  out.st_ctime_nsec = static_cast<uint64_t>(in.st_ctim.tv_nsec);
}

int64_t StatGuestPath(const std::string& guest_path, bool follow, struct stat* out) {
  ResolvedPath resolved;
  int64_t err = ResolvePath(guest_path, follow, resolved);
  if (err) return err;

  // A final symlink we were asked not to follow.
  if (resolved.kind == ResolvedPath::Kind::Symlink && !follow) {
    FillSyntheticStat(S_IFLNK_ | 0777, static_cast<int64_t>(resolved.target.size()),
                      InodeForGuestPath(resolved.guest), out);
    uint32_t uid = 0, gid = 0;
    GuestOwnerForPath(resolved.guest, uid, gid);
    out->st_uid = uid;
    out->st_gid = gid;
    return 0;
  }

  switch (resolved.kind) {
    case ResolvedPath::Kind::Host: {
      const int rc = follow ? ::stat(resolved.host.c_str(), out) : ::lstat(resolved.host.c_str(), out);
      if (rc != 0) {
        const int e = errno;
        return -(e == ENOENT ? ENOENT_ : e == EACCES ? EACCES_ : e == ENOTDIR ? ENOTDIR_ : e);
      }
      // Keep the host inode for real files: guests (and Android's
      // SharedPreferences) rely on st_ino being stable across rename(2).
      // Only synthetic nodes need a path-derived identity.
      if (out->st_ino == 0) out->st_ino = static_cast<ino_t>(InodeForGuestPath(resolved.guest));
      out->st_dev = 0x3;
      if (out->st_blksize == 0) out->st_blksize = 4096;
      uint32_t uid = 0, gid = 0;
      GuestOwnerForPath(resolved.guest, uid, gid);
      // A non-root host cannot chown; report what the guest expects instead.
      out->st_uid = uid;
      out->st_gid = gid;
      return 0;
    }
    case ResolvedPath::Kind::Synthetic: {
      std::string content = resolved.reader ? resolved.reader() : std::string();
      FillSyntheticStat(S_IFREG_ | 0444, static_cast<int64_t>(content.size()),
                        InodeForGuestPath(resolved.guest), out);
      return 0;
    }
    case ResolvedPath::Kind::SyntheticDir:
      FillSyntheticStat(S_IFDIR_ | 0555, 4096, InodeForGuestPath(resolved.guest), out);
      return 0;
    case ResolvedPath::Kind::Device: {
      uint32_t rdev = 0;
      if (resolved.device == "null") rdev = 0x0103;
      else if (resolved.device == "zero") rdev = 0x0105;
      else if (resolved.device == "random") rdev = 0x0108;
      else if (resolved.device == "urandom") rdev = 0x0109;
      FillSyntheticStat(S_IFCHR_ | 0666, 0, InodeForGuestPath(resolved.guest), out);
      out->st_rdev = rdev;
      return 0;
    }
    case ResolvedPath::Kind::Symlink:
      FillSyntheticStat(S_IFLNK_ | 0777, static_cast<int64_t>(resolved.target.size()),
                        InodeForGuestPath(resolved.guest), out);
      return 0;
    case ResolvedPath::Kind::None:
      break;
  }
  return -ENOENT_;
}

int64_t StatfsGuestPath(const std::string& guest_path, kstatfs* out) {
  std::memset(out, 0, sizeof *out);
  ResolvedPath resolved;
  int64_t err = ResolvePath(guest_path, true, resolved);
  if (err) return err;
  struct statfs host {};
  if (resolved.kind == ResolvedPath::Kind::Host && ::statfs(resolved.host.c_str(), &host) == 0) {
    out->f_type = static_cast<uint64_t>(host.f_type);
    out->f_bsize = static_cast<uint64_t>(host.f_bsize);
    out->f_blocks = static_cast<uint64_t>(host.f_blocks);
    out->f_bfree = static_cast<uint64_t>(host.f_bfree);
    out->f_bavail = static_cast<uint64_t>(host.f_bavail);
    out->f_files = static_cast<uint64_t>(host.f_files);
    out->f_ffree = static_cast<uint64_t>(host.f_ffree);
    out->f_fsid[0] = host.f_fsid.__val[0];
    out->f_fsid[1] = host.f_fsid.__val[1];
    out->f_namelen = static_cast<uint64_t>(host.f_namelen ? host.f_namelen : 255);
    out->f_frsize = static_cast<uint64_t>(host.f_frsize ? host.f_frsize : host.f_bsize);
    return 0;
  }
  // Synthetic trees: report the host memory filesystem's shape, which is what
  // Android's /proc and /dev advertise too.
  out->f_type = 0x1021994;  // TMPFS_MAGIC
  out->f_bsize = 4096;
  out->f_blocks = (vmm::ArenaEnd() - vmm::ArenaBase()) / 4096;
  out->f_bfree = out->f_bavail = out->f_blocks / 2;
  out->f_files = 1024;
  out->f_ffree = 512;
  out->f_namelen = 255;
  out->f_frsize = 4096;
  return 0;
}

// ---------------------------------------------------------------------------
// readlink

int64_t ReadGuestLink(const std::string& guest_path, std::string& target) {
  ResolvedPath resolved;
  int64_t err = ResolvePath(guest_path, /*follow=*/false, resolved);
  if (err) return err;
  if (resolved.kind == ResolvedPath::Kind::Symlink) {
    target = resolved.target;
    return 0;
  }
  if (resolved.kind == ResolvedPath::Kind::Host) {
    char buffer[4096];
    const ssize_t got = ::readlink(resolved.host.c_str(), buffer, sizeof buffer);
    if (got < 0) {
      const int e = errno;
      return -(e == EINVAL ? EINVAL_ : e == ENOENT ? ENOENT_ : e);
    }
    target.assign(buffer, static_cast<size_t>(got));
    return 0;
  }
  return -EINVAL_;
}

// ---------------------------------------------------------------------------
// Directory listing

int64_t ReadGuestDirectory(const std::string& guest_path, const ResolvedPath& resolved,
                           std::vector<DirEntryInfo>& out) {
  out.clear();
  if (resolved.kind == ResolvedPath::Kind::SyntheticDir) {
    for (const auto& child : resolved.children) {
      DirEntryInfo info;
      info.name = child;
      // A synthetic directory's children are usually files, but a nested
      // prefix may itself be a directory.
      struct stat st {};
      if (StatGuestPath(NormalizeGuestPath(guest_path, child), true, &st) == 0)
        info.type = DirentTypeForMode(static_cast<uint32_t>(st.st_mode));
      info.ino = InodeForGuestPath(NormalizeGuestPath(guest_path, child));
      out.push_back(std::move(info));
    }
    return 0;
  }
  if (resolved.kind != ResolvedPath::Kind::Host) {
    return resolved.kind == ResolvedPath::Kind::None ? -ENOENT_ : -ENOTDIR_;
  }
  DIR* dir = ::opendir(resolved.host.c_str());
  if (!dir) {
    const int e = errno;
    return -(e == EACCES ? EACCES_ : e == ENOENT ? ENOENT_ : e == ENOTDIR ? ENOTDIR_ : e);
  }
  errno = 0;
  while (struct dirent* entry = ::readdir(dir)) {
    const char* name = entry->d_name;
    if (!std::strcmp(name, ".") || !std::strcmp(name, "..")) continue;
    DirEntryInfo info;
    info.name = name;
    info.ino = InodeForGuestPath(NormalizeGuestPath(guest_path, name));
    info.type = static_cast<uint8_t>(entry->d_type);
    if (info.type == DT_UNKNOWN_) {
      struct stat st {};
      if (::lstat(resolved.host.c_str(), &st) == 0) info.type = DirentTypeForMode(static_cast<uint32_t>(st.st_mode));
    }
    out.push_back(std::move(info));
  }
  ::closedir(dir);
  return 0;
}

int64_t EmitDirents(uint8_t* out, uint64_t cap, int64_t& index,
                    const std::function<bool(int64_t, std::string&, uint8_t&, uint64_t&)>& at) {
  // linux_dirent64: u64 d_ino; s64 d_off; u16 d_reclen; u8 d_type; char d_name[]
  uint64_t written = 0;
  for (;;) {
    std::string name;
    uint8_t type = DT_UNKNOWN_;
    uint64_t ino = 0;
    if (!at(index, name, type, ino)) break;
    const uint64_t reclen = (19 + name.size() + 1 + 7) & ~7ull;
    if (written + reclen > cap) {
      // The record does not fit: the caller returns what it has and the guest
      // calls getdents64 again with the larger buffer.
      if (written == 0) return -EINVAL_;
      break;
    }
    uint8_t* record = out + written;
    std::memset(record, 0, reclen);
    std::memcpy(record, &ino, 8);              // d_ino
    const int64_t next_off = index + 1;        // d_off: opaque cookie
    std::memcpy(record + 8, &next_off, 8);     // d_off
    const uint16_t rl = static_cast<uint16_t>(reclen);
    std::memcpy(record + 16, &rl, 2);          // d_reclen
    record[18] = type;                         // d_type
    std::memcpy(record + 19, name.c_str(), name.size() + 1);
    written += reclen;
    ++index;
  }
  return static_cast<int64_t>(written);
}

}  // namespace phx
