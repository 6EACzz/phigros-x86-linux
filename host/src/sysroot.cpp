// Guest path resolution: where a guest path lives on the host, or what it is
// synthesized from.
//
// Ported in spirit from axrb/direct/src/sysroot.cpp, which had to build a whole
// Windows VFS with mount points, a symlink database and a generated
// /linkerconfig tree because the teto bundle ships an Android image that init
// normally assembles at boot.  On POSIX the same job is mostly a prefix
// rewrite -- the sysroot is a real directory tree -- so this file only has to
// add the few nodes Android generates (proc, dev, the linker configuration)
// and resolve the guest-visible symlinks that point into the system image.
//
// Two callers matter: the loader (exec.cpp) only accepts Kind::Host (an image
// has to exist on disk), while the file layer (files.cpp) uses every Kind.

#include "sysroot_internal.h"

#include "sys_internal.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

#include <zlib.h>
#include <sstream>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "vmm_internal.h"

namespace phx {
using namespace phx::abi;
namespace {

constexpr int kMaxSymlinkHops = 32;

struct SystemRoot {
  std::mutex lock;
  std::string sysroot;
  std::string data_dir;
  bool initialized = false;
};

SystemRoot& Root() {
  static SystemRoot root;
  return root;
}

struct SyntheticFile {
  std::function<std::string()> reader;
};

struct SyntheticDir {
  std::vector<std::string> children;
};

struct Synthetic {
  std::map<std::string, SyntheticFile> files;
  std::map<std::string, SyntheticDir> dirs;
  std::map<std::string, std::string> links;    // guest path -> guest target
  std::map<std::string, std::string> devices;  // guest path -> device name
};

Synthetic& Syn() {
  static Synthetic synthetic;
  return synthetic;
}

struct Dynamic {
  std::string prefix;
  DynamicResolver resolver;
};

std::mutex& DynamicLock() {
  static std::mutex lock;
  return lock;
}

std::vector<Dynamic>& Dynamics() {
  static std::vector<Dynamic> dynamics;
  return dynamics;
}

// The search paths the linker should use, in order (see LoadLinkerConfig).
std::mutex& LibraryLock() {
  static std::mutex lock;
  return lock;
}

std::vector<std::string>& LibraryPaths() {
  static std::vector<std::string> paths;
  return paths;
}

bool HostExists(const std::string& path, bool* is_dir = nullptr) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return false;
  if (is_dir) *is_dir = S_ISDIR(st.st_mode);
  return true;
}

bool HostIsSymlink(const std::string& path, std::string* target) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 || !S_ISLNK(st.st_mode)) return false;
  if (target) {
    char buf[4096];
    const ssize_t n = ::readlink(path.c_str(), buf, sizeof buf - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    *target = buf;
  }
  return true;
}

// Collapses "." and ".." and makes the path absolute.  The guest never sees a
// path with a "." or ".." component in it, so resolving them here is enough to
// keep every lookup inside the trees we own.
std::string Normalize(const std::string& path) {
  std::vector<std::string> parts;
  size_t at = 0;
  while (at <= path.size()) {
    size_t slash = path.find('/', at);
    if (slash == std::string::npos) slash = path.size();
    std::string part = path.substr(at, slash - at);
    at = slash + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(std::move(part));
  }
  std::string out;
  for (auto& part : parts) {
    out += '/';
    out += part;
  }
  return out.empty() ? "/" : out;
}

std::string DirName(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return "/";
  return path.substr(0, slash);
}

std::string JoinGuest(const std::string& base, const std::string& rel) {
  if (!rel.empty() && rel[0] == '/') return Normalize(rel);
  return Normalize(base + "/" + rel);
}

// Splits "prefix/rest"; prefix has no trailing slash.  Returns false when
// `path` is not inside `prefix`.
bool StripPrefix(const std::string& path, const std::string& prefix, std::string& rest) {
  if (path == prefix) {
    rest.clear();
    return true;
  }
  if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 &&
      path[prefix.size()] == '/') {
    rest = path.substr(prefix.size());
    return true;
  }
  return false;
}

bool ResolveOnce(const std::string& guest, bool follow, ResolvedPath& out, int depth);

// Guest paths the bundle lays out under an arch subdirectory (see the body).
std::vector<std::string> AlternateLocations(const std::string& guest);

