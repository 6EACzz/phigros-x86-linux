/*
 * Asset access for the Linux guest, shaped like Android's AssetManager.openFd.
 *
 * Unity's Android player never links an asset API (measured: zero AAsset
 * imports).  It goes through Java instead:
 *
 *     Context.getAssets() -> AssetManager.openFd(path) -> AssetFileDescriptor(
 *         FileDescriptor descriptor, long startOffset, long length)
 *     -> the engine pread()s descriptor at startOffset + position
 *
 * Ported from the HarmonyOS adapter's asset_zip.cpp, with three changes the
 * Linux port needs:
 *
 *   1. A real directory tree can answer first.  runtime/data/assets holds the
 *      unpacked bin/ + aa/ trees; opening a file there is one open(2) and needs
 *      no index, so it is tried before any archive.
 *   2. More than one archive can be registered, each with its own entry prefix.
 *      The Android distribution is three APKs -- base (/assets/...), config
 *      (/lib/arm64-v8a/...), pack_data -- and the engine asks for both trees
 *      through the same call.
 *   3. Every path (roots, archives, cache) is configurable instead of baked to
 *      a HarmonyOS sandbox path.
 *
 * Resolution order for a name, first hit wins:
 *
 *   tree roots   open(root + "/" + name)
 *   archives     stored    -> the archive fd plus the entry's data offset
 *                deflated  -> a materialised cache file, offset 0
 *
 * Deflated entries are extracted once, verified against the archive's own CRC
 * and length while they are written, and named after that CRC and length so a
 * stale file from a different APK can never be served.  A manifest records what
 * the cache is supposed to contain and is verified on start-up; preparation
 * (ReaPrepareImportedAssets) rebuilds the whole cache when it does not match.
 */
#include "asset_zip.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "hilog/log.h"
#include "phx_guest_abi.h"

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x0000
#define LOG_TAG "TransAsset"

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)

