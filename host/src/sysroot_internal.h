// Guest path resolution: the mapping from the Android filesystem layout the
// guest sees to the host directories this process actually owns.
//
// The guest is a stock bionic userland from the teto prebuilt bundle: it opens
// /system/bin/..., /system/lib64/arm64/libc.so, /data/data/<pkg>/files/... and
// expects /proc/self/maps, /dev/null and friends to exist.  This file answers
// "where does that live on the host?" for every path the file layer sees.
//
// Ported from axrb/direct/src/sysroot.cpp (Windows VFS with mounts and
// synthetic nodes) to a smaller POSIX version: plain directories on disk are
// resolved directly, the handful of things Android generates at boot (proc,
// sys, linkerconfig, the ld.config search paths) are synthesized.

#ifndef PHX_HOST_SYSROOT_INTERNAL_H
#define PHX_HOST_SYSROOT_INTERNAL_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace phx {

// Result of resolving one guest path.
struct ResolvedPath {
  enum class Kind {
    None,          // does not exist
    Host,          // a file or directory under Sysroot()/DataDir()
    Synthetic,     // generated content (proc files, ld.config, ...)
    SyntheticDir,  // generated directory listing
    Device,        // /dev/null, /dev/zero, /dev/random, /dev/urandom
    Symlink,       // guest-internal link; resolve again with `target`
  };
  Kind kind = Kind::None;
  std::string guest;    // normalized absolute guest path
  std::string host;     // Kind::Host: host path on disk
  std::string target;   // Kind::Symlink: guest path it points at
  std::string device;   // Kind::Device: "null" | "zero" | "random" | "urandom"
  bool read_only = false;
  bool is_dir = false;
  std::vector<std::string> children;     // Kind::SyntheticDir
  std::function<std::string()> reader;   // Kind::Synthetic
};

// Maps one absolute guest path.  `follow` resolves a final symlink (LOOP_MAX
// hops).  Returns 0, or -errno (-ENOENT, -EACCES, -ENOTDIR, -ELOOP).
int64_t ResolvePath(const std::string& guest_path, bool follow, ResolvedPath& out);

// Synthetic-tree registration, used by the /proc, /dev and /sys providers.
using DynamicResolver = std::function<bool(const std::string& rest, ResolvedPath& out)>;
void AddSyntheticFile(const std::string& guest, std::function<std::string()> reader);
void AddSyntheticDir(const std::string& guest, std::vector<std::string> children);
void AddSymlink(const std::string& guest, const std::string& target);
void SetDynamicDir(const std::string& prefix, DynamicResolver resolver);
void AddDevice(const std::string& guest, const std::string& device);

// The Android system root: host directory that guest '/' maps onto.
const std::string& Sysroot();
// Host directory backing /data (so /data/data/<pkg> becomes DataDir()/data/<pkg>).
const std::string& DataDir();
void SysrootSet(const std::string& sysroot, const std::string& data_dir);

// Convenience for callers that only want a host path: "" when the guest path
// is synthetic or does not exist.
std::string GuestToHost(const std::string& guest_path);

// Where the linker should look for shared objects, in order.  Parsed from
// <sysroot>/system/etc/ld.config.arm64.txt when present, otherwise the stock
// Android layout.
std::vector<std::string> LibrarySearchPaths(const std::string& guest_program);

// Re-reads ld.config.arm64.txt (called by SysrootSet).
void LoadLinkerConfig();

}  // namespace phx

#endif  // PHX_HOST_SYSROOT_INTERNAL_H
