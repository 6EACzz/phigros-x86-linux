/*
 * phx_guest.h - the guest program's own entry point.
 *
 * The HarmonyOS adapter was driven from ArkTS: an XComponent callback created the
 * surface, then probe.cpp called ReaUnityProbe() and the ability lifecycle fed
 * ReaSetAppForeground/ReaSetAppFocus.  On Linux there is no ArkTS, so the same
 * bootstrap is driven from guest_main.cpp: it parses the command line into a
 * PhxGuestConfig and calls phx_guest_bootstrap().
 *
 * Everything the adapter had hard-coded as "/data/storage/el1/bundle/..." (a
 * HarmonyOS sandbox spelling) arrives here as an explicit string.  All paths are
 * *guest* paths: they are resolved by the host's sysroot/​/data mapping, never by
 * the host's own filesystem namespace.  guest_main.cpp rewrites a host path that
 * happens to lie under --data into its guest spelling and refuses anything else.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Upper bound on --apk arguments (base + config + pack_data + slack). */
#define PHX_MAX_APKS 8

typedef struct PhxGuestConfig {
  /* Directory the engine loads its libraries from.  This is the *directory*
   * NativeLoader.load() receives: it probes "<dir>/libil2cpp.so" itself, and
   * passing a .so path makes it fail with errno=20 (ENOTDIR). */
  const char *libs_dir;
  /* Java Context.getFilesDir()/getObbDir()/ApplicationInfo.dataDir. */
  const char *files_dir;
  /* Java Context.getCacheDir(). */
  const char *cache_dir;
  /* Java Context.getPackageCodePath(): the base APK. */
  const char *apk_path;
  /* Unpacked asset tree searched before the archives ("<root>/bin/Data/..."). */
  const char *asset_root;
  /* APKs to index, in priority order.  base first, then config, then pack_data. */
  const char *apks[PHX_MAX_APKS];
  int apk_count;
  /* APK entries that are indexed by full name instead of "assets/" (split APKs
   * carry lib/arm64-v8a/ and META-INF/ outside an assets/ prefix). */
  const char *split_apks[PHX_MAX_APKS];
  int split_apk_count;
  /* Window size handed to the host window and to the engine. */
  int width, height;
  /* Java Context.getPackageName(); the engine reads it for the data directory. */
  const char *package_name;
  /* Log the JNI call stream (the adapter's g_traceJni); noisy, off by default. */
  int trace_jni;
} PhxGuestConfig;

/*
 * Runs the whole engine bootstrap: fault handler, libmain.so -> JNI_OnLoad,
 * NativeLoader.load(libs_dir), libil2cpp.so, UnityPlayer.initJni, surface
 * publication, then the detached ReaUnityMain thread that owns nativeRender.
 *
 * Returns 0 once the render thread is running.  A non-zero result means the
 * bootstrap stopped before that point, and the reason has already been logged
 * through phx.log.write (the same text ReaUnityProbe collects in g_log).
 */
int phx_guest_bootstrap(const PhxGuestConfig *config);

/* True once the render thread has been started. */
int phx_guest_running(void);

#ifdef __cplusplus
}  // extern "C"
#endif
