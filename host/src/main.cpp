// phx-run: the host entry point.  Parses the command line, reserves the guest
// address space, installs the fault handler, loads the guest program and hands
// the main thread to the CPU loop.
//
// Ported from axrb/direct/src/main.cpp, which was a Win32 GUI-less tool that
// also set up a console, a message pump and a TerminateProcess exit path.  Here
// the process is an ordinary POSIX program: the guest's exit code becomes
// phx-run's exit code, and everything the guest does happens on host threads.
//
// The CPU loop itself lives in cpu.cpp (owned by the kernel workstream); this
// file only decides *which* thread runs it and how the process starts up.

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "config.h"

#include <cstring>
#include <string>
#include <vector>

#include "phx/cpu.h"
#include "phx/linux_abi_raw.h"
#include "phx/hostcall.h"
#include "phx/runtime.h"
#include "sysroot_internal.h"
#include "vmm_internal.h"

namespace phx {
namespace {

constexpr uint64_t kDefaultArenaBase = 0x2000000000ull;
constexpr uint64_t kDefaultArenaSize = 4ull << 30;

void Usage(FILE* out) {
  std::fprintf(out,
               "usage: phx-run --sysroot DIR [--data DIR] [--apk PATH] [--arena-base HEX] [--arena-size MiB] "
               "PROGRAM [args...]\n"
               "\n"
               "Runs an arm64 Android program (bionic userland) on this host.\n"
               "  --sysroot DIR   Android system root (contains system/bin/arm64/linker64)\n"
               "  --data DIR      writable /data (default: $PWD/phx-data)\n"
               "  --apk PATH      APK whose native libraries are visible to the guest\n"
               "  --env K=V       add an environment variable for the guest\n"
               "  -v, --verbose   keep host diagnostics on stderr (default when not --quiet)\n"
               "  --dump          print the loaded image, initial stack auxv and guest /proc/self/maps,\n"
               "                  then exit without running the guest\n");
}

[[noreturn]] void Die(const char* fmt, const char* arg = nullptr) {
  std::fprintf(stderr, "[phx] ");
  std::fprintf(stderr, fmt, arg);
  std::fputc('\n', stderr);
  std::exit(2);
}

// The environment the guest sees.  Deliberately minimal: bionic only needs
// PATH and a couple of Android variables to behave, and passing the host's
// whole environment would leak host paths into the guest.
std::vector<std::string> GuestEnvironment(const std::vector<std::string>& extra) {
  std::vector<std::string> env;
  auto put = [&](const std::string& key, const std::string& value) {
    for (auto& existing : extra)
      if (existing.rfind(key + "=", 0) == 0) return;
    env.push_back(key + "=" + value);
  };
  put("PATH", "/system/bin:/system/xbin");
  put("ANDROID_ROOT", "/system");
  put("ANDROID_DATA", "/data");
  put("ANDROID_ART_ROOT", "/apex/com.android.art");
  put("ANDROID_I18N_ROOT", "/apex/com.android.i18n");
  put("ANDROID_TZDATA_ROOT", "/apex/com.android.tzdata");
  put("LD_LIBRARY_PATH", "/system/lib64/arm64:/system/lib64");
  put("HOME", "/data/data/phx");
  put("TMPDIR", "/data/local/tmp");
  put("LANG", "C.UTF-8");
  for (auto& e : extra) env.push_back(e);
  return env;
}

// Creates the writable /data tree the guest expects (its absence is the most
// common reason a bionic program fails at startup).
void PrepareDataDir(const std::string& data_dir) {
  if (data_dir.empty()) return;
  const char* const directories[] = {
      "", "/data", "/local", "/local/tmp", "/data/phx", "/data/phx/files", "/data/phx/cache", "/media", "/system"};
  for (const char* part : directories) {
    const std::string path = data_dir + part;
    if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST)
      std::fprintf(stderr, "[phx] cannot create %s: %s\n", path.c_str(), std::strerror(errno));
  }
}

// Everything the loader decided, in the form a person debugging a boot needs:
// where the images landed, the initial stack as the guest will see it, and the
// address space as /proc/self/maps will report it.
void DumpImage(const CpuContext& start) {
  const StartImage& image = StartImageInfo();
  std::fprintf(stderr, "[phx] dump: program   %s\n", image.exec_path.c_str());
  if (!image.interpreter_path.empty())
    std::fprintf(stderr, "[phx] dump: interp    %s (bias 0x%llx)\n", image.interpreter_path.c_str(),
                 (unsigned long long)image.interpreter_bias);
  std::fprintf(stderr, "[phx] dump: pie bias  0x%llx\n", (unsigned long long)image.pie_bias);
  std::fprintf(stderr, "[phx] dump: entry     0x%llx (pc)\n", (unsigned long long)start.pc);
  std::fprintf(stderr, "[phx] dump: sp        0x%llx (16-byte aligned: %s)\n", (unsigned long long)start.sp,
               start.sp % 16 ? "NO" : "yes");

  // The initial stack, walked exactly the way the arm64 ABI describes it.
  uint64_t argc = 0;
  if (!vmm::GuestRead(start.sp, &argc, sizeof argc)) {
    std::fprintf(stderr, "[phx] dump: cannot read argc at 0x%llx\n", (unsigned long long)start.sp);
    return;
  }
  std::fprintf(stderr, "[phx] dump: initial stack argc=%llu\n", (unsigned long long)argc);
  uint64_t cursor = start.sp + 8;
  for (uint64_t i = 0; i < argc; ++i) {
    uint64_t ptr = 0;
    std::string text;
    if (!vmm::GuestRead(cursor, &ptr, sizeof ptr) || !vmm::GuestString(ptr, text)) break;
    std::fprintf(stderr, "[phx] dump:   argv[%llu] = 0x%llx \"%s\"\n", (unsigned long long)i,
                 (unsigned long long)ptr, text.c_str());
    cursor += 8;
  }
  cursor += 8;  // the argv NULL
  int env_count = 0;
  for (;;) {
    uint64_t ptr = 0;
    if (!vmm::GuestRead(cursor, &ptr, sizeof ptr) || !ptr) break;
    ++env_count;
    cursor += 8;
  }
  cursor += 8;  // the envp NULL
  std::fprintf(stderr, "[phx] dump:   envp entries=%d\n", env_count);
  for (;;) {
    uint64_t pair[2] = {0, 0};
    if (!vmm::GuestRead(cursor, pair, sizeof pair)) break;
    cursor += 16;
    if (pair[0] == phx::abi::AT_NULL_) {
      std::fprintf(stderr, "[phx] dump:   AT_NULL\n");
      break;
    }
    std::fprintf(stderr, "[phx] dump:   auxv %-3llu = 0x%llx\n", (unsigned long long)pair[0],
                 (unsigned long long)pair[1]);
  }
  // The co-processor registers the engine will restore: a wrong fpcr makes
  // every floating-point instruction in bionic's memcpy misbehave, so print the
  // starting value once rather than debugging it from a crash.
  std::fprintf(stderr, "[phx] dump: fpcr      0x%x (default rounding, no traps)\n", start.fpcr);
  std::fprintf(stderr, "[phx] dump: fpsr      0x%x\n", start.fpsr);
  std::fprintf(stderr, "[phx] dump: pstate    0x%x\n", start.pstate);
  std::fprintf(stderr, "[phx] dump: tpidr     0x%llx\n", (unsigned long long)start.tpidr);
  std::fprintf(stderr, "[phx] dump: guest /proc/self/maps:\n");
  std::fputs(vmm::MapsText().c_str(), stderr);
}

}  // namespace
}  // namespace phx