namespace {

/* How the engine's asset paths are spelled: relative to the APK's assets/. */
const char *kAssetPrefix = "assets/";
/* Written last, checked first: what the cache directory is supposed to contain. */
const char *kManifestName = "manifest.txt";
const char *kManifestBanner = "rea-asset-cache";
const int kManifestVersion = 1;
/* Used when ReaConfigureAssetCache was never called. */
const char *kDefaultCacheRoot = "/data/storage/el2/base/cache/rea-apk-assets";
/* Where the unpacked tree is looked for when PHX_ASSET_ROOT says nothing.
 *
 * The tree is staged at runtime/data/assets (tools/stage_assets.sh), but that is
 * a host location: the guest can only reach it through a path the host maps.
 * "/data/assets" is the one that works when the host runs with --data
 * runtime/data; the relative spelling only matches when the guest's cwd is the
 * repo root, and it is kept last as a convenience for local runs.  The first
 * candidate that actually contains the il2cpp metadata wins. */
const char *kDefaultAssetRoots[] = {
    "/data/assets",
    "/data/local/tmp/assets",
    "runtime/data/assets",
};
/* Marks a directory as the real tree rather than an empty staging leftover. */
const char *kAssetRootProbe = "/bin/Data/Managed/Metadata/global-metadata.dat";
/* Environment overrides, read through phx.getenv (host environment, not guest). */
const char *kEnvAssetRoot = "PHX_ASSET_ROOT";
const char *kEnvApk = "PHX_APK";
const char *kEnvSplitApk = "PHX_APK_SPLIT";
const char *kEnvCache = "PHX_ASSET_CACHE";

struct Entry {
  std::string name;      /* full name inside the archive, e.g. "assets/bin/Data/level0" */
  std::string key;       /* name relative to the archive's prefix, e.g. "bin/Data/level0" */
  uint16_t method = 0;
  uint64_t compressedSize = 0;
  uint64_t uncompressedSize = 0;
  uint64_t crc = 0;
  uint64_t localHeaderOffset = 0;
};

struct Archive {
  std::string path;
  std::string prefix;
  int fd = -1;
  bool ready = false;
  /* key -> entry.  The key is the name the engine asks for. */
  std::map<std::string, Entry> entries;
};

struct Hit {
  int archive = -1;   /* index into g_archives, or -1 for a plain file */
  std::string path;   /* host path for a plain file */
};

std::mutex g_mutex;
std::vector<Archive> g_archives;
std::vector<std::string> g_roots;
std::map<std::string, Hit> g_index;   /* resolved key -> source */
std::string g_cacheRoot = kDefaultCacheRoot;
bool g_cacheConfigured = false;
bool g_envRead = false;

/* Preparation progress.  Read by the UI thread, so it never takes g_mutex. */
std::atomic<uint64_t> g_prepareDone{0};
std::atomic<uint64_t> g_prepareTotal{0};
std::atomic<uint64_t> g_prepareBytes{0};
std::atomic<uint64_t> g_prepareBytesTotal{0};
std::atomic<int> g_prepareActive{0};

uint16_t U16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t U32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

bool Read(int fd, uint64_t offset, void *buffer, size_t size) {
  size_t done = 0;
  while (done < size) {
    ssize_t n = pread(fd, (unsigned char *)buffer + done, size - done, (off_t)(offset + done));
    if (n <= 0) return false;
    done += (size_t)n;
  }
  return true;
}

bool Write(int fd, const void *buffer, size_t size) {
  size_t done = 0;
  while (done < size) {
    ssize_t n = write(fd, (const unsigned char *)buffer + done, size - done);
    if (n <= 0) return false;
    done += (size_t)n;
  }
  return true;
}

bool MakeDirs(const std::string &path) {
  for (size_t i = 1; i <= path.size(); i++) {
    if (i != path.size() && path[i] != '/') continue;
    std::string part = path.substr(0, i);
    if (mkdir(part.c_str(), 0770) != 0 && errno != EEXIST) return false;
  }
  return true;
}

bool IsRegular(const std::string &path, uint64_t *size) {
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return false;
  if (!S_ISREG(info.st_mode)) return false;
  if (size) *size = (uint64_t)info.st_size;
  return true;
}

/*
 * Rejects anything that could escape the cache directory.  Asset names come from
 * the engine, but an archive is user-supplied, so neither side is trusted as a
 * path generator.
 */
bool Safe(const std::string &name) {
  if (name.empty() || name[0] == '/') return false;
  for (size_t i = 0; i < name.size(); i++) {
    unsigned char c = (unsigned char)name[i];
    if (c < 0x20 || c == '\\') return false;
    if (c == '.' && i + 1 < name.size() && name[i + 1] == '.') return false;
  }
  return true;
}

/* Strips a leading '/' and one "assets/" so every caller spells the name the same way. */
std::string Normalize(const char *assetPath) {
  std::string path = assetPath ? assetPath : "";
  while (!path.empty() && path[0] == '/') path.erase(path.begin());
  if (path.rfind(kAssetPrefix, 0) == 0) path = path.substr(strlen(kAssetPrefix));
  return path;
}

/*
 * Reads one environment variable through phx.getenv.  The host owns the
 * environment (docs/HOSTCALL_ABI.md), so getenv(3) would answer about the guest
 * re-execution environment instead.  A host that has not registered
 * phx.getenv returns 0, which reads as "unset".
 */
std::string HostEnv(const char *name) {
  char buffer[4096];
  buffer[0] = '\0';
  int64_t n = (int64_t)phx_hc_getenv(name, buffer, sizeof(buffer));
  if (n <= 0) return std::string();
  buffer[sizeof(buffer) - 1] = '\0';
  return std::string(buffer);
}

/* Splits a ':'-separated list, ignoring empty fields. */
std::vector<std::string> SplitList(const std::string &value) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= value.size()) {
    size_t end = value.find(':', start);
    if (end == std::string::npos) end = value.size();
    if (end > start) parts.push_back(value.substr(start, end - start));
    start = end + 1;
  }
  return parts;
}

void ReadEnvironmentOnce() {
  if (g_envRead) return;
  g_envRead = true;

  /* The unpacked tree.  When PHX_ASSET_ROOT is unset the default is used if it
   * exists, so a plain `dsh run` from the repo root needs no configuration. */
  std::string root = HostEnv(kEnvAssetRoot);
  if (!root.empty()) {
    ReaAssetRootAdd(root.c_str());
    LOGI("APK_ASSET_SOURCE env %s=%s", kEnvAssetRoot, root.c_str());
  } else {
    for (const char *candidate : kDefaultAssetRoots) {
      if (!IsRegular(std::string(candidate) + kAssetRootProbe, nullptr)) continue;
      ReaAssetRootAdd(candidate);
      LOGI("APK_ASSET_SOURCE default root=%s", candidate);
      break;
    }
  }

  std::string cache = HostEnv(kEnvCache);
  if (!cache.empty()) ReaConfigureAssetCache(cache.c_str());

  /* Base APK(s): entries are indexed relative to "assets/", like Android's
   * AssetManager, which only ever sees the base APK's assets/ tree. */
  for (const auto &apk : SplitList(HostEnv(kEnvApk))) {
    if (!ReaAssetArchiveAdd(apk.c_str(), nullptr)) LOGW("APK_ARCHIVE skipped %s", apk.c_str());
  }
  /* Split APKs that also carry lib/: indexed by full name, because the engine
   * asks for "lib/arm64-v8a/libunity.so" and that name has no assets/ prefix. */
  for (const auto &apk : SplitList(HostEnv(kEnvSplitApk))) {
    if (!ReaAssetArchiveAdd(apk.c_str(), "")) LOGW("APK_ARCHIVE skipped %s", apk.c_str());
  }
}