// Fills `out` for a host path that exists (or reports None).
void FromHost(const std::string& guest, const std::string& host, bool follow, ResolvedPath& out, int depth) {
  std::string target;
  if (!follow && HostIsSymlink(host, nullptr)) {
    // The image ships symlinks as real host symlinks; hand guest-relative ones
    // back through the resolver so they resolve inside the guest namespace.
    char buf[4096];
    const ssize_t n = ::readlink(host.c_str(), buf, sizeof buf - 1);
    if (n < 0) return;
    buf[n] = '\0';
    if (buf[0] == '/') {
      out.kind = ResolvedPath::Kind::Symlink;
      out.guest = guest;
      out.target = Normalize(buf);
    } else {
      out.kind = ResolvedPath::Kind::Symlink;
      out.guest = guest;
      out.target = JoinGuest(DirName(guest), buf);
    }
    return;
  }
  struct stat st {};
  if (::lstat(host.c_str(), &st) != 0) {
    out.kind = ResolvedPath::Kind::None;
    return;
  }
  out.kind = ResolvedPath::Kind::Host;
  out.guest = guest;
  out.host = host;
  out.is_dir = S_ISDIR(st.st_mode);
  out.read_only = guest.rfind("/data", 0) != 0;
  if (follow && S_ISLNK(st.st_mode)) {
    char buf[4096];
    const ssize_t n = ::readlink(host.c_str(), buf, sizeof buf - 1);
    if (n < 0) {
      out.kind = ResolvedPath::Kind::None;
      return;
    }
    buf[n] = '\0';
    const std::string next = buf[0] == '/' ? Normalize(buf) : JoinGuest(DirName(guest), buf);
    if (depth >= kMaxSymlinkHops) {
      out.kind = ResolvedPath::Kind::None;
      return;
    }
    ResolveOnce(next, true, out, depth + 1);
  }
}

// The host directory a guest top-level tree live in.  /system comes from the
// sysroot, /data from the writable data directory; anything else is looked up
// under the sysroot too (that is where /apex and /vendor would live if the
// bundle had them).
bool HostBacking(const std::string& guest, std::string& host) {
  const SystemRoot& root = Root();
  if (guest == "/") {
    if (root.sysroot.empty()) return false;
    host = root.sysroot;
    return true;
  }
  if (root.sysroot.empty()) return false;
  std::string rest;
  if (StripPrefix(guest, "/data", rest)) {
    if (root.data_dir.empty()) return false;
    host = rest.empty() ? root.data_dir : root.data_dir + rest;
    return true;
  }
  host = root.sysroot + guest;
  return true;
}

bool ResolveSynthetic(const std::string& guest, ResolvedPath& out) {
  const Synthetic& s = Syn();
  if (auto it = s.files.find(guest); it != s.files.end()) {
    out.kind = ResolvedPath::Kind::Synthetic;
    out.guest = guest;
    out.reader = it->second.reader;
    out.read_only = true;
    return true;
  }
  if (auto it = s.dirs.find(guest); it != s.dirs.end()) {
    out.kind = ResolvedPath::Kind::SyntheticDir;
    out.guest = guest;
    out.children = it->second.children;
    out.is_dir = true;
    out.read_only = true;
    return true;
  }
  if (auto it = s.links.find(guest); it != s.links.end()) {
    out.kind = ResolvedPath::Kind::Symlink;
    out.guest = guest;
    out.target = it->second;
    return true;
  }
  if (auto it = s.devices.find(guest); it != s.devices.end()) {
    out.kind = ResolvedPath::Kind::Device;
    out.guest = guest;
    out.device = it->second;
    out.read_only = it->second == "null" || it->second == "zero" || it->second == "full";
    return true;
  }
  return false;
}

bool ResolveDynamic(const std::string& guest, ResolvedPath& out) {
  std::vector<Dynamic> copy;
  {
    std::lock_guard<std::mutex> held(DynamicLock());
    copy = Dynamics();
  }
  // Longest prefix first, so /proc/self wins over /proc.
  std::sort(copy.begin(), copy.end(),
            [](const Dynamic& a, const Dynamic& b) { return a.prefix.size() > b.prefix.size(); });
  for (auto& entry : copy) {
    std::string rest;
    if (!StripPrefix(guest, entry.prefix, rest)) continue;
    if (entry.resolver(rest, out)) {
      if (out.guest.empty()) out.guest = guest;
      return true;
    }
  }
  return false;
}

// Guest paths the bundle does not lay out the way a device does.
//
// The teto bundle keeps its 64-bit binaries in /system/bin/arm64 and its
// libraries in /system/lib64/arm64, while Android's own linker records and
// DT_NEEDED strings name /system/bin/linker64 and /system/lib64/libc.so (on a
// device /system/bin/arm64 is a symlink to /system/bin and lib64 points at
// arch/).  Rather than duplicating the tree on disk, resolve the missing path
// to the arch subdirectory.
std::vector<std::string> AlternateLocations(const std::string& guest) {
  std::vector<std::string> out;
  std::string rest;
  if (StripPrefix(guest, "/bin", rest))
    out.push_back("/system/bin/arm64" + rest);
  else if (StripPrefix(guest, "/system/bin", rest))
    out.push_back("/system/bin/arm64" + rest);
  else if (StripPrefix(guest, "/system/lib64", rest))
    out.push_back("/system/lib64/arm64" + rest);
  else if (StripPrefix(guest, "/system/lib", rest))
    out.push_back("/system/lib64/arm64" + rest);
  else if (StripPrefix(guest, "/etc", rest))
    out.push_back("/system/etc" + rest);
  return out;
}

