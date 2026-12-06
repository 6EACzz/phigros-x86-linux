// Asset resolution for the Linux guest: real file tree first, APK second.
//
// Android's AssetManager.openFd() answers with (fd, startOffset, length) and the
// engine pread()s that range.  Two sources can satisfy that contract here:
//
//   1. A real directory tree (runtime/data/assets).  A file on disk is the
//      cheapest and fastest answer -- fd, offset 0, size -- and it is what the
//      lead's unpacked tree (bin/ + aa/, 3457 files) provides.
//   2. An APK.  Stored entries are handed out in place: the archive's own fd
//      plus the data offset, so nothing is copied.  Deflated entries are
//      materialised into a cache directory once, verified against the archive's
//      CRC and length, and then served like any other file.
//
// Lookups go tree -> cache -> archive, in that order, so a fully unpacked tree
// never costs a zip lookup and a tree-less deployment still works.
//
// Every archive is registered by path (ReaAssetArchiveAdd); nothing is guessed.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Registers an APK to search.  `prefix` filters which entries are indexed: NULL
// means "assets/", "" means every entry (needed for the split APKs, whose
// payload lives under lib/arm64-v8a/ and META-INF/).  Adding the same path twice
// is harmless -- the second call is a no-op.  Returns false when the archive
// cannot be opened or has no central directory.
bool ReaAssetArchiveAdd(const char *apkPath, const char *prefix);

// Drops every registered archive and closes its descriptors.
void ReaAssetArchiveClear(void);

// Number of indexed entries and archives, for the start-up log.
int ReaAssetArchiveCount(void);
int ReaAssetArchiveEntryCount(void);

// Adds a directory searched before the archives.  Repeated calls are the normal
// case: the bundle root, the data dir and $PHX_ASSET_ROOT all get registered.
void ReaAssetRootAdd(const char *directory);

// Points the deflated-entry cache at `directory` (an existing or creatable
// absolute path).  ReaConfigureAssetCache() is the historical name used by the
// HarmonyOS adapter and derives "<directory>/rea-apk-assets".
bool ReaConfigureAssetCache(const char *directory);

// Resolves `assetPath` the way AssetManager.openFd does.  The path may carry a
// leading '/' or an "assets/" prefix; both are stripped.  On success the caller
// owns `outFd` and must pread() within [offset, offset + length).
bool ReaAssetOpen(const char *assetPath, int *outFd, int64_t *outOffset, int64_t *outLength);

// Convenience: reads the whole asset into `out`.  Used by the metadata path,
// which cannot pread() a window.
bool ReaAssetReadAll(const char *assetPath, void **out, int64_t *outLength);

// Preparation progress (ported from the HarmonyOS adapter): without a tree,
// ReaPrepareImportedAssets() inflates every deflated entry up front so the first
// frame does not pay for it.
bool ReaPrepareImportedAssets(void);
void ReaAssetPreparationStatus(uint64_t *done, uint64_t *total, uint64_t *bytes, uint64_t *bytesTotal, int *active);

// Self-check used by the guest's start-up log: resolves one known entry through
// every registered source and reports which one answered.
bool ReaAssetSelftest(void);

#ifdef __cplusplus
}  // extern "C"
#endif