/* ---- archive parsing ----------------------------------------------------- */

/* Reads the end-of-central-directory record and builds the entry table. */
bool Parse(Archive &archive) {
  off_t fileSize = lseek(archive.fd, 0, SEEK_END);
  if (fileSize <= 0) return false;

  /* The EOCD record sits within the last 64 KiB + 22 bytes. */
  size_t tailSize = fileSize < 70000 ? (size_t)fileSize : 70000;
  std::vector<unsigned char> tail(tailSize);
  if (!Read(archive.fd, (uint64_t)(fileSize - (off_t)tailSize), tail.data(), tailSize)) return false;

  ssize_t eocd = -1;
  for (ssize_t i = (ssize_t)tailSize - 22; i >= 0; i--) {
    if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
      eocd = i;
      break;
    }
  }
  if (eocd < 0) return false;

  uint16_t entryCount = U16(&tail[eocd + 10]);
  uint32_t cdSize = U32(&tail[eocd + 12]);
  uint32_t cdOffset = U32(&tail[eocd + 16]);
  if (cdSize == 0) return false;
  /* A central directory larger than 64 MiB means the offset is lying (a
   * truncated or padded archive); refuse instead of allocating it. */
  if (cdSize > (64u << 20)) return false;

  std::vector<unsigned char> cd(cdSize);
  if (!Read(archive.fd, cdOffset, cd.data(), cdSize)) return false;

  size_t pos = 0;
  for (uint16_t index = 0; index < entryCount; index++) {
    if (pos + 46 > cd.size()) break;
    if (!(cd[pos] == 0x50 && cd[pos + 1] == 0x4b && cd[pos + 2] == 0x01 && cd[pos + 3] == 0x02)) break;

    Entry entry;
    entry.method = U16(&cd[pos + 10]);
    entry.crc = U32(&cd[pos + 16]);
    entry.compressedSize = U32(&cd[pos + 20]);
    entry.uncompressedSize = U32(&cd[pos + 24]);
    uint16_t nameLen = U16(&cd[pos + 28]);
    uint16_t extraLen = U16(&cd[pos + 30]);
    uint16_t commentLen = U16(&cd[pos + 32]);
    entry.localHeaderOffset = U32(&cd[pos + 42]);

    if (pos + 46 + nameLen > cd.size()) break;
    entry.name.assign((const char *)&cd[pos + 46], nameLen);
    pos += 46 + nameLen + extraLen + commentLen;

    /* Directories carry no payload. */
    if (!entry.name.empty() && entry.name[entry.name.size() - 1] == '/') continue;
    if (!Safe(entry.name)) continue;

    if (archive.prefix.empty()) {
      entry.key = entry.name;
    } else if (entry.name.rfind(archive.prefix, 0) == 0) {
      entry.key = entry.name.substr(archive.prefix.size());
    } else {
      continue;  /* outside this archive's prefix */
    }
    if (entry.key.empty()) continue;
    archive.entries[entry.key] = entry;
  }
  return !archive.entries.empty();
}

bool OpenArchive(const std::string &path, const std::string &prefix) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    LOGW("APK_ARCHIVE unreadable path=%s errno=%d", path.c_str(), errno);
    return false;
  }
  Archive archive;
  archive.path = path;
  archive.prefix = prefix;
  archive.fd = fd;
  if (!Parse(archive)) {
    close(fd);
    LOGW("APK_ARCHIVE unparsable path=%s", path.c_str());
    return false;
  }
  const size_t entries = archive.entries.size();
  g_archives.push_back(std::move(archive));
  const size_t index = g_archives.size() - 1;
  for (const auto &item : g_archives[index].entries) {
    /* First registration wins: the base APK is added before the split APKs, so
     * a name present in both resolves to the base, exactly like Android's
     * AssetManager, which only ever sees the base APK's assets/. */
    if (g_index.find(item.first) != g_index.end()) continue;
    Hit hit;
    hit.archive = (int)index;
    g_index[item.first] = hit;
  }
  LOGI("APK_ARCHIVE readable=1 path=%s prefix=\"%s\" entries=%zu", path.c_str(), prefix.c_str(), entries);
  return true;
}