bool ResolveOnce(const std::string& input, bool follow, ResolvedPath& out, int depth) {
  const std::string guest = Normalize(input);
  out = ResolvedPath{};
  out.guest = guest;
  if (depth > kMaxSymlinkHops) return false;

  if (ResolveDynamic(guest, out)) return true;
  if (ResolveSynthetic(guest, out)) {
    // A synthetic symlink still has to be followed when the caller asks for it
    // (open() follows, lstat does not).
    if (follow && out.kind == ResolvedPath::Kind::Symlink)
      return ResolveOnce(out.target, true, out, depth + 1);
    return true;
  }

  std::string host;
  const bool has_backing = HostBacking(guest, host);
  if (has_backing && (HostExists(host) || HostIsSymlink(host, nullptr))) {
    FromHost(guest, host, follow, out, depth);
    if (out.kind == ResolvedPath::Kind::Symlink && follow) {
      if (depth >= kMaxSymlinkHops) return false;
      return ResolveOnce(out.target, true, out, depth + 1);
    }
    return out.kind != ResolvedPath::Kind::None;
  }

  // Fallbacks, in the order a real Android system directory would have them.
  for (const std::string& candidate : AlternateLocations(guest)) {
    if (ResolveOnce(candidate, follow, out, depth + 1)) return true;
  }
  out.kind = ResolvedPath::Kind::None;
  return false;
}


// ---------------------------------------------------------------------------
// ld.config.arm64.txt

// Substitutes the two variables bionic's linker expands in a config file.
std::string ExpandVariables(const std::string& value, const std::string& library_dir) {
  std::string out;
  for (size_t i = 0; i < value.size();) {
    if (value.compare(i, 7, "${LIB}") == 0) {
      out += library_dir;
      i += 7;
    } else if (value.compare(i, 7, "${ARM}") == 0) {
      out += "arm64";
      i += 7;
    } else if (value.compare(i, 5, "$LIB}") == 0) {
      out += library_dir + "}";
      i += 5;
    } else {
      out.push_back(value[i]);
      ++i;
    }
  }
  return out;
}

std::vector<std::string> SplitList(const std::string& value) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at <= value.size()) {
    size_t colon = value.find(':', at);
    if (colon == std::string::npos) colon = value.size();
    std::string part = value.substr(at, colon - at);
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.erase(part.begin());
    while (!part.empty() && (part.back() == ' ' || part.back() == '\t' || part.back() == '\r')) part.pop_back();
    if (!part.empty() && part.find('$') == std::string::npos) out.push_back(part);
    at = colon + 1;
  }
  return out;
}

std::string RTrim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
  return s;
}

std::string LTrim(std::string s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
  return s.substr(i);
}

}  // namespace

// Installs the synthetic /proc and /dev nodes (defined with the other Add*
// helpers below, so it needs its own declaration here).
void InstallDefaultNodes();

// ---------------------------------------------------------------------------
// Public interface

void SysrootSet(const std::string& sysroot, const std::string& data_dir) {
  char resolved[PATH_MAX];
  auto absolute = [&](const std::string& path) {
    if (path.empty()) return std::string();
    if (::realpath(path.c_str(), resolved)) return std::string(resolved);
    return path;
  };
  std::lock_guard<std::mutex> held(Root().lock);
  Root().sysroot = absolute(sysroot);
  Root().data_dir = absolute(data_dir);
  Root().initialized = true;
  InstallDefaultNodes();
  Process::Get().sysroot = Root().sysroot;
  Process::Get().data_dir = Root().data_dir;
  LoadLinkerConfig();
}

const std::string& Sysroot() { return Root().sysroot; }
const std::string& DataDir() { return Root().data_dir; }


// ---------------------------------------------------------------------------
// APK-as-directory support.
//
// Unity treats the base APK as a directory ("<apk>/assets/bin/Data/...") and
// opens entries with open(2)/stat(2).  On Android that works because the
// platform redirects those paths through its asset manager; here we emulate it
// by reading the ZIP central directory of the APK itself.
namespace {

struct ApkEntry {
  uint16_t method = 0;
  uint32_t compressed = 0;
  uint32_t uncompressed = 0;
  uint32_t local_offset = 0;
};

struct ApkArchive {
  std::string data;
  std::unordered_map<std::string, ApkEntry> entries;
  std::vector<std::string> names;
};

uint16_t Rd16(const std::string& d, size_t o) {
  if (o + 2 > d.size()) return 0;
  return static_cast<uint16_t>(static_cast<uint8_t>(d[o]) | (static_cast<uint8_t>(d[o + 1]) << 8));
}
uint32_t Rd32(const std::string& d, size_t o) {
  if (o + 4 > d.size()) return 0;
  return static_cast<uint32_t>(static_cast<uint8_t>(d[o])) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 3])) << 24);
}