int main(int argc, char** argv) {
  using namespace phx;

  std::string sysroot, data_dir, apk, program;
  std::vector<std::string> guest_env, program_args;
  uint64_t arena_base = kDefaultArenaBase;
  uint64_t arena_size = kDefaultArenaSize;
  bool have_program = false;
  bool dump_only = false;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&](const char* name) -> std::string {
      if (i + 1 >= argc) Die("missing value for %s", name);
      return argv[++i];
    };
    if (have_program) {
      program_args.push_back(arg);
    } else if (arg == "--sysroot") {
      sysroot = value("--sysroot");
    } else if (arg == "--data") {
      data_dir = value("--data");
    } else if (arg == "--apk") {
      apk = value("--apk");
    } else if (arg == "--env") {
      guest_env.push_back(value("--env"));
    } else if (arg == "--arena-base") {
      arena_base = std::strtoull(value("--arena-base").c_str(), nullptr, 0);
    } else if (arg == "--arena-size") {
      arena_size = std::strtoull(value("--arena-size").c_str(), nullptr, 0) << 20;
    } else if (arg == "--dump") {
      dump_only = true;
    } else if (arg == "--verbose" || arg == "-v") {
      // Diagnostics are on by default; kept for symmetry with --quiet.
    } else if (arg == "-h" || arg == "--help") {
      Usage(stdout);
      return 0;
    } else if (!arg.empty() && arg[0] == '-') {
      Die("unknown option %s", arg.c_str());
    } else {
      program = arg;
      have_program = true;
    }
  }
  if (!have_program) {
    Usage(stderr);
    return 2;
  }
  if (sysroot.empty()) {
    // The bundle layout this project targets, then the environment override.
    if (const char* env = std::getenv("PHX_SYSROOT")) sysroot = env;
    if (sysroot.empty()) Die("no --sysroot given");
  }
  if (data_dir.empty()) {
    if (const char* env = std::getenv("PHX_DATA")) {
      data_dir = env;
    } else {
      char buffer[PATH_MAX];
      data_dir = ::getcwd(buffer, sizeof buffer) ? std::string(buffer) + "/phx-data" : std::string("/tmp/phx-data");
    }
  }
  // The program name the guest sees is argv[0]; the CLI never includes it.
  program_args.insert(program_args.begin(), program);

  // 1. Guest address space first: every later step (path resolution, the
  //    loader, the engines) may touch guest pointers.
  AddressSpace::Get().Init(arena_base, arena_size);
  if (!vmm::IsInitialized()) Die("cannot reserve the guest address space");
  std::fprintf(stderr, "[phx] arena %llx-%llx\n", (unsigned long long)vmm::ArenaBase(),
               (unsigned long long)vmm::ArenaEnd());

  // 2. Guest filesystem view.
  SysrootSet(sysroot, data_dir);
  PrepareDataDir(DataDir());
  if (::access((Sysroot() + "/system/bin/linker64").c_str(), R_OK) != 0 &&
      ::access((Sysroot() + "/system/bin/arm64/linker64").c_str(), R_OK) != 0)
    std::fprintf(stderr, "[phx] warning: no linker64 under %s\n", Sysroot().c_str());

  // 2b. Defaults for the guest-visible configuration. The guest asks for these
  //     through the phx.getenv hostcall, so they have to be in the HOST
  //     environment; only fill them in when the operator did not.
  struct EnvDefault { const char* name; const char* value; };
  const EnvDefault kEnvDefaults[] = {
      {"PHX_ASSET_ROOT", "/data/assets"},
      {"PHX_ASSET_CACHE", "/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets"},
      {"PHX_PREFS_ROOT", "/data/data/com.PigeonGames.Phigros/files/rea-jprefs"},
      {"PHX_IL2CPP_DATA_DIR", "/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1"},
  };
  for (const EnvDefault& e : kEnvDefaults) {
    if (!std::getenv(e.name)) ::setenv(e.name, e.value, 0);
  }

  // 2c. /proc/self/fd/<n>: bionic's linker turns every open() into a
  //     readlink("/proc/self/fd/N") to canonicalize the library path.  Without
  //     it dlopen records the same library under different names.
  SetDynamicDir("/proc/self/fd", [](const std::string& rest, ResolvedPath& out) {
    if (rest.size() < 2 || rest[0] != '/') return false;
    char* end = nullptr;
    const long fd = std::strtol(rest.c_str() + 1, &end, 10);
    if (end == rest.c_str() + 1 || (end && *end) || fd < 0 || fd > 1 << 20) return false;
    std::shared_ptr<OpenFile> file = Process::Get().fds().Get(static_cast<int>(fd));
    if (!file) return false;
    const std::string path = file->Path();
    if (path.empty()) return false;
    out.kind = ResolvedPath::Kind::Symlink;
    out.guest = "/proc/self/fd" + rest;
    out.target = path;
    return true;
  });

  // 2b. Launcher configuration, before anything reads it.  LoadConfig() must
  //     precede RegisterPlatformHostFns() because the log-level hostcall answers
  //     from GetConfig(), and ApplyRenderDeviceEnvironment() must precede the
  //     first dlopen of libEGL: Mesa latches its device choice when the library
  //     is opened, so a later change has no effect until the next start.
  LoadConfig();
  {
    std::string why_not;
    if (!ApplyRenderDeviceEnvironment(&why_not)) {
      // A missing device is a recoverable misconfiguration, not a fatal one:
      // fall back to whatever Mesa picks and tell the user why.
      std::fprintf(stderr, "[phx] render device: %s; falling back to automatic selection\n",
                   why_not.c_str());
    }
  }

  // 3. Fault handling and platform host functions, before any guest code runs.
  InstallFaultHandler();
  RegisterPlatformHostFns();

  Process& process = Process::Get();
  process.apk_path = apk;
  process.data_dir = DataDir();
  process.sysroot = Sysroot();

  // 4. The main guest thread: the host's initial thread, registered with the
  //    process so tid lookups and signals work.
  GuestThread* thread = process.RegisterCurrentThread("main");
  if (!thread) Die("cannot register the main guest thread");

  CpuContext start;
  const std::vector<std::string> env = GuestEnvironment(guest_env);
  const int64_t error = ExecProgram(*thread, program, program_args, env, start);
  if (error) {
    std::fprintf(stderr, "[phx] cannot exec %s: %s (%lld)\n", program.c_str(), std::strerror(-error),
                 (long long)error);
    return 126;
  }
  thread->cpu = start;
  std::fprintf(stderr, "[phx] start pc=%llx sp=%llx\n", (unsigned long long)start.pc,
               (unsigned long long)start.sp);

  if (dump_only) {
    DumpImage(start);
    return 0;
  }

  // 5. Hand the thread to the CPU loop (cpu.cpp); it never returns for the
  //    main thread -- a guest exit(2) becomes the host exit code.
  return RunGuestThread(*thread);
}