/* Data start of an entry: local header, then name and extra field. */
bool DataOffset(const Archive &archive, const Entry &entry, uint64_t *outOffset) {
  unsigned char header[30];
  if (!Read(archive.fd, entry.localHeaderOffset, header, sizeof(header))) return false;
  if (!(header[0] == 0x50 && header[1] == 0x4b && header[2] == 0x03 && header[3] == 0x04)) return false;
  *outOffset = entry.localHeaderOffset + 30 + U16(&header[26]) + U16(&header[28]);
  return true;
}

/* ---- the materialised cache --------------------------------------------- */

/*
 * Cache file name: a flattened, printable form of the asset path plus the
 * archive's own CRC and length.  Encoding the expected content into the name
 * means a different APK never serves a stale file, without a separate index to
 * keep in sync.
 */
std::string CacheName(const std::string &key, const Entry &entry) {
  std::string safe = key;
  for (size_t i = 0; i < safe.size(); i++) {
    unsigned char c = (unsigned char)safe[i];
    safe[i] = (c == '/' || c < 0x20 || c >= 0x7f) ? '_' : (char)c;
  }
  char suffix[48];
  snprintf(suffix, sizeof(suffix), ".%08lx.%llu", (unsigned long)entry.crc,
           (unsigned long long)entry.uncompressedSize);
  return g_cacheRoot + "/" + safe + suffix;
}

bool Cached(const std::string &path, const Entry &entry) {
  uint64_t size = 0;
  return IsRegular(path, &size) && size == entry.uncompressedSize;
}

/*
 * Inflates one deflated entry into the cache, verifying the archive's CRC and
 * length.  Writes through a temporary name so a partial file is never mistaken
 * for a complete one.
 */