bool LoadArchive(const std::string& host_path, std::shared_ptr<ApkArchive>& out) {
  std::ifstream in(host_path, std::ios::binary);
  if (!in) return false;
  std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (data.size() < 22) return false;
  size_t eocd = std::string::npos;
  const size_t scan_from = data.size() > 66000 ? data.size() - 66000 : 0;
  for (size_t i = data.size() - 22;; --i) {
    if (Rd32(data, i) == 0x06054b50u) { eocd = i; break; }
    if (i == scan_from) break;
  }
  if (eocd == std::string::npos) return false;
  const uint32_t count = Rd16(data, eocd + 10);
  size_t off = Rd32(data, eocd + 16);
  auto archive = std::make_shared<ApkArchive>();
  archive->data = std::move(data);
  for (uint32_t i = 0; i < count && off + 46 <= archive->data.size(); ++i) {
    if (Rd32(archive->data, off) != 0x02014b50u) break;
    const uint16_t method = Rd16(archive->data, off + 10);
    const uint32_t comp = Rd32(archive->data, off + 20);
    const uint32_t uncomp = Rd32(archive->data, off + 24);
    const uint16_t name_len = Rd16(archive->data, off + 28);
    const uint16_t extra_len = Rd16(archive->data, off + 30);
    const uint16_t comment_len = Rd16(archive->data, off + 32);
    const uint32_t local = Rd32(archive->data, off + 42);
    if (off + 46 + name_len > archive->data.size()) break;
    std::string name = archive->data.substr(off + 46, name_len);
    archive->entries.emplace(name, ApkEntry{method, comp, uncomp, local});
    archive->names.push_back(std::move(name));
    off += 46u + name_len + extra_len + comment_len;
  }
  out = std::move(archive);
  return true;
}

std::shared_ptr<ApkArchive> GetArchive(const std::string& host_path) {
  struct CacheEntry { time_t mtime = 0; off_t size = 0; std::shared_ptr<ApkArchive> archive; };
  static std::mutex mu;
  static std::unordered_map<std::string, CacheEntry> cache;
  struct stat st {};
  if (::stat(host_path.c_str(), &st) != 0) return nullptr;
  std::lock_guard<std::mutex> lock(mu);
  auto& e = cache[host_path];
  if (e.archive && e.mtime == st.st_mtime && e.size == st.st_size) return e.archive;
  std::shared_ptr<ApkArchive> archive;
  if (!LoadArchive(host_path, archive)) return nullptr;
  e.mtime = st.st_mtime;
  e.size = st.st_size;
  e.archive = std::move(archive);
  return e.archive;
}

bool DecompressEntry(const ApkArchive& archive, const ApkEntry& entry, std::string& out) {
  const std::string& d = archive.data;
  if (entry.local_offset + 30 > d.size()) return false;
  const uint16_t name_len = Rd16(d, entry.local_offset + 26);
  const uint16_t extra_len = Rd16(d, entry.local_offset + 28);
  const size_t begin = static_cast<size_t>(entry.local_offset) + 30 + name_len + extra_len;
  if (begin + entry.compressed > d.size()) return false;
  if (entry.method == 0) {
    out.assign(d, begin, entry.compressed);
    return true;
  }
  if (entry.method != 8) return false;
  out.resize(entry.uncompressed);
  z_stream zs{};
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(d.data() + begin));
  zs.avail_in = entry.compressed;
  zs.next_out = reinterpret_cast<Bytef*>(out.data());
  zs.avail_out = entry.uncompressed;
  if (inflateInit2(&zs, -15) != Z_OK) return false;
  const int rc = inflate(&zs, Z_FINISH);
  inflateEnd(&zs);
  return rc == Z_STREAM_END;
}

