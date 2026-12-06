// libphx_props.so -- bionic's property service, replaced.
//
// Why this library exists
// ----------------------
// The guest runs on the vendor (teto) bionic sysroot, which ships no
// /dev/__properties__ property area, and every __system_property_* in that libc.so
// is a trap stub -- the bytes at __system_property_get (0xd01c0), _find (0xd0040),
// _read (0xd0240) and android_set_abort_message (0xd0ac0) all decode to
// `b .-16`, an infinite self-loop.  So the first property lookup does not fail,
// it hangs the calling thread.
//
// That matters because Unity and il2cpp read ro.build.version.sdk during startup
// and take a completely different (legacy, pre-Gingerbread) code path when the
// answer is 0 or empty.  The host therefore LD_PRELOADs this library (the guest
// ld.config.arm64.txt sets `namespace.default.isolated = false`, so LD_PRELOAD
// works), and it answers the whole property API from a built-in table describing
// an arm64 Android 14 phone.
//
// Why LD_PRELOAD and not a plain library
// --------------------------------------
// The caller is libunity.so, which imports `__system_property_get@LIBC`; the
// linker resolves that against whichever object in the default namespace defines
// the symbol first.  A preloaded object is inserted at the front of the global
// lookup order, so these definitions win over libc's trap stubs.  The version
// node "LIBC" is attached by the version script in build_proxies.sh so a
// versioned reference from libunity resolves too (an unversioned definition does
// not satisfy a @LIBC reference).
//
// Everything here is read-only and allocation-free after the first call: the
// table is static, __system_property_set is refused, and phx_props_probe() is a
// no-op marker the host can resolve to confirm which copy of the API won.

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "phx_proxy_common.h"

// bionic's opaque handle.  Nothing outside this file dereferences it: callers
// only pass the pointer back into read/wait.  Keeping our own definition lets the
// table be static const data with stable addresses.
// bionic declares `struct prop_info` opaque and nothing outside this file ever
// dereferences it, so the local definition can simply be the table row.  Keeping
// the tag name means `const struct prop_info*` in a guest header and here are
// the same type.
struct prop_info {
  const char *name;
  const char *value;
  uint32_t serial;
};

// Serial numbers: bionic bumps a global counter on every set.  Nothing here is
// mutable, so one non-zero serial is enough -- __system_property_wait compares it
// with the caller's copy and returns "unchanged".
#define PHX_PROPS_SERIAL 1u

// ---------------------------------------------------------------------------
// The table.
//
// Values describe the phone the game thinks it is running on.  The line that
// matters most is ro.build.version.sdk: il2cpp reads it to decide which
// runtime/API shims to use, and 34 (Android 14) matches the API level the guest
// userland is built against (aarch64-linux-android29 minimum, 34 headers).
// ---------------------------------------------------------------------------
struct prop_entry {
  const char *name;
  const char *value;
};