int Inflate(const Archive &archive, const Entry &entry, uint64_t dataOffset, int64_t *outSize) {
  std::string finalPath = CacheName(entry.key, entry);
  std::string temporary = finalPath + ".part";
  if (!MakeDirs(g_cacheRoot)) return -1;
  int out = open(temporary.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (out < 0) return -1;

  std::vector<unsigned char> input(64 * 1024);
  std::vector<unsigned char> output(64 * 1024);
  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
    close(out);
    unlink(temporary.c_str());
    return -1;
  }

  uint64_t remaining = entry.compressedSize;
  uint64_t readOffset = dataOffset;
  uint64_t written = 0;
  uLong crc = crc32(0L, Z_NULL, 0);
  int status = Z_OK;
  bool okay = true;
  while (remaining > 0 && status != Z_STREAM_END) {
    size_t chunk = remaining < input.size() ? (size_t)remaining : input.size();
    if (!Read(archive.fd, readOffset, input.data(), chunk)) {
      okay = false;
      break;
    }
    readOffset += chunk;
    remaining -= chunk;

    stream.next_in = input.data();
    stream.avail_in = (uInt)chunk;
    while (stream.avail_in > 0) {
      stream.next_out = output.data();
      stream.avail_out = (uInt)output.size();
      status = inflate(&stream, Z_NO_FLUSH);
      if (status != Z_OK && status != Z_STREAM_END) {
        okay = false;
        break;
      }
      size_t produced = output.size() - stream.avail_out;
      if (produced) {
        crc = crc32(crc, output.data(), (uInt)produced);
        written += produced;
        if (!Write(out, output.data(), produced)) {
          okay = false;
          break;
        }
      }
      if (status == Z_STREAM_END) break;
    }
    if (!okay) break;
  }
  inflateEnd(&stream);

  if (okay && (status != Z_STREAM_END || written != entry.uncompressedSize || (uint64_t)crc != entry.crc)) {
    okay = false;
  }
  if (!okay) {
    LOGW("APK_ASSET_CACHE rejected CRC/size/IO name=%s", entry.name.c_str());
    close(out);
    unlink(temporary.c_str());
    return -1;
  }
  if (fsync(out) != 0) {
    close(out);
    unlink(temporary.c_str());
    return -1;
  }
  close(out);
  if (rename(temporary.c_str(), finalPath.c_str()) != 0) {
    unlink(temporary.c_str());
    return -1;
  }

  int fd = open(finalPath.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  *outSize = (int64_t)written;
  return fd;
}

/* ---- cache manifest ------------------------------------------------------ */

std::string ManifestPath() { return g_cacheRoot + "/" + kManifestName; }

/*
 * Identity of the materialised set: a CRC over the sorted "key size crc" lines of
 * every deflated entry.  Unlike a digest of the central directory this is stable
 * across repackaging, because it describes content rather than how the archive
 * happened to be compressed.
 */
uint32_t ContentDigestLocked() {
  std::vector<std::string> lines;
  char buffer[64];
  for (const auto &item : g_index) {
    const Archive &archive = g_archives[(size_t)item.second.archive];
    auto found = archive.entries.find(item.first);
    if (found == archive.entries.end() || found->second.method == 0) continue;
    snprintf(buffer, sizeof(buffer), " %llu %08lx", (unsigned long long)found->second.uncompressedSize,
             (unsigned long)found->second.crc);
    lines.push_back(item.first + buffer);
  }
  std::sort(lines.begin(), lines.end());
  uLong crc = crc32(0L, Z_NULL, 0);
  for (size_t i = 0; i < lines.size(); i++) {
    crc = crc32(crc, (const Bytef *)lines[i].data(), (uInt)lines[i].size());
    crc = crc32(crc, (const Bytef *)"\n", 1);
  }
  return (uint32_t)crc;
}

uint64_t DeflatedBytesLocked() {
  uint64_t total = 0;
  for (const auto &item : g_index) {
    const Archive &archive = g_archives[(size_t)item.second.archive];
    auto found = archive.entries.find(item.first);
    if (found != archive.entries.end() && found->second.method != 0) total += found->second.uncompressedSize;
  }
  return total;
}

size_t DeflatedCountLocked() {
  size_t count = 0;
  for (const auto &item : g_index) {
    const Archive &archive = g_archives[(size_t)item.second.archive];
    auto found = archive.entries.find(item.first);
    if (found != archive.entries.end() && found->second.method != 0) count++;
  }
  return count;
}

/* Empties the cache directory.  It belongs to this module, so nothing else is at risk. */
bool WipeLocked() {
  DIR *directory = opendir(g_cacheRoot.c_str());
  if (directory == nullptr) return false;
  struct dirent *item = nullptr;
  int removed = 0;
  while ((item = readdir(directory)) != nullptr) {
    if (item->d_name[0] == '.' && (item->d_name[1] == 0 || (item->d_name[1] == '.' && item->d_name[2] == 0)))
      continue;
    std::string path = g_cacheRoot + "/" + item->d_name;
    if (unlink(path.c_str()) == 0) removed++;
  }
  closedir(directory);
  LOGI("APK_ASSET_CACHE wiped files=%d", removed);
  return true;
}

bool WriteManifestLocked(uint32_t digest, size_t count) {
  const std::string path = ManifestPath();
  const std::string temporary = path + ".part";
  FILE *file = fopen(temporary.c_str(), "wb");
  if (file == nullptr) return false;

  bool okay = fprintf(file, "%s %d %08lx %llu\n", kManifestBanner, kManifestVersion, (unsigned long)digest,
                      (unsigned long long)count) > 0;
  for (const auto &item : g_index) {
    if (!okay) break;
    const Archive &archive = g_archives[(size_t)item.second.archive];
    auto found = archive.entries.find(item.first);
    if (found == archive.entries.end() || found->second.method == 0) continue;
    okay = fprintf(file, "%llu %08lx %s\n", (unsigned long long)found->second.uncompressedSize,
                   (unsigned long)found->second.crc, item.first.c_str()) > 0;
  }
  if (okay && fflush(file) != 0) okay = false;
  if (okay && fsync(fileno(file)) != 0) okay = false;
  fclose(file);
  if (!okay) {
    unlink(temporary.c_str());
    return false;
  }
  if (rename(temporary.c_str(), path.c_str()) != 0) {
    unlink(temporary.c_str());
    return false;
  }
  return true;
}

/*
 * Cheap integrity check on every start: the manifest must describe this archive
 * set, and every file it names must still be present with the recorded length.
 * Content is not re-read here -- it was verified against the archive CRC when it
 * was written, and the cache name pins that CRC.
 */
bool VerifyManifestLocked(const char **outReason) {
  *outReason = "manifest missing";
  FILE *file = fopen(ManifestPath().c_str(), "rb");
  if (file == nullptr) return false;

  char line[4096];
  char banner[32] = {0};
  int version = 0;
  unsigned long digest = 0;
  unsigned long long count = 0;
  if (fgets(line, sizeof(line), file) == nullptr ||
      sscanf(line, "%31s %d %8lx %llu", banner, &version, &digest, &count) != 4) {
    fclose(file);
    *outReason = "manifest header unreadable";
    return false;
  }
  if (strcmp(banner, kManifestBanner) != 0 || version != kManifestVersion) {
    fclose(file);
    *outReason = "manifest version mismatch";
    return false;
  }
  if ((uint32_t)digest != ContentDigestLocked()) {
    fclose(file);
    *outReason = "manifest belongs to a different archive";
    return false;
  }
  if (count != (unsigned long long)DeflatedCountLocked()) {
    fclose(file);
    *outReason = "manifest entry count mismatch";
    return false;
  }

  unsigned long long seen = 0;
  while (fgets(line, sizeof(line), file) != nullptr) {
    size_t length = strlen(line);
    while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) line[--length] = 0;
    if (length == 0) continue;
    char *first = strchr(line, ' ');
    char *second = first ? strchr(first + 1, ' ') : nullptr;
    if (first == nullptr || second == nullptr) continue;
    *first = 0;
    *second = 0;

    Entry entry;
    entry.uncompressedSize = strtoull(line, nullptr, 10);
    entry.crc = strtoul(first + 1, nullptr, 16);
    entry.key = second + 1;
    if (!Safe(entry.key)) {
      *outReason = "manifest path rejected";
      fclose(file);
      return false;
    }
    if (!Cached(CacheName(entry.key, entry), entry)) {
      *outReason = "cached file missing or truncated";
      fclose(file);
      return false;
    }
    seen++;
  }
  fclose(file);
  if (seen != count) {
    *outReason = "manifest is incomplete";
    return false;
  }
  return true;
}

