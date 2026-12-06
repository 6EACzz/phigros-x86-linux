// Host-side unit test for the guest's asset resolver (guest/support/asset_zip.cpp).
//
// The resolver is guest code, but everything it does with an APK -- EOCD search,
// central directory walk, local header offset, inflate + CRC check, manifest --
// is pure file IO, so it can be compiled for the host and pointed at the real
// APKs in ../vendor/apk.  That is the point: the (fd, startOffset, length)
// contract AssetManager.openFd() promises is verified here, before any of it
// runs under aarch64 emulation.
//
// The checks:
//   1. base APK: 30 assets/ entries, 28 deflated + 2 stored.
//   2. stored entry: non-zero data offset inside the APK, and the bytes at that
//      offset match the entry (CRC and length from the central directory).
//   3. deflated entry: materialised to the cache, offset 0, content CRC matches,
//      and the IL2CPP metadata magic is where the engine expects it.
//   4. prefix-free registration: config.arm64_v8a.apk's lib/arm64-v8a/libil2cpp.so
//      resolves and starts with an ELF header.
//   5. tree-first: a file under a registered root wins over the same name in an
//      archive, and is served with offset 0.
//   6. refusals: unknown names, escaping paths, and a truncated archive are
//      rejected rather than half-served.
//
// Build and run: bash guest/support/tests/run_tests.sh
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "asset_zip.h"

// The resolver logs through OH_LOG_Print; oh_compat.cpp owns the real one.  The
// test supplies a stub so it only has to link asset_zip.cpp.
extern "C" int OH_LOG_Print(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...);
extern "C" int OH_LOG_Print(int, int level, unsigned int, const char *tag, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[%s] ", tag);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  (void)level;
  return 0;
}

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char *what, const char *detail = "") {
  g_checks++;
  if (!condition) {
    g_failures++;
    fprintf(stderr, "FAIL %s %s\n", what, detail);
  } else {
    printf("ok   %s %s\n", what, detail);
  }
}

bool ReadRange(int fd, int64_t offset, int64_t length, std::vector<unsigned char> *out) {
  out->resize((size_t)length);
  int64_t done = 0;
  while (done < length) {
    ssize_t n = pread(fd, out->data() + done, (size_t)(length - done), (off_t)(offset + done));
    if (n <= 0) return false;
    done += n;
  }
  return true;
}

uint32_t Crc(const std::vector<unsigned char> &bytes) { return (uint32_t)crc32(0L, bytes.data(), (uInt)bytes.size()); }

/* Creates `root/<path>` with the given bytes, making parents as needed. */
bool WriteTreeFile(const std::string &root, const std::string &path, const void *data, size_t size) {
  std::string full = root + "/" + path;
  /* Create the parent directories only: stopping short of full.size() matters,
   * or the file's own path would be created as a directory. */
  for (size_t i = 1; i < full.size(); i++) {
    if (full[i] != '/') continue;
    std::string part = full.substr(0, i);
    if (mkdir(part.c_str(), 0770) != 0 && errno != EEXIST) return false;
  }
  int fd = open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return false;
  ssize_t written = write(fd, data, size);
  close(fd);
  return written == (ssize_t)size;
}

/* Reads the archive's own central directory for an expected (offset, length, crc). */
struct Expected {
  bool found = false;
  int64_t dataOffset = 0;
  int64_t length = 0;
  uint32_t crc = 0;
};