// Returns 1 when handled (out filled), 0 when the path is not an APK sub-path.
int TryResolveApk(const std::string& path, ResolvedPath& out) {
  size_t idx = 0;
  bool found = false;
  while ((idx = path.find(".apk/", idx)) != std::string::npos) {
    if (idx > 0 && path[idx - 1] != '/') { found = true; break; }
    idx += 5;
  }
  if (!found) return 0;
  const std::string apk_guest = path.substr(0, idx + 4);
  std::string rest = path.substr(idx + 5);
  while (!rest.empty() && rest.front() == '/') rest.erase(rest.begin());
  ResolvedPath apk;
  const int64_t ar = ResolvePath(apk_guest, true, apk);
  if (ar != 0 || apk.kind != ResolvedPath::Kind::Host || apk.is_dir) return 0;
  auto archive = GetArchive(apk.host);
  // Split APKs keep Addressables content (assets/aa/...) and streaming data in
  // sibling packages, not in base.apk.  The staged asset tree is the union of
  // all of them, so fall back to it when the base APK has no such entry.
  const char* assets_root = std::getenv("PHX_ASSET_ROOT");
  const std::string staged_root = std::string(assets_root && *assets_root ? assets_root : "/data/assets");
  if (rest.rfind("assets/", 0) == 0) {
    if (!archive || archive->entries.find(rest) == archive->entries.end()) {
      ResolvedPath staged;
      if (ResolvePath(staged_root + "/" + rest.substr(7), true, staged) == 0 &&
          staged.kind != ResolvedPath::Kind::SyntheticDir) {
        out = std::move(staged);
        return 1;
      }
    }
  }
  if (!archive) return 0;
  out = ResolvedPath{};
  out.guest = path;
  out.read_only = true;
  const std::string dir_prefix = rest.empty() ? std::string() : rest + "/";
  bool is_dir = rest.empty();
  if (!is_dir) {
    auto it = archive->entries.find(rest);
    if (it != archive->entries.end() && it->second.uncompressed != 0) {
      const ApkEntry entry = it->second;
      auto holder = archive;
      out.kind = ResolvedPath::Kind::Synthetic;
      out.reader = [holder, entry]() {
        std::string content;
        DecompressEntry(*holder, entry, content);
        return content;
      };
      return 1;
    }
  }
  std::set<std::string> children;
  for (const std::string& name : archive->names) {
    if (!dir_prefix.empty() && name.rfind(dir_prefix, 0) != 0) continue;
    const size_t slash = name.find('/', dir_prefix.size());
    const std::string child = name.substr(dir_prefix.size(), slash == std::string::npos ? std::string::npos
                                                                                         : slash - dir_prefix.size());
    if (!child.empty()) children.insert(child);
    is_dir = true;
  }
  if (!is_dir) return 0;
  out.kind = ResolvedPath::Kind::SyntheticDir;
  out.children.assign(children.begin(), children.end());
  return 1;
}

}  // namespace

static bool TraceInteresting(const std::string& p) {
  return p.find("jar:") != std::string::npos || p.find(".bundle") != std::string::npos;
}

int64_t ResolvePathImpl(const std::string& guest_path, bool follow, ResolvedPath& out);

int64_t ResolvePath(const std::string& guest_path, bool follow, ResolvedPath& out) {
  const bool trace = ::getenv("PHX_TRACE_PATH") && TraceInteresting(guest_path);
  const int64_t rc = ResolvePathImpl(guest_path, follow, out);
  if (trace) {
    std::fprintf(stderr, "[path] rc=%lld kind=%d %s\n", (long long)rc, static_cast<int>(out.kind),
                 guest_path.c_str());
  }
  return rc;
}

static std::string TrimLeadingSlashes(const std::string& path) {
  const size_t first = path.find_first_not_of('/');
  return first == std::string::npos ? std::string() : path.substr(first);
}

int64_t ResolvePathImpl(const std::string& guest_path, bool follow, ResolvedPath& out) {
  if (guest_path.empty()) return -ENOENT_;
  // Accept "/jar:file://...": a stray leading slash in front of a URI scheme is
  // not a directory component.
  if (!guest_path.empty() && guest_path[0] == '/') {
    const std::string tail = TrimLeadingSlashes(guest_path);
    if (tail != guest_path && (tail.rfind("jar:file:", 0) == 0 || tail.rfind("file:", 0) == 0)) {
      return ResolvePathImpl(tail, follow, out);
    }
  }
  // Unity's Android download stack addresses APK entries as
  // "jar:file:///data/app/<pkg>/base.apk!/assets/...".  Rewrite that to the
  // "<apk>/assets/..." form TryResolveApk understands so the same bytes are
  // served without any network layer.
  if (guest_path.rfind("file:", 0) == 0) {
    return ResolvePathImpl(TrimLeadingSlashes(guest_path.substr(5)), follow, out);
  }
  // Unity is not consistent about the slash count: both
  // "jar:file:///data/..." and "jar:file:/data/..." (one slash) show up in its
  // Addressables URIs, so the scheme is matched without assuming "//".
  if (guest_path.rfind("jar:file:", 0) == 0) {
    const std::string rest = TrimLeadingSlashes(guest_path.substr(9));
    const size_t bang = rest.find("!/");
    if (bang != std::string::npos) {
      std::string inner = rest.substr(bang + 2);
      if (inner.rfind("assets/", 0) != 0) inner = "assets/" + inner;
      return ResolvePathImpl(rest.substr(0, bang) + "/" + inner, follow, out);
    }
  }
  if (!Root().initialized) return -ENOENT_;
  if (guest_path.find(".apk/") != std::string::npos) {
    ResolvedPath apk_out;
    if (TryResolveApk(Normalize(guest_path), apk_out) == 1) { out = std::move(apk_out); return 0; }
  }
  if (guest_path.size() > 4096) return -ENAMETOOLONG_;
  if (!ResolveOnce(guest_path, follow, out, 0)) {
    // Distinguish "not there" from "not allowed": only the trees we own are
    // visible at all.
    std::string host;
    return HostBacking(Normalize(guest_path), host) ? -ENOENT_ : -EACCES_;
  }
  if (out.kind == ResolvedPath::Kind::Symlink && follow)
    return ResolveOnce(out.target, true, out, 1) ? 0 : -ENOENT_;
  return 0;
}