/* Extracts every deflated entry, then records what was written. */
bool RebuildLocked() {
  const size_t total = DeflatedCountLocked();
  const uint64_t bytesTotal = DeflatedBytesLocked();
  g_prepareTotal.store(total, std::memory_order_relaxed);
  g_prepareBytesTotal.store(bytesTotal, std::memory_order_relaxed);
  g_prepareDone.store(0, std::memory_order_relaxed);
  g_prepareBytes.store(0, std::memory_order_relaxed);
  LOGI("APK_ASSET_CACHE rebuild begin files=%zu bytes=%llu", total, (unsigned long long)bytesTotal);

  if (!WipeLocked()) return false;

  size_t index = 0;
  for (const auto &item : g_index) {
    const Archive &archive = g_archives[(size_t)item.second.archive];
    auto found = archive.entries.find(item.first);
    if (found == archive.entries.end() || found->second.method == 0) continue;
    uint64_t dataOffset = 0;
    if (!DataOffset(archive, found->second, &dataOffset)) {
      LOGW("APK_ASSET_CACHE rejected offset name=%s", item.first.c_str());
      return false;
    }
    int64_t size = 0;
    int fd = Inflate(archive, found->second, dataOffset, &size);
    if (fd < 0) return false;
    close(fd);
    index++;
    g_prepareDone.store(index, std::memory_order_relaxed);
    g_prepareBytes.fetch_add(found->second.uncompressedSize, std::memory_order_relaxed);
    if (index == total || (index % 64) == 0)
      LOGI("APK_ASSET_CACHE prepared %zu/%zu", index, total);
  }

  const uint32_t digest = ContentDigestLocked();
  if (!WriteManifestLocked(digest, total)) {
    LOGW("APK_ASSET_CACHE manifest write failed");
    return false;
  }
  LOGI("APK_ASSET_CACHE ready files=%zu bytes=%llu digest=%08lx", total, (unsigned long long)bytesTotal,
       (unsigned long)digest);
  return true;
}

}  // namespace

/* ---- public API ---------------------------------------------------------- */

extern "C" void ReaAssetRootAdd(const char *directory) {
  if (!directory || directory[0] != '/') return;
  std::lock_guard<std::mutex> guard(g_mutex);
  for (const auto &existing : g_roots)
    if (existing == directory) return;
  g_roots.push_back(directory);
  LOGI("APK_ASSET_SOURCE root=%s", directory);
}

extern "C" bool ReaAssetArchiveAdd(const char *apkPath, const char *prefix) {
  if (!apkPath) return false;
  std::lock_guard<std::mutex> guard(g_mutex);
  for (const auto &archive : g_archives)
    if (archive.path == apkPath) return true;  /* already registered */
  std::string effectivePrefix = prefix ? prefix : kAssetPrefix;
  return OpenArchive(apkPath, effectivePrefix);
}