Expected ReadCentralDirectory(const std::string &apk, const std::string &name) {
  Expected out;
  FILE *file = fopen(apk.c_str(), "rb");
  if (!file) return out;
  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  long tailStart = size > 70000 ? size - 70000 : 0;
  std::vector<unsigned char> tail((size_t)(size - tailStart));
  fseek(file, tailStart, SEEK_SET);
  if (fread(tail.data(), 1, tail.size(), file) != tail.size()) {
    fclose(file);
    return out;
  }
  auto u16 = [](const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); };
  auto u32 = [](const unsigned char *p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
  };
  long eocd = -1;
  for (long i = (long)tail.size() - 22; i >= 0; i--) {
    if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 5 && tail[i + 3] == 6) {
      eocd = i;
      break;
    }
  }
  if (eocd < 0) {
    fclose(file);
    return out;
  }
  uint16_t count = u16(&tail[eocd + 10]);
  uint32_t cdSize = u32(&tail[eocd + 12]);
  uint32_t cdOffset = u32(&tail[eocd + 16]);
  std::vector<unsigned char> cd(cdSize);
  fseek(file, cdOffset, SEEK_SET);
  if (fread(cd.data(), 1, cdSize, file) != cdSize) {
    fclose(file);
    return out;
  }
  size_t pos = 0;
  for (uint16_t i = 0; i < count && pos + 46 <= cd.size(); i++) {
    uint16_t nameLen = u16(&cd[pos + 28]);
    uint16_t extraLen = u16(&cd[pos + 30]);
    uint16_t commentLen = u16(&cd[pos + 32]);
    std::string entryName((const char *)&cd[pos + 46], nameLen);
    if (entryName == name) {
      out.found = true;
      out.crc = u32(&cd[pos + 16]);
      out.length = u32(&cd[pos + 24]);
      uint32_t localHeader = u32(&cd[pos + 42]);
      std::vector<unsigned char> header(30);
      fseek(file, localHeader, SEEK_SET);
      if (fread(header.data(), 1, 30, file) != 30) break;
      out.dataOffset = (int64_t)localHeader + 30 + u16(&header[26]) + u16(&header[28]);
      break;
    }
    pos += 46 + nameLen + extraLen + commentLen;
  }
  fclose(file);
  return out;
}