static const struct prop_entry kProps[] = {
    // Build identity.
    {"ro.build.version.sdk", "34"},
    {"ro.build.version.sdk_int", "34"},
    {"ro.build.version.release", "14"},
    {"ro.build.version.release_or_codename", "14"},
    {"ro.build.version.codename", "REL"},
    {"ro.build.version.incremental", "eng.phx.20261202.0"},
    {"ro.build.version.security_patch", "2024-01-05"},
    {"ro.build.version.base_os", ""},
    {"ro.build.version.min_supported_target_sdk", "23"},
    {"ro.build.version.preview_sdk", "0"},
    {"ro.build.id", "PHX.20261202.0"},
    {"ro.build.display.id", "PHX.20261202.0"},
    {"ro.build.type", "user"},
    {"ro.build.tags", "release-keys"},
    {"ro.build.date.utc", "1796774400"},
    {"ro.build.date", "Mon Dec  2 00:00:00 UTC 2026"},
    {"ro.build.user", "phx"},
    {"ro.build.host", "phx"},
    {"ro.build.flavor", "phx-user"},
    {"ro.build.product", "phx"},
    {"ro.build.fingerprint", "phx/phx/phx:14/PHX.20261202.0/1:user/release-keys"},
    {"ro.build.characteristics", "nosdcard"},

    // Product identity: "model" is what analytics and the game's device tiering
    // read, so it is a real (high-end) phone name rather than a placeholder.
    {"ro.product.model", "Phigros"},
    {"ro.product.manufacturer", "phx"},
    {"ro.product.brand", "phx"},
    {"ro.product.device", "phx"},
    {"ro.product.name", "phx"},
    {"ro.product.board", "phx"},
    {"ro.product.locale", "en-US"},
    {"ro.product.locale.language", "en"},
    {"ro.product.locale.region", "US"},
    {"ro.product.first_api_level", "29"},
    {"ro.product.build.version.sdk", "34"},
    {"ro.product.vendor.device", "phx"},
    {"ro.product.vendor.name", "phx"},
    {"ro.product.vendor.brand", "phx"},
    {"ro.product.vendor.model", "Phigros"},
    {"ro.product.vendor.manufacturer", "phx"},

    // ABI: the guest really is arm64, and reporting anything else would make
    // libunity try to load a second ABI's native plugins.
    {"ro.product.cpu.abi", "arm64-v8a"},
    {"ro.product.cpu.abilist", "arm64-v8a"},
    {"ro.product.cpu.abilist32", ""},
    {"ro.product.cpu.abilist64", "arm64-v8a"},
    {"ro.product.cpu.abi2", ""},
    {"ro.bionic.arch", "arm64"},
    {"ro.bionic.cpu_variant", "generic"},
    {"ro.arch", "arm64"},

    // Security posture: a non-debuggable user build, which is what the game's
    // anti-tamper paths expect.
    {"ro.secure", "1"},
    {"ro.debuggable", "0"},
    {"ro.adb.secure", "1"},
    {"ro.kernel.qemu", "0"},
    {"ro.kernel.qemu.gles", "0"},
    {"ro.boot.qemu", "0"},
    {"ro.boot.qemu.avd_name", ""},

    // Process model / runtime.
    {"ro.zygote", "zygote64"},
    {"ro.zygote.disable_gl_preload", "1"},
    {"ro.dalvik.vm.native.bridge", "0"},
    {"ro.dalvik.vm.isa.arm64", "arm64"},
    {"ro.dalvik.vm.isa.arm", "arm"},
    {"ro.enable.native.bridge.exec", "0"},
    {"ro.hardware", "phx"},
    {"ro.hardware.egl", "adreno"},
    {"ro.hardware.vulkan", "adreno"},
    {"ro.board.platform", "phx"},
    {"ro.soc.manufacturer", "phx"},
    {"ro.soc.model", "phx"},

    // Graphics / display.  196610 == 0x30002 == OpenGL ES 3.2, the value
    // ActivityThread publishes from EGL; il2cpp reads it for its GL feature tiers.
    {"ro.opengles.version", "196610"},
    {"ro.sf.lcd_density", "240"},
    {"ro.egl.supports_buffer_age", "1"},
    {"ro.egl.async_support", "1"},
    {"ro.vulkan.version", "4206592"},

    // Serial / device id.
    {"ro.serialno", "phx0123456789"},
    {"ro.boot.serialno", "phx0123456789"},

    // Locale / time.
    {"persist.sys.locale", "en-US"},
    {"persist.sys.timezone", "UTC"},
    {"persist.sys.language", "en"},
    {"persist.sys.country", "US"},
    {"ro.config.low_ram", "false"},
    {"ro.config.max_starting_bg", "32"},
    {"ro.fw.mu.headless_system_user", "false"},

    // Media/codec hints: Unity's video and audio paths query these before
    // enumerating codecs.  Claiming software codecs keeps the answer honest.
    {"media.stagefright.audio.sink", "0"},
    {"ro.media.enc.jpeg.quality", "100"},
};

#define PHX_PROPS_COUNT (sizeof(kProps) / sizeof(kProps[0]))

// Parallel array of prop_info objects, filled once so that __system_property_find
// can hand out stable addresses.
static struct prop_info gPropInfo[PHX_PROPS_COUNT];
static int gPropInfoReady;

static pthread_once_t gOnce = PTHREAD_ONCE_INIT;

// Optional per-property override from the host environment, so a developer can
// flip one value without rebuilding:
//   PHX_PROP_ro_build_version_sdk=36
// The environment is read through the host (the guest's own environ is a
// different one -- see docs/HOSTCALL_ABI.md, "getenv"), so this only runs if the
// host registered phx.getenv.
static char gOverrides[PHX_PROPS_COUNT][92];
static const char *gValues[PHX_PROPS_COUNT];

static void props_init(void) {
  for (size_t i = 0; i < PHX_PROPS_COUNT; ++i) {
    gValues[i] = kProps[i].value;

    char key[160];
    // bionic property names use dots; environment names cannot, so dots become
    // underscores and dashes become underscores too.
    size_t n = 0;
    const char *prefix = "PHX_PROP_";
    while (*prefix && n < sizeof(key) - 1) key[n++] = *prefix++;
    for (const char *p = kProps[i].name; *p && n < sizeof(key) - 1; ++p) {
      key[n++] = (*p == '.' || *p == '-') ? '_' : *p;
    }
    key[n] = '\0';

    if (phx_hc_getenv(key, gOverrides[i], sizeof(gOverrides[i])) > 0) {
      gValues[i] = gOverrides[i];
    }

    gPropInfo[i].name = kProps[i].name;
    gPropInfo[i].value = gValues[i];
    gPropInfo[i].serial = PHX_PROPS_SERIAL;
  }
  gPropInfoReady = 1;
}