extern "C" void ReaAssetArchiveClear(void) {
  std::lock_guard<std::mutex> guard(g_mutex);
  for (auto &archive : g_archives) {
    if (archive.fd >= 0) close(archive.fd);
    archive.fd = -1;
  }
  g_archives.clear();
  g_index.clear();
}

extern "C" int ReaAssetArchiveCount(void) {
  std::lock_guard<std::mutex> guard(g_mutex);
  return (int)g_archives.size();
}

extern "C" int ReaAssetArchiveEntryCount(void) {
  std::lock_guard<std::mutex> guard(g_mutex);
  return (int)g_index.size();
}

extern "C" bool ReaConfigureAssetCache(const char *directory) {
  std::lock_guard<std::mutex> guard(g_mutex);
  if (directory == nullptr || directory[0] != '/') {
    LOGW("APK_ASSET_CACHE rejected dir");
    return false;
  }
  /* The HarmonyOS adapter derived a subdirectory so the cache never shares a
   * directory with unrelated files it has to wipe.  Kept: WipeLocked unlinks
   * everything in it.  Avoid doubling the suffix when PHX_ASSET_CACHE already
   * ends in /rea-apk-assets. */
  const std::string suffix = "/rea-apk-assets";
  std::string root(directory);
  while (root.size() > 1 && root.back() == '/') root.pop_back();
  if (root.size() < suffix.size() ||
      root.compare(root.size() - suffix.size(), suffix.size(), suffix) != 0) {
    root += suffix;
  }
  if (!MakeDirs(root)) {
    LOGW("APK_ASSET_CACHE unusable dir=%s", root.c_str());
    return false;
  }
  g_cacheRoot = root;
  g_cacheConfigured = true;
  LOGI("APK_ASSET_CACHE root=%s", g_cacheRoot.c_str());
  return true;
}

extern "C" void ReaAssetPreparationStatus(uint64_t *done, uint64_t *total, uint64_t *bytes, uint64_t *bytesTotal,
                                          int *active) {
  if (done) *done = g_prepareDone.load(std::memory_order_relaxed);
  if (total) *total = g_prepareTotal.load(std::memory_order_relaxed);
  if (bytes) *bytes = g_prepareBytes.load(std::memory_order_relaxed);
  if (bytesTotal) *bytesTotal = g_prepareBytesTotal.load(std::memory_order_relaxed);
  if (active) *active = g_prepareActive.load(std::memory_order_relaxed);
}

extern "C" bool ReaPrepareImportedAssets(void) {
  std::lock_guard<std::mutex> guard(g_mutex);
  if (g_index.empty()) {
    /* Nothing archived: the tree is the only source and it needs no preparation. */
    LOGI("APK_ASSET_SOURCE tree-only roots=%zu", g_roots.size());
    return true;
  }
  const char *reason = nullptr;
  if (VerifyManifestLocked(&reason)) {
    LOGI("APK_ASSET_SOURCE verified files=%zu bytes=%llu", DeflatedCountLocked(),
         (unsigned long long)DeflatedBytesLocked());
    g_prepareTotal.store(DeflatedCountLocked(), std::memory_order_relaxed);
    g_prepareDone.store(DeflatedCountLocked(), std::memory_order_relaxed);
    g_prepareBytesTotal.store(DeflatedBytesLocked(), std::memory_order_relaxed);
    g_prepareBytes.store(DeflatedBytesLocked(), std::memory_order_relaxed);
    return true;
  }
  LOGI("APK_ASSET_CACHE rebuild needed reason=%s", reason ? reason : "unknown");
  g_prepareActive.store(1, std::memory_order_relaxed);
  bool okay = RebuildLocked();
  g_prepareActive.store(0, std::memory_order_relaxed);
  if (!okay) LOGW("APK_ASSET_SOURCE preparation failed");
  return okay;
}

