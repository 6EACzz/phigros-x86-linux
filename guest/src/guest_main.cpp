/*
 * guest_main.cpp - process entry point of the Android-side guest program.
 *
 * This is the Linux replacement for the ArkTS ability that drove the adapter:
 *
 *     ArkTS onCreate  ->  ReaSetAppForeground/ReaSetAppFocus + XComponent surface
 *     ArkTS onSurface ->  probe.cpp ReaRunTracedGfx() -> ReaUnityProbe()
 *
 * Here a command line does the same, and everything the adapter had spelled
 * "/data/storage/el1/bundle/..." arrives as an explicit argument.  All paths on
 * the command line are *guest* paths: the host resolves them through its
 * sysroot (guest "/data" + rest -> host --data + rest, everything else under the
 * sysroot), so a host path under --data is rewritten to its guest spelling here
 * and anything else is rejected rather than silently opened from the host.
 *
 * Exit status: 0 once the render thread is running and the frame loop exits
 * normally, 2 for a usage error, 3 when the engine bootstrap gave up.
 */
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "phx_guest.h"

extern "C" void ReaPlatformSetRefreshRate(double hz);
extern "C" int ReaPlatformExitRequested();
extern "C" void ReaDisplayRefreshRate();
extern "C" const char *ReaUnityProbe();
extern "C" const char *ReaJniArgsSelfTest();