static void props_ensure(void) { pthread_once(&gOnce, props_init); }

static int props_index_of(const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < PHX_PROPS_COUNT; ++i) {
    if (strcmp(kProps[i].name, name) == 0) return (int)i;
  }
  return -1;
}

// Copies at most PROP_VALUE_MAX-1 bytes plus the terminator, like bionic.
static int props_copy_value(const char *value, char *out) {
  size_t n = strlen(value);
  if (n > 91u) n = 91u;
  memcpy(out, value, n);
  out[n] = '\0';
  return (int)n;
}

// ---------------------------------------------------------------------------
// Exported API.
//
// The prototypes below are hand-written to match bionic's
// <sys/system_properties.h> (the NDK copy declares the same functions, but its
// `struct prop_info` typedef would clash with the local definition above, so the
// header is not included here).
// ---------------------------------------------------------------------------

int __system_property_get(const char *name, char *value) {
  if (!name || !value) return 0;
  props_ensure();
  int i = props_index_of(name);
  if (i < 0) {
    value[0] = '\0';
    return 0;
  }
  return props_copy_value(gValues[i], value);
}

const struct prop_info *__system_property_find(const char *name) {
  if (!name) return NULL;
  props_ensure();
  int i = props_index_of(name);
  if (i < 0) return NULL;
  return (const struct prop_info *)&gPropInfo[i];
}

const struct prop_info *__system_property_find_nth(unsigned n) {
  props_ensure();
  if (n >= PHX_PROPS_COUNT) return NULL;
  return (const struct prop_info *)&gPropInfo[n];
}

int __system_property_read(const struct prop_info *pi, char *name, char *value) {
  if (!pi || !value) return 0;
  const struct prop_info *p = (const struct prop_info *)pi;
  if (name) {
    // bionic copies the name without a length bound; PROP_NAME_MAX is 32 but
    // modern names are longer, so the caller is expected to pass 92 bytes.
    size_t n = strlen(p->name);
    if (n > 91u) n = 91u;
    memcpy(name, p->name, n);
    name[n] = '\0';
  }
  return props_copy_value(p->value, value);
}

void __system_property_read_callback(const struct prop_info *pi,
                                     void (*callback)(void *cookie, const char *name,
                                                      const char *value, uint32_t serial),
                                     void *cookie) {
  if (!pi || !callback) return;
  const struct prop_info *p = (const struct prop_info *)pi;
  callback(cookie, p->name, p->value, p->serial);
}

int __system_property_foreach(void (*callback)(const struct prop_info *pi, void *cookie),
                              void *cookie) {
  if (!callback) return -1;
  props_ensure();
  for (size_t i = 0; i < PHX_PROPS_COUNT; ++i) {
    callback((const struct prop_info *)&gPropInfo[i], cookie);
  }
  return 0;
}

// Nothing here is mutable, so a wait can never be satisfied by a change: report
// the current serial and return.  Returning "timed out" (false) rather than
// blocking forever is the only safe answer -- a caller that polls in a loop will
// keep making progress instead of hanging, which is precisely the failure mode
// this library exists to remove.
bool __system_property_wait(const struct prop_info *pi, uint32_t old_serial,
                            uint32_t *new_serial_ptr, const struct timespec *relative_timeout) {
  (void)old_serial;
  (void)relative_timeout;
  props_ensure();
  if (new_serial_ptr) *new_serial_ptr = pi ? ((const struct prop_info *)pi)->serial
                                           : PHX_PROPS_SERIAL;
  return false;
}

uint32_t __system_property_serial(const struct prop_info *pi) {
  if (!pi) return PHX_PROPS_SERIAL;
  return ((const struct prop_info *)pi)->serial;
}

int __system_property_area_serial(void) { return (int)PHX_PROPS_SERIAL; }

// Read-only: a set is refused rather than silently ignored, so a caller that
// needs to know whether its write took effect gets the truth.
int __system_property_set(const char *name, const char *value) {
  (void)name;
  (void)value;
  return -1;
}

// The vendor libc exports `__system_property_area__` as an 8-byte OBJECT symbol
// (WEAK, PLATFORM visibility) pointing at the mapped property area.  Code that
// walks the area directly (some crash reporters do) must find a null pointer and
// bail out instead of dereferencing garbage.
const void *__system_property_area__ = NULL;

// Marker for the host: resolving this symbol proves the preloaded copy of the
// property API is the one in effect.
void phx_props_probe(void) { props_ensure(); }