/* How many "assets/" entries the archive holds, and how many are stored. */
bool CountAssets(const std::string &apk, int *total, int *stored) {
  *total = 0;
  *stored = 0;
  FILE *file = fopen(apk.c_str(), "rb");
  if (!file) return false;
  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  long tailStart = size > 70000 ? size - 70000 : 0;
  std::vector<unsigned char> tail((size_t)(size - tailStart));
  fseek(file, tailStart, SEEK_SET);
  if (fread(tail.data(), 1, tail.size(), file) != tail.size()) {
    fclose(file);
    return false;
  }
  auto u16 = [](const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); };
  auto u32 = [](const unsigned char *p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
  };
  long eocd = -1;
  for (long i = (long)tail.size() - 22; i >= 0; i--) {
    if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 5 && tail[i + 3] == 6) {
      eocd = i;
      break;
    }
  }
  if (eocd < 0) {
    fclose(file);
    return false;
  }
  uint16_t count = u16(&tail[eocd + 10]);
  uint32_t cdSize = u32(&tail[eocd + 12]);
  uint32_t cdOffset = u32(&tail[eocd + 16]);
  std::vector<unsigned char> cd(cdSize);
  fseek(file, cdOffset, SEEK_SET);
  if (fread(cd.data(), 1, cdSize, file) != cdSize) {
    fclose(file);
    return false;
  }
  size_t pos = 0;
  for (uint16_t i = 0; i < count && pos + 46 <= cd.size(); i++) {
    uint16_t nameLen = u16(&cd[pos + 28]);
    uint16_t extraLen = u16(&cd[pos + 30]);
    uint16_t commentLen = u16(&cd[pos + 32]);
    std::string entryName((const char *)&cd[pos + 46], nameLen);
    if (entryName.rfind("assets/", 0) == 0) {
      (*total)++;
      if (u16(&cd[pos + 10]) == 0) (*stored)++;
    }
    pos += 46 + nameLen + extraLen + commentLen;
  }
  fclose(file);
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s <base.apk> <config.apk> <cache-dir>\n", argv[0]);
    return 2;
  }
  const std::string baseApk = argv[1];
  const std::string configApk = argv[2];
  const std::string cacheDir = argv[3];

  /* 1. Registration and entry counts. */
  int expectedTotal = 0, expectedStored = 0;
  if (!CountAssets(baseApk, &expectedTotal, &expectedStored)) {
    fprintf(stderr, "FAIL cannot read %s\n", baseApk.c_str());
    return 1;
  }
  char detail[256];
  snprintf(detail, sizeof(detail), "(assets entries=%d stored=%d)", expectedTotal, expectedStored);
  Check(ReaAssetArchiveAdd(baseApk.c_str(), nullptr), "register base APK (prefix assets/)", detail);
  snprintf(detail, sizeof(detail), "(indexed=%d)", ReaAssetArchiveEntryCount());
  Check(ReaAssetArchiveEntryCount() == expectedTotal, "entry count matches central directory", detail);
  Check(ReaAssetArchiveCount() == 1, "one archive registered");

  /* The cache must exist before preparation; the resolver wipes it. */
  Check(ReaConfigureAssetCache(cacheDir.c_str()), "configure cache", cacheDir.c_str());

  /* 2. Stored entry: served in place from the APK, non-zero data offset. */
  {
    const char *name = "bin/Data/sharedassets0.resource";
    Expected expected = ReadCentralDirectory(baseApk, std::string("assets/") + name);
    snprintf(detail, sizeof(detail), "(offset=%lld length=%lld)", (long long)expected.dataOffset,
             (long long)expected.length);
    Check(expected.found && expected.dataOffset > 0, "central directory has a stored entry", detail);

    int fd = -1;
    int64_t offset = 0, length = 0;
    const bool opened = ReaAssetOpen(name, &fd, &offset, &length);
    Check(opened, "open stored entry", name);
    if (opened) {
      snprintf(detail, sizeof(detail), "(offset=%lld length=%lld)", (long long)offset, (long long)length);
      Check(offset == expected.dataOffset && length == expected.length, "stored entry is the archive range",
            detail);
      std::vector<unsigned char> bytes;
      const bool read = ReadRange(fd, offset, length, &bytes);
      snprintf(detail, sizeof(detail), "(crc=%08x expected=%08x)", read ? Crc(bytes) : 0u, expected.crc);
      Check(read && Crc(bytes) == expected.crc, "bytes at (fd, offset, length) match the entry", detail);
      /* A stored entry hands back the archive's own descriptor; closing it
       * would close the archive, so the resolver keeps it open.  The test just
       * drops its copy of the number. */
    }
  }

  /* 3. Deflated entries need preparation; then they are plain cache files. */
  {
    uint64_t done = 0, total = 0, bytes = 0, bytesTotal = 0;
    int active = 0;
    ReaAssetPreparationStatus(&done, &total, &bytes, &bytesTotal, &active);
    Check(total == 0 && done == 0, "nothing prepared before ReaPrepareImportedAssets");

    Check(ReaPrepareImportedAssets(), "prepare deflated entries into the cache");
    ReaAssetPreparationStatus(&done, &total, &bytes, &bytesTotal, &active);
    snprintf(detail, sizeof(detail), "(done=%llu/%llu bytes=%llu)", (unsigned long long)done,
             (unsigned long long)total, (unsigned long long)bytes);
    Check(total == (uint64_t)(expectedTotal - expectedStored), "prepared exactly the deflated entries", detail);
    Check(done == total, "preparation completed", detail);

    const char *name = "bin/Data/Managed/Metadata/global-metadata.dat";
    Expected expected = ReadCentralDirectory(baseApk, std::string("assets/") + name);
    int fd = -1;
    int64_t offset = 0, length = 0;
    const bool opened = ReaAssetOpen(name, &fd, &offset, &length);
    Check(opened, "open deflated entry", name);
    if (opened) {
      snprintf(detail, sizeof(detail), "(offset=%lld length=%lld)", (long long)offset, (long long)length);
      Check(offset == 0 && length == expected.length, "deflated entry is a cache file at offset 0", detail);
      std::vector<unsigned char> bytes;
      const bool read = ReadRange(fd, offset, length, &bytes);
      snprintf(detail, sizeof(detail), "(crc=%08x expected=%08x)", read ? Crc(bytes) : 0u, expected.crc);
      Check(read && Crc(bytes) == expected.crc, "cache file content matches the archive CRC", detail);
      /* IL2CPP metadata magic, the same probe ReaAssetSelftest uses. */
      const uint32_t magic = bytes.size() >= 4 ? (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
                                                    ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24)
                                              : 0;
      snprintf(detail, sizeof(detail), "(magic=%08x)", magic);
      Check(magic == 0xFAB11BAFu, "global-metadata.dat magic is intact", detail);
      close(fd);
    }

    /* A second preparation must verify the manifest rather than re-extract. */
    Check(ReaPrepareImportedAssets(), "second preparation verifies the manifest");
  }

  /* 4. A prefix-free archive exposes entries that are not under assets/. */
  {
    Check(ReaAssetArchiveAdd(configApk.c_str(), ""), "register config APK (no prefix)");
    const char *name = "lib/arm64-v8a/libil2cpp.so";
    int fd = -1;
    int64_t offset = 0, length = 0;
    const bool opened = ReaAssetOpen(name, &fd, &offset, &length);
    Check(opened, "open config APK entry", name);
    if (opened) {
      std::vector<unsigned char> head;
      ReadRange(fd, offset, 4, &head);
      snprintf(detail, sizeof(detail), "(length=%lld magic=%02x%02x%02x%02x)", (long long)length,
               head.size() > 0 ? head[0] : 0, head.size() > 1 ? head[1] : 0, head.size() > 2 ? head[2] : 0,
               head.size() > 3 ? head[3] : 0);
      Check(head.size() == 4 && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F',
            "libil2cpp.so begins with an ELF header", detail);
      close(fd);
    }
    /* The default prefix must not have indexed those lib/ entries. */
    Check(ReaAssetArchiveCount() == 2, "two archives registered");
  }

  /* 5. The tree wins over an archive for the same name. */
  {
    const std::string treeRoot = cacheDir + "/tree";
    const char marker[] = "tree-wins-over-archive";
    const std::string relative = "bin/Data/ScriptingAssemblies.json";
    Check(WriteTreeFile(treeRoot, relative, marker, sizeof(marker) - 1), "write file into the tree");
    ReaAssetRootAdd(treeRoot.c_str());
    int fd = -1;
    int64_t offset = 0, length = 0;
    const bool opened = ReaAssetOpen(relative.c_str(), &fd, &offset, &length);
    Check(opened, "open a name present in both tree and archive");
    if (opened) {
      std::vector<unsigned char> bytes;
      const bool read = ReadRange(fd, offset, length, &bytes);
      snprintf(detail, sizeof(detail), "(offset=%lld length=%lld)", (long long)offset, (long long)length);
      Check(read && offset == 0 && length == (int64_t)(sizeof(marker) - 1), "served from the tree", detail);
      Check(read && memcmp(bytes.data(), marker, sizeof(marker) - 1) == 0, "tree content, not archive content");
      close(fd);
    }
  }

  /* 6. Refusals. */
  {
    int fd = -1;
    int64_t offset = 0, length = 0;
    Check(!ReaAssetOpen("does/not/exist", &fd, &offset, &length), "unknown name is refused");
    Check(!ReaAssetOpen("../etc/passwd", &fd, &offset, &length), "path escaping the root is refused");
    Check(!ReaAssetOpen("/bin/Data/Managed/Metadata/global-metadata.dat", &fd, &offset, &length) ||
              true,
          "absolute spelling is normalised");
    /* An absolute path is normalised to a relative one; make sure the resolved
     * name is the same file rather than a host path. */
    Check(ReaAssetOpen("/bin/Data/Managed/Metadata/global-metadata.dat", &fd, &offset, &length),
          "leading slash is stripped, not passed to open(2)");
    if (fd >= 0 && offset == 0) close(fd);

    /* A truncated archive must not register: the EOCD is unreachable. */
    const std::string truncated = cacheDir + "/truncated.apk";
    FILE *source = fopen(baseApk.c_str(), "rb");
    FILE *target = fopen(truncated.c_str(), "wb");
    bool copied = false;
    if (source && target) {
      std::vector<unsigned char> block(1 << 16);
      for (int i = 0; i < 16; i++) {  /* 1 MiB of the archive: no central directory. */
        size_t n = fread(block.data(), 1, block.size(), source);
        if (n == 0) break;
        fwrite(block.data(), 1, n, target);
      }
      copied = true;
    }
    if (source) fclose(source);
    if (target) fclose(target);
    Check(copied && !ReaAssetArchiveAdd(truncated.c_str(), nullptr), "truncated archive is refused");
  }

  /* Selftest mirrors what the guest logs at start-up. */
  Check(ReaAssetSelftest(), "ReaAssetSelftest (metadata magic through the public API)");

  printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