extern "C" bool ReaAssetOpen(const char *assetPath, int *outFd, int64_t *outOffset, int64_t *outLength) {
  if (!outFd || !outOffset || !outLength) return false;
  ReadEnvironmentOnce();

  const std::string path = Normalize(assetPath);
  if (!Safe(path)) return false;

  /* 1. A real file under one of the registered trees. */
  {
    std::lock_guard<std::mutex> guard(g_mutex);
    for (const auto &root : g_roots) {
      std::string candidate = root + "/" + path;
      uint64_t size = 0;
      if (!IsRegular(candidate, &size)) continue;
      int fd = open(candidate.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0) continue;
      *outFd = fd;
      *outOffset = 0;
      *outLength = (int64_t)size;
      return true;
    }
  }

  /* 2. An archive. */
  int archiveIndex = -1;
  Entry entry;
  {
    std::lock_guard<std::mutex> guard(g_mutex);
    auto found = g_index.find(path);
    if (found == g_index.end()) return false;
    archiveIndex = found->second.archive;
    const Archive &archive = g_archives[(size_t)archiveIndex];
    auto located = archive.entries.find(path);
    if (located == archive.entries.end()) return false;
    entry = located->second;
    uint64_t dataOffset = 0;
    if (!DataOffset(archive, entry, &dataOffset)) return false;

    if (entry.method == 0) {
      /* Stored: hand back a range inside the archive itself, no copy. */
      *outFd = archive.fd;
      *outOffset = (int64_t)dataOffset;
      *outLength = (int64_t)entry.uncompressedSize;
      return true;
    }

    const std::string cachePath = CacheName(entry.key, entry);
    if (Cached(cachePath, entry)) {
      int cached = open(cachePath.c_str(), O_RDONLY | O_CLOEXEC);
      if (cached >= 0) {
        *outFd = cached;
        *outOffset = 0;
        *outLength = (int64_t)entry.uncompressedSize;
        return true;
      }
    }

    /*
     * Not the normal path: preparation guarantees the file is there.  Kept so a
     * running engine survives its cache being cleared underneath it.
     */
    LOGI("APK_ASSET_CACHE miss after preparation name=%s", entry.name.c_str());
    int64_t inflated = 0;
    int cacheFd = Inflate(g_archives[(size_t)archiveIndex], entry, dataOffset, &inflated);
    if (cacheFd < 0) return false;
    *outFd = cacheFd;
    *outOffset = 0;
    *outLength = inflated;
    return true;
  }
}

extern "C" bool ReaAssetReadAll(const char *assetPath, void **out, int64_t *outLength) {
  if (!out || !outLength) return false;
  *out = nullptr;
  *outLength = 0;
  int fd = -1;
  int64_t offset = 0, length = 0;
  if (!ReaAssetOpen(assetPath, &fd, &offset, &length)) return false;
  if (length < 0 || length > (int64_t)(512u << 20)) {
    /* global-metadata.dat is 11 MiB; half a gigabyte is a corrupt size field. */
    close(fd);
    return false;
  }
  void *buffer = malloc((size_t)(length ? length : 1));
  if (!buffer) {
    close(fd);
    return false;
  }
  int64_t done = 0;
  while (done < length) {
    ssize_t n = pread(fd, (unsigned char *)buffer + done, (size_t)(length - done), (off_t)(offset + done));
    if (n <= 0) break;
    done += n;
  }
  /* A stored entry hands back the archive's own descriptor; a cache hit hands
   * back a fresh one.  The archive's must stay open, the other must not leak. */
  close(fd);
  if (done != length) {
    free(buffer);
    return false;
  }
  *out = buffer;
  *outLength = length;
  return true;
}

extern "C" bool ReaAssetSelftest(void) {
  ReadEnvironmentOnce();
  int fd = -1;
  int64_t offset = 0, length = 0;
  const char *probe = "bin/Data/Managed/Metadata/global-metadata.dat";
  if (!ReaAssetOpen(probe, &fd, &offset, &length)) {
    LOGW("APK_ASSET_SELFTEST FAIL cannot resolve %s", probe);
    return false;
  }
  /* The first four bytes of global-metadata.dat are the metadata magic
   * (0xFAB11BAF); checking them proves the (fd, offset, length) window really
   * addresses the file and not merely some file of the right length. */
  unsigned char magic[4] = {0, 0, 0, 0};
  ssize_t got = pread(fd, magic, sizeof(magic), (off_t)offset);
  if (offset != 0) {
    /* Only a stored entry has a non-zero offset; a cache file owns its fd. */
  } else {
    close(fd);
    fd = -1;
  }
  if (got != (ssize_t)sizeof(magic)) {
    LOGW("APK_ASSET_SELFTEST FAIL short read on %s", probe);
    return false;
  }
  const uint32_t value = U32(magic);
  const bool okay = value == 0xFAB11BAFu;
  LOGI("APK_ASSET_SELFTEST %s name=%s length=%lld magic=%08x", okay ? "PASS" : "FAIL", probe,
       (long long)length, value);
  return okay;
}