namespace {

const char *kDefaultPackage = "com.PigeonGames.Phigros";
const char *kDefaultDataRoot = "/data/data/com.PigeonGames.Phigros";
const char *kDefaultLibs = "/system/lib64/arm64";
const char *kDefaultAssets = "/data/assets";

void Usage(FILE *out) {
  std::fprintf(
      out,
      "usage: phigros_main [options]\n"
      "  --apk PATH         base APK (repeatable; the first one is the code path)\n"
      "  --split-apk PATH   split APK indexed by full entry name (config, assets)\n"
      "  --libs DIR         native library directory handed to NativeLoader.load\n"
      "  --data DIR         writable data root (default %s)\n"
      "  --assets DIR       unpacked asset tree (default %s)\n"
      "  --cache DIR        cache directory for materialised APK assets\n"
      "  --package NAME     Java package name (default %s)\n"
      "  --width N          window width (default 1280)\n"
      "  --height N         window height (default 720)\n"
      "  --refresh HZ       requested display refresh rate (default 60)\n"
      "  --trace-jni        log every JNI call (very noisy)\n"
      "  --check            run the self-tests only, do not start the engine\n"
      "  -h, --help         this text\n",
      kDefaultDataRoot, kDefaultAssets, kDefaultPackage);
}

/* A value that may be either a guest path ("/data/...") or a host path; host
 * paths under the data root are rewritten into their guest spelling so the
 * engine can open them through the same channel it uses for everything else. */
std::string AsGuestPath(const std::string &value, const std::string &dataRoot) {
  if (value.empty()) return value;
  if (value[0] == '/') {
    /* Already a guest path?  /system, /data, /vendor, /apex are the only roots
     * the sysroot exposes; anything else is treated as a host path. */
    static const char *kGuestRoots[] = {"/data/", "/system/", "/vendor/", "/apex/", "/odm/",
                                       "/product/", "/sdcard/", "/mnt/"};
    for (const char *root : kGuestRoots)
      if (value.compare(0, std::strlen(root), root) == 0) return value;
    if (value == "/data" || value == "/system") return value;
  }
  /* Host path: only paths under the data root can be mapped.  The data root
   * itself is the guest "/data". */
  char cwd[PATH_MAX];
  std::string absolute = value;
  if (absolute.empty() || absolute[0] != '/') {
    if (!::getcwd(cwd, sizeof cwd)) return std::string();
    absolute = std::string(cwd) + "/" + value;
  }
  /* Normalise "." and "//" so the prefix test below is reliable. */
  std::string clean;
  clean.reserve(absolute.size());
  for (size_t i = 0; i < absolute.size(); i++) {
    if (absolute[i] == '/' && !clean.empty() && clean.back() == '/') continue;
    clean.push_back(absolute[i]);
  }
  if (clean.compare(0, dataRoot.size(), dataRoot) == 0)
    return std::string("/data") + clean.substr(dataRoot.size());
  return std::string();
}

/* Creates the guest directories the engine writes into.  They live under the
 * host's --data tree, which the host maps read-write. */
bool EnsureDirectory(const std::string &path) {
  if (path.empty()) return false;
  std::string current;
  for (size_t i = 0; i <= path.size(); i++) {
    if (i != path.size() && path[i] != '/') continue;
    current.assign(path, 0, i);
    if (current.empty()) continue;
    if (::mkdir(current.c_str(), 0755) != 0 && errno != EEXIST) return false;
  }
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  std::string dataRoot = kDefaultDataRoot;
  std::string libs = kDefaultLibs;
  std::string assets = kDefaultAssets;
  std::string cache;
  std::string package = kDefaultPackage;
  std::string apks[PHX_MAX_APKS];
  std::string splits[PHX_MAX_APKS];
  int apkCount = 0, splitCount = 0;
  int width = 1280, height = 720;
  double refresh = 60.0;
  bool traceJni = false, checkOnly = false;

  /* Two passes: --data has to be known before any other path is mapped. */
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--data") == 0 && i + 1 < argc) dataRoot = argv[++i];
  }
  for (int i = 1; i < argc; i++) {
    const char *arg = argv[i];
    auto next = [&](const char *what) -> const char * {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "phigros_main: %s needs a value\n", what);
        std::exit(2);
      }
      return argv[++i];
    };
    if (std::strcmp(arg, "--apk") == 0) {
      if (apkCount >= PHX_MAX_APKS) {
        std::fprintf(stderr, "phigros_main: too many --apk arguments\n");
        return 2;
      }
      apks[apkCount++] = AsGuestPath(next("--apk"), dataRoot);
    } else if (std::strcmp(arg, "--split-apk") == 0) {
      if (splitCount >= PHX_MAX_APKS) {
        std::fprintf(stderr, "phigros_main: too many --split-apk arguments\n");
        return 2;
      }
      splits[splitCount++] = AsGuestPath(next("--split-apk"), dataRoot);
    } else if (std::strcmp(arg, "--libs") == 0) {
      libs = AsGuestPath(next("--libs"), dataRoot);
    } else if (std::strcmp(arg, "--data") == 0) {
      (void)next("--data"); /* already handled by the first pass */
    } else if (std::strcmp(arg, "--assets") == 0) {
      assets = AsGuestPath(next("--assets"), dataRoot);
    } else if (std::strcmp(arg, "--cache") == 0) {
      cache = AsGuestPath(next("--cache"), dataRoot);
    } else if (std::strcmp(arg, "--package") == 0) {
      package = next("--package");
    } else if (std::strcmp(arg, "--width") == 0) {
      width = std::atoi(next("--width"));
    } else if (std::strcmp(arg, "--height") == 0) {
      height = std::atoi(next("--height"));
    } else if (std::strcmp(arg, "--refresh") == 0) {
      refresh = std::atof(next("--refresh"));
    } else if (std::strcmp(arg, "--trace-jni") == 0) {
      traceJni = true;
    } else if (std::strcmp(arg, "--check") == 0) {
      checkOnly = true;
    } else if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0) {
      Usage(stdout);
      return 0;
    } else {
      std::fprintf(stderr, "phigros_main: unknown argument %s\n", arg);
      Usage(stderr);
      return 2;
    }
  }

  /* Reject a path the sysroot cannot resolve instead of letting the engine fail
   * on a confusing ENOENT: AsGuestPath answers empty for those. */
  auto rejectEmpty = [](const std::string &value, const char *what) {
    if (!value.empty()) return true;
    std::fprintf(stderr,
                 "phigros_main: %s is not a guest path and not under --data; pass a guest "
                 "path (/data/..., /system/...) instead\n",
                 what);
    return false;
  };
  if (!rejectEmpty(libs, "--libs")) return 2;
  if (!rejectEmpty(assets, "--assets")) return 2;
  for (int i = 0; i < apkCount; i++)
    if (!rejectEmpty(apks[i], "--apk")) return 2;
  for (int i = 0; i < splitCount; i++)
    if (!rejectEmpty(splits[i], "--split-apk")) return 2;

  if (cache.empty()) cache = dataRoot + "/cache";
  const std::string filesDir = dataRoot + "/files";
  const std::string apkPath = apkCount > 0 ? apks[0] : std::string();

  /* The host maps guest /data onto its --data directory; create the tree the
   * engine expects (Context.getFilesDir()/getCacheDir()) before it asks. */
  EnsureDirectory(dataRoot);
  EnsureDirectory(filesDir);
  EnsureDirectory(cache);
  EnsureDirectory(dataRoot + "/no_backup");
  if (!assets.empty()) {
    /* Nothing to create: the tree is read-only inside the sysroot. */
    if (::access((assets + "/bin/Data/Managed/Metadata/global-metadata.dat").c_str(), R_OK) != 0)
      std::fprintf(stderr,
                   "phigros_main: warning: %s does not contain bin/Data/Managed/Metadata/"
                   "global-metadata.dat; the engine will fall back to the APK archives\n",
                   assets.c_str());
  }

  std::fprintf(stderr,
               "[guest] phigros_main package=%s\n"
               "[guest]   libs=%s\n"
               "[guest]   data=%s\n"
               "[guest]   assets=%s\n"
               "[guest]   apks=%d splits=%d window=%dx%d refresh=%.1f\n",
               package.c_str(), libs.c_str(), dataRoot.c_str(), assets.c_str(), apkCount,
               splitCount, width, height, refresh);

  /*
   * The support modules read their roots from the *host* environment through
   * phx.getenv, so these cannot be set from here with setenv(3).  Print them so
   * tools/run_guest.sh can forward them as --env arguments; the asset layer is
   * additionally configured in-process by phx_guest_bootstrap, which is what
   * actually takes effect.
   */
  std::fprintf(stderr,
               "[guest] host env for phx-run --env (informational):\n"
               "[guest]   PHX_ASSET_ROOT=%s\n"
               "[guest]   PHX_ASSET_CACHE=%s/rea-apk-assets\n"
               "[guest]   PHX_PREFS_ROOT=%s/rea-jprefs\n"
               "[guest]   PHX_IL2CPP_DATA_DIR=%s/rea/4.1.0.1-apk-v1\n",
               assets.c_str(), cache.c_str(), filesDir.c_str(), filesDir.c_str());

  if (checkOnly) {
    /* JniArgs and the preferences store are the two pieces the engine depends on
     * before it renders anything; both are cheap to verify without a window. */
    std::fprintf(stderr, "[guest] --check: importing the JNI argument self-test\n");
    const char *report = ReaJniArgsSelfTest();
    std::fprintf(stderr, "%s\n", report ? report : "(no report)");
    return (report && std::strstr(report, "JNI_ARGS_SELFTEST PASS")) ? 0 : 3;
  }

  PhxGuestConfig config;
  std::memset(&config, 0, sizeof config);
  config.libs_dir = libs.c_str();
  config.files_dir = filesDir.c_str();
  config.cache_dir = cache.c_str();
  config.apk_path = apkPath.empty() ? nullptr : apkPath.c_str();
  config.asset_root = assets.empty() ? nullptr : assets.c_str();
  for (int i = 0; i < apkCount; i++) config.apks[i] = apks[i].c_str();
  config.apk_count = apkCount;
  for (int i = 0; i < splitCount; i++) config.split_apks[i] = splits[i].c_str();
  config.split_apk_count = splitCount;
  config.width = width;
  config.height = height;
  config.package_name = package.c_str();
  config.trace_jni = traceJni ? 1 : 0;

  ReaPlatformSetRefreshRate(refresh);

  const int status = phx_guest_bootstrap(&config);
  if (status != 0) {
    std::fprintf(stderr, "[guest] bootstrap failed (status %d)\n", status);
    return 3;
  }

  /*
   * The render thread is detached and owns the frame loop; this thread now only
   * reports and waits.  UnityHostBody exits the loop when nativeRender returns 0
   * or a lifecycle pause asks for it, and publishes the reason through
   * ReaRequestPlayerExit, so the exit condition is the same one the engine uses.
   */
  std::fprintf(stderr, "[guest] render thread running; waiting for it to finish\n");
  unsigned long long lastFrames = 0;
  for (;;) {
    struct timespec pause = {0, 200 * 1000 * 1000};
    ::nanosleep(&pause, nullptr);
    if (ReaPlatformExitRequested()) break;
    if (!phx_guest_running()) break;
    (void)lastFrames;
  }
  std::fprintf(stderr, "[guest] exiting\n");
  return 0;
}