void AddSyntheticFile(const std::string& guest, std::function<std::string()> reader) {
  Syn().files[Normalize(guest)] = SyntheticFile{std::move(reader)};
}

void AddSyntheticDir(const std::string& guest, std::vector<std::string> children) {
  Syn().dirs[Normalize(guest)] = SyntheticDir{std::move(children)};
}

void AddSymlink(const std::string& guest, const std::string& target) {
  Syn().links[Normalize(guest)] = Normalize(target);
}

void AddDevice(const std::string& guest, const std::string& device) {
  Syn().devices[Normalize(guest)] = device;
}

// The nodes every Android process finds already present.  A dynamic /proc
// provider (registered later by the file layer) takes precedence, because
// ResolveDynamic runs before ResolveSynthetic; these are the floor, not the
// ceiling, and exist so that /proc/self/maps answers something sane even
// before that provider is written.
void InstallDefaultNodes() {
  // /dev: the four character devices bionic and the linker open by name.
  for (const char* device : {"null", "zero", "full", "random", "urandom"})
    AddDevice(std::string("/dev/") + device, device);

  // /proc/self/{maps,cmdline}.  The readers close over nothing: they ask the
  // process and the address space for their content at read time, which is
  // also what makes them reflect later mappings.
  AddSyntheticFile("/proc/self/maps", [] { return vmm::MapsText(); });
  AddSyntheticFile("/proc/self/cmdline", [] {
    std::string out;
    for (const std::string& arg : Process::Get().argv) {
      out += arg;
      out.push_back('\0');
    }
    // Unity's Android player reads /proc/<pid>/cmdline for its command line.
    // The null display manager disables the statically linked Swappy frame
    // pacing, whose Java-side Choreographer has no counterpart here and would
    // otherwise block the first swap forever.
    if (Process::Get().program_name.find("phigros_main") != std::string::npos)
      out += "-android-device-use-null-display-manager";
    if (!out.empty()) out.push_back('\0');
    return out;
  });
  // Same content under the concrete pid: the engine formats "/proc/%d/cmdline".
  {
    const std::string pid_cmdline = "/proc/" + std::to_string(GuestPid()) + "/cmdline";
    AddSyntheticFile(pid_cmdline, [pid_cmdline] {
      std::string out;
      for (const std::string& arg : Process::Get().argv) {
        out += arg;
        out.push_back('\0');
      }
      if (Process::Get().program_name.find("phigros_main") != std::string::npos)
        out += "-android-device-use-null-display-manager";
      if (!out.empty()) out.push_back('\0');
      std::fprintf(stderr, "[phx] proc: read %s (%zu bytes)\n", pid_cmdline.c_str(), out.size());
      return out;
    });
  }
  AddSyntheticFile("/proc/self/comm", [] { return Process::Get().program_name + "\n"; });
  AddSyntheticFile("/proc/self/status", [] {
    const Process& process = Process::Get();
    std::string out = "Name:\t" + process.program_name + "\n";
    out += "State:\tR (running)\n";
    out += "Tgid:\t1000\nPid:\t1000\nPPid:\t1\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\n";
    return out;
  });
  // bionic's abort() and pthread_getattr_np() read /proc/self/stat: the latter parses field 28
  // (startstack) and then looks for a mapping that contains it, so the value has to be real.
  AddSyntheticFile("/proc/self/stat", [] {
    const Process& process = Process::Get();
    char fields[512];
    std::snprintf(fields, sizeof fields,
                  "1000 (%s) R 1 1000 1000 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 1 0 "
                  "0 0 0 0 %llu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0",
                  process.program_name.c_str(), (unsigned long long)vmm::StackStart());
    return std::string(fields) + "\n";
  });
  AddSyntheticFile("/proc/version", [] {
    return std::string("Linux version 6.1.0-android14 (phigros-linux) #1 SMP PREEMPT\n");
  });
  AddSyntheticFile("/proc/self/auxv", [] {
    std::string out;
    for (const auto& [key, value] : StartImageInfo().auxv) {
      out.append(reinterpret_cast<const char*>(&key), sizeof key);
      out.append(reinterpret_cast<const char*>(&value), sizeof value);
    }
    return out;
  });
  AddSyntheticFile("/proc/sys/kernel/osrelease", [] { return std::string("6.1.0-android14\n"); });
  AddSyntheticFile("/proc/sys/vm/overcommit_memory", [] { return std::string("0\n"); });
  // /proc/cpuinfo: libunity parses this to decide its job-worker count and its
  // big.LITTLE topology ("SystemInfo CPU = ..., Cores = N", "ARM big.LITTLE
  // configuration: X big (mask: ...)").  A single "processor : 0" entry made it
  // report Cores = 1 while the host has more, so the engine built a one-worker
  // job system.  Emit one block per guest CPU with the fields a real arm64
  // kernel publishes; PHX_CPUS (default: GuestCpuCount()) overrides the count.
  AddSyntheticFile("/proc/cpuinfo", [] {
    unsigned long long cores = 0;
    if (const char* cap = ::getenv("PHX_CPUS")) cores = ::strtoull(cap, nullptr, 10);
    if (cores == 0) cores = (unsigned long long)GuestCpuCount();
    if (cores == 0 || cores > 32) cores = 1;
    std::string out;
    char block[512];
    for (unsigned long long i = 0; i < cores; ++i) {
      // Same values a modern Android arm64 kernel reports; the part number
      // 0xd0c is Neoverse-N1, which is what the emulator's host really is.
      ::snprintf(block, sizeof block,
                 "processor\t: %llu\n"
                 "BogoMIPS\t: 50.00\n"
                 "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp "
                 "cpuid asimdrdm lrcpc dcpop asimddp\n"
                 "CPU implementer\t: 0x41\n"
                 "CPU architecture: 8\n"
                 "CPU variant\t: 0x1\n"
                 "CPU part\t: 0xd0c\n"
                 "CPU revision\t: 1\n"
                 "\n",
                 i);
      out += block;
    }
    return out;
  });

  // /sys/devices/system/cpu: libunity probes these for /proc-free topology and
  // for its frequency governor sample (cpu_capacity, cpufreq/cpuinfo_max_freq).
  // Without synthetic nodes those reads leaked straight through to the host's
  // 16-CPU sysfs and were re-issued hundreds of times per run.
  {
    unsigned long long cores = 0;
    if (const char* cap = ::getenv("PHX_CPUS")) cores = ::strtoull(cap, nullptr, 10);
    if (cores == 0) cores = (unsigned long long)GuestCpuCount();
    if (cores == 0 || cores > 32) cores = 1;
    auto range = [cores](unsigned long long from) {
      std::string out;
      for (unsigned long long i = from; i < cores; ++i) {
        if (!out.empty()) out += ',';
        out += std::to_string(i);
      }
      return out + "\n";
    };
    AddSyntheticFile("/sys/devices/system/cpu/possible", [range] { return range(0); });
    AddSyntheticFile("/sys/devices/system/cpu/present", [range] { return range(0); });
    AddSyntheticFile("/sys/devices/system/cpu/online", [range] { return range(0); });
    AddSyntheticFile("/sys/devices/system/cpu/kernel_max", [cores] { return std::to_string(cores - 1) + "\n"; });
    std::vector<std::string> cpu_children;
    std::vector<std::string> cpufreq_children = {"cpuinfo_max_freq", "cpuinfo_min_freq",
                                                 "scaling_cur_freq", "scaling_max_freq",
                                                 "scaling_min_freq", "scaling_governor",
                                                 "scaling_available_governors", "scaling_driver"};
    for (unsigned long long i = 0; i < cores; ++i) {
      const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(i);
      cpu_children.push_back("cpu" + std::to_string(i));
      AddSyntheticDir(base, {"cpufreq", "topology"});
      AddSyntheticFile(base + "/cpu_capacity", [] { return std::string("1024\n"); });
      AddSyntheticFile(base + "/online", [] { return std::string("1\n"); });
      AddSyntheticDir(base + "/cpufreq", cpufreq_children);
      AddSyntheticFile(base + "/cpufreq/cpuinfo_max_freq", [] { return std::string("2800000\n"); });
      AddSyntheticFile(base + "/cpufreq/cpuinfo_min_freq", [] { return std::string("300000\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_cur_freq", [] { return std::string("1800000\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_max_freq", [] { return std::string("2800000\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_min_freq", [] { return std::string("300000\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_governor", [] { return std::string("schedutil\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_available_governors", [] { return std::string("schedutil performance powersave\n"); });
      AddSyntheticFile(base + "/cpufreq/scaling_driver", [] { return std::string("cpu-freq\n"); });
      AddSyntheticDir(base + "/topology", {"core_id", "core_siblings", "core_siblings_list",
                                          "physical_package_id", "thread_siblings",
                                          "thread_siblings_list"});
      AddSyntheticFile(base + "/topology/core_id", [i] { return std::to_string(i) + "\n"; });
      AddSyntheticFile(base + "/topology/physical_package_id", [] { return std::string("0\n"); });
      AddSyntheticFile(base + "/topology/core_siblings", [] { return std::string("ff\n"); });
      AddSyntheticFile(base + "/topology/thread_siblings", [i] { return std::to_string(1ull << (i % 8)) + "\n"; });
      AddSyntheticFile(base + "/topology/core_siblings_list", [range] { return range(0); });
      AddSyntheticFile(base + "/topology/thread_siblings_list", [i] { return std::to_string(i) + "\n"; });
    }
    AddSyntheticDir("/sys/devices/system/cpu", cpu_children);
  }

  // /proc/meminfo: Unity, il2cpp's GC and the Addressables caches all size their
  // budgets from here.  Reporting the host's 16 GiB makes them reserve multi-GiB
  // arenas; PHX_FAKE_RAM_MB (see FillSysinfo) presents a phone instead.
  AddSyntheticFile("/proc/meminfo", [] {
    unsigned long long total_mb = 0;
    if (const char* cap = ::getenv("PHX_FAKE_RAM_MB")) total_mb = std::strtoull(cap, nullptr, 10);
    if (total_mb == 0) {
      struct sysinfo si {};
      if (::sysinfo(&si) == 0) total_mb = (unsigned long long)si.totalram * si.mem_unit / (1024ull * 1024ull);
    }
    if (total_mb == 0) total_mb = 4096;
    const unsigned long long total_kb = total_mb * 1024ull;
    char buf[1024];
    std::snprintf(buf, sizeof buf,
                  "MemTotal:       %llu kB\n"
                  "MemFree:        %llu kB\n"
                  "MemAvailable:   %llu kB\n"
                  "Buffers:               0 kB\n"
                  "Cached:          %llu kB\n"
                  "SwapTotal:             0 kB\n"
                  "SwapFree:              0 kB\n"
                  "Dirty:                 0 kB\n"
                  "Writeback:             0 kB\n"
                  "Shmem:                 0 kB\n"
                  "Slab:                  0 kB\n"
                  "SReclaimable:          0 kB\n"
                  "SUnreclaim:            0 kB\n"
                  "PageTables:            0 kB\n"
                  "VmallocTotal:          0 kB\n"
                  "VmallocUsed:           0 kB\n"
                  "CmaTotal:              0 kB\n"
                  "CmaFree:               0 kB\n",
                  total_kb, total_kb / 2, total_kb / 2, total_kb / 4);
    return std::string(buf);
  });

  // /proc/self/exe points at the image that was loaded (not the interpreter:
  // that is what the kernel reports).
  if (!StartImageInfo().exec_path.empty()) AddSymlink("/proc/self/exe", StartImageInfo().exec_path);
  AddSymlink("/proc/self/cwd", "/");
  AddSymlink("/proc/self/root", "/");
}

void SetDynamicDir(const std::string& prefix, DynamicResolver resolver) {
  std::lock_guard<std::mutex> held(DynamicLock());
  const std::string normalized = Normalize(prefix);
  for (auto& entry : Dynamics())
    if (entry.prefix == normalized) {
      entry.resolver = std::move(resolver);
      return;
    }
  Dynamics().push_back(Dynamic{normalized, std::move(resolver)});
}

std::string GuestToHost(const std::string& guest_path) {
  ResolvedPath resolved;
  if (ResolvePath(guest_path, true, resolved) != 0) return {};
  return resolved.kind == ResolvedPath::Kind::Host ? resolved.host : std::string();
}

void LoadLinkerConfig() {
  std::vector<std::string> paths;
  // ${LIB} inside a config means the library directory of the ABI; on arm64
  // Android that is lib64.  (The arm64 bundle uses an extra /arm64 subdirectory
  // for the real libraries, which the file itself names.)
  const std::string config = Sysroot() + "/system/etc/ld.config.arm64.txt";
  std::ifstream in(config);
  if (in) {
    std::string line;
    bool in_default = false;
    while (std::getline(in, line)) {
      const std::string trimmed = LTrim(RTrim(line));
      if (trimmed.empty() || trimmed[0] == '#') continue;
      if (trimmed.front() == '[') {
        // [system] is the section the platform namespace is built from.
        in_default = trimmed == "[system]";
        continue;
      }
      if (!in_default) continue;
      const size_t eq = trimmed.find('=');
      if (eq == std::string::npos) continue;
      std::string key = RTrim(LTrim(trimmed.substr(0, eq)));
      std::string value = LTrim(trimmed.substr(eq + 1));
      const bool append = key.size() > 1 && key.compare(key.size() - 2, 2, "+=") == 0;
      if (append) {
        key = RTrim(key.substr(0, key.size() - 2));
      } else if (key.size() > 1 && key.back() == ':') {
        key.pop_back();
        key = RTrim(key);
      }
      if (key != "namespace.default.search.paths" && key != "namespace.default.permitted.paths") continue;
      std::vector<std::string> values = SplitList(ExpandVariables(value, "lib64"));
      if (append) {
        paths.insert(paths.end(), values.begin(), values.end());
      } else {
        paths = std::move(values);
      }
    }
  }
  if (paths.empty()) {
    // No config (or an unparsable one): the stock arm64 layout.
    paths = {"/system/lib64/arm64", "/system/lib64"};
  }
  std::lock_guard<std::mutex> held(LibraryLock());
  LibraryPaths() = std::move(paths);
}

std::vector<std::string> LibrarySearchPaths(const std::string& guest_program) {
  std::vector<std::string> out;
  {
    std::lock_guard<std::mutex> held(LibraryLock());
    out = LibraryPaths();
  }
  // A library in the same directory as the program wins, as in Android's
  // "search the caller's directory first" rule for the default namespace.
  const std::string directory = DirName(guest_program);
  if (!directory.empty() && directory != "/") out.insert(out.begin(), directory);
  return out;
}

}  // namespace phx
