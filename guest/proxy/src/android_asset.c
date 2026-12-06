// Real AAssetManager implementation for libandroid.so.
//
// Unity's native code reads game assets through AAssetManager_open(), not
// through the Java AssetManager.  The generated stubs fail here, which makes
// Unity report "Failed to read assets/bin/Data/..." and abort startup.
//
// The asset store itself lives in the guest program (guest/support/asset_zip.cpp
// indexes the APKs and materialises deflated entries).  It exports ReaAssetOpen
// (fd, offset, length) for one asset path.  phigros_main is linked with
// --export-dynamic so this shared library can resolve that symbol through the
// global scope (declared weak: the proxy still loads in a process that does not
// provide it, the open simply fails).
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

extern bool ReaAssetOpen(const char *asset_path, int *out_fd, int64_t *out_offset,
                         int64_t *out_length) __attribute__((weak));

struct AAsset {
  int fd;
  int64_t start;
  int64_t length;
  int64_t position;
  void *buffer;  // lazily filled for AASSET_MODE_BUFFER users
};

struct AAssetManager {
  int unused;
};

static AAssetManager g_asset_manager = {0};

AAssetManager *AAssetManager_fromJava(JNIEnv *env, jobject java_asset_manager) {
  (void)env;
  (void)java_asset_manager;
  if (getenv("PHX_ASSET_DEBUG")) fprintf(stderr, "[proxy-asset] fromJava\n");
  return &g_asset_manager;
}

AAsset *AAssetManager_open(AAssetManager *manager, const char *filename, int mode) {
  (void)manager;
  (void)mode;
  if (getenv("PHX_ASSET_DEBUG")) fprintf(stderr, "[proxy-asset] open entry (%s)\n", filename ? filename : "(null)");
  if (!filename || !ReaAssetOpen) {
    if (getenv("PHX_ASSET_DEBUG")) fprintf(stderr, "[proxy-asset] open(%s) unavailable\n", filename ? filename : "(null)");
    return NULL;
  }
  int fd = -1;
  int64_t offset = 0, length = 0;
  if (!ReaAssetOpen(filename, &fd, &offset, &length) || fd < 0) {
    if (getenv("PHX_ASSET_DEBUG")) fprintf(stderr, "[proxy-asset] open(%s) failed\n", filename);
    return NULL;
  }
  if (getenv("PHX_ASSET_DEBUG")) fprintf(stderr, "[proxy-asset] open(%s) fd=%d off=%lld len=%lld\n", filename, fd, (long long)offset, (long long)length);
  AAsset *asset = (AAsset *)calloc(1, sizeof(AAsset));
  if (!asset) {
    close(fd);
    return NULL;
  }
  asset->fd = fd;
  asset->start = offset;
  asset->length = length;
  asset->position = 0;
  return asset;
}

AAssetDir *AAssetManager_openDir(AAssetManager *manager, const char *dirname) {
  (void)manager;
  (void)dirname;
  return NULL;
}

void AAsset_close(AAsset *asset) {
  if (!asset) return;
  if (asset->fd >= 0) close(asset->fd);
  free(asset->buffer);
  free(asset);
}

const void *AAsset_getBuffer(AAsset *asset) {
  if (!asset) return NULL;
  if (asset->buffer) return asset->buffer;
  if (asset->length < 0 || asset->length > (int64_t)1 << 31) return NULL;
  void *buffer = malloc((size_t)asset->length);
  if (!buffer) return NULL;
  int64_t done = 0;
  while (done < asset->length) {
    ssize_t got = pread(asset->fd, (char *)buffer + done, (size_t)(asset->length - done),
                        (off_t)(asset->start + done));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) {
      free(buffer);
      return NULL;
    }
    done += got;
  }
  asset->buffer = buffer;
  return buffer;
}

off_t AAsset_getLength(AAsset *asset) { return asset ? (off_t)asset->length : 0; }
off64_t AAsset_getLength64(AAsset *asset) { return asset ? (off64_t)asset->length : 0; }

off_t AAsset_getRemainingLength(AAsset *asset) {
  if (!asset) return 0;
  return (off_t)(asset->length - asset->position);
}

off64_t AAsset_getRemainingLength64(AAsset *asset) {
  if (!asset) return 0;
  return (off64_t)(asset->length - asset->position);
}

int AAsset_isAllocated(AAsset *asset) { return asset && asset->buffer ? 1 : 0; }

int AAsset_openFileDescriptor(AAsset *asset, off_t *out_start, off_t *out_length) {
  if (!asset) return -1;
  int fd = dup(asset->fd);
  if (fd < 0) return -1;
  if (out_start) *out_start = (off_t)asset->start;
  if (out_length) *out_length = (off_t)asset->length;
  return fd;
}

int AAsset_openFileDescriptor64(AAsset *asset, off64_t *out_start, off64_t *out_length) {
  if (!asset) return -1;
  int fd = dup(asset->fd);
  if (fd < 0) return -1;
  if (out_start) *out_start = (off64_t)asset->start;
  if (out_length) *out_length = (off64_t)asset->length;
  return fd;
}

int AAsset_read(AAsset *asset, void *buffer, size_t count) {
  if (!asset || !buffer) return -1;
  if (asset->position >= asset->length) return 0;
  int64_t remaining = asset->length - asset->position;
  if ((int64_t)count > remaining) count = (size_t)remaining;
  ssize_t got = pread(asset->fd, buffer, count, (off_t)(asset->start + asset->position));
  if (got < 0 && errno == EINTR) return AAsset_read(asset, buffer, count);
  if (got > 0) asset->position += got;
  return (int)got;
}

off_t AAsset_seek(AAsset *asset, off_t offset, int whence) {
  if (!asset) return (off_t)-1;
  int64_t base = 0;
  if (whence == SEEK_CUR) base = asset->position;
  else if (whence == SEEK_END) base = asset->length;
  int64_t next = base + offset;
  if (next < 0) next = 0;
  if (next > asset->length) next = asset->length;
  asset->position = next;
  return (off_t)next;
}

off64_t AAsset_seek64(AAsset *asset, off64_t offset, int whence) {
  return (off64_t)AAsset_seek(asset, (off_t)offset, whence);
}

void AAssetDir_close(AAssetDir *dir) { (void)dir; }
const char *AAssetDir_getNextFileName(AAssetDir *dir) {
  (void)dir;
  return NULL;
}
void AAssetDir_rewind(AAssetDir *dir) { (void)dir; }

#ifdef __cplusplus
}
#endif
