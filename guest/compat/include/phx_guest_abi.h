// Guest-side hostcall ABI: the arm64 side of docs/HOSTCALL_ABI.md.
//
// Guest code talks to the host with `svc #3` and x17 pointing at a NUL-terminated
// name in guest memory.  The host dispatcher (host/src/cpu.cpp) leaves PC on the
// SVC, advances it by 4 and calls the registered HostFn with x0..x7/v0..v7 as the
// argument registers; the result comes back in x0 (v0 for floats).
//
// This header is the single place that spells the names and the argument shapes,
// so the guest proxy code (guest/compat/oh_compat.cpp, guest/src/*) never
// hand-rolls an asm block.
//
// Naming rules (see docs/HOSTCALL_ABI.md): `phx.<group>.<verb>`.  Groups used
// here: log, clock, getenv, window, input, audio, sysinfo.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// The call primitive.
//
// Up to eight integer arguments (x0..x7) travel in registers; ARM64 also passes
// arguments 9+ on the stack, which this helper does not support on purpose --
// every hostcall in docs/HOSTCALL_ABI.md fits in eight.
// ---------------------------------------------------------------------------

#if defined(__aarch64__)
static inline uint64_t phx_hc8(const char *name, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5, uint64_t a6, uint64_t a7) {
  register uint64_t x0 __asm__("x0") = a0;
  register uint64_t x1 __asm__("x1") = a1;
  register uint64_t x2 __asm__("x2") = a2;
  register uint64_t x3 __asm__("x3") = a3;
  register uint64_t x4 __asm__("x4") = a4;
  register uint64_t x5 __asm__("x5") = a5;
  register uint64_t x6 __asm__("x6") = a6;
  register uint64_t x7 __asm__("x7") = a7;
  register const char *x17 __asm__("x17") = name;
  __asm__ volatile("svc #3"
                   : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                   : "r"(x17)
                   : "memory", "cc");
  return x0;
}
#else
// Off-target builds (host unit tests, static analysis) must link and must not
// pretend to have called the host.  Zero mirrors "hostcall unavailable".
static inline uint64_t phx_hc8(const char *name, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5, uint64_t a6, uint64_t a7) {
  (void)name;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  (void)a6;
  (void)a7;
  return 0;
}
#endif

static inline uint64_t phx_hc0(const char *name) { return phx_hc8(name, 0, 0, 0, 0, 0, 0, 0, 0); }
static inline uint64_t phx_hc1(const char *name, uint64_t a0) { return phx_hc8(name, a0, 0, 0, 0, 0, 0, 0, 0); }
static inline uint64_t phx_hc2(const char *name, uint64_t a0, uint64_t a1) {
  return phx_hc8(name, a0, a1, 0, 0, 0, 0, 0, 0);
}
static inline uint64_t phx_hc3(const char *name, uint64_t a0, uint64_t a1, uint64_t a2) {
  return phx_hc8(name, a0, a1, a2, 0, 0, 0, 0, 0);
}
static inline uint64_t phx_hc4(const char *name, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  return phx_hc8(name, a0, a1, a2, a3, 0, 0, 0, 0);
}
static inline uint64_t phx_hc5(const char *name, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
  return phx_hc8(name, a0, a1, a2, a3, a4, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// Hostcall names.  Spelling them once means a typo is a compile error here
// instead of an "unknown hostcall" line at runtime.
// ---------------------------------------------------------------------------

/* core (docs/HOSTCALL_ABI.md) */
#define PHX_HC_LOG_WRITE "phx.log.write"       /* (const char* msg) -> i32 */
/* The host owns the log level, so switching it from the overlay does not need a
 * guest rebuild or a restart.  Returns the level now in effect (0=error,
 * 1=warn, 2=info, 3=debug).  The guest caches it and drops suppressed lines
 * BEFORE formatting them, which is the whole point: a debug line that is
 * formatted and then thrown away still costs a vsnprintf of up to 4 KiB and a
 * hostcall crossing. */
#define PHX_HC_LOG_LEVEL "phx.log.level"       /* () -> i32 */
#define PHX_HC_LOG_VWRITE "phx.log.vwrite"     /* (const char* fmt, u64 a0..a3) */
#define PHX_HC_CLOCK_NOW_NS "phx.clock.now_ns" /* () -> u64 */
#define PHX_HC_CLOCK_VSYNC_NS "phx.clock.vsync_ns"
#define PHX_HC_ABORT "phx.abort"           /* (const char* why) */
#define PHX_HC_GETENV "phx.getenv"         /* (const char* name, char* buf, u32 cap) -> i32 len */
#define PHX_HC_SYSINFO_ABI "phx.sysinfo.abi"

/* window (docs/HOSTCALL_ABI.md) */
#define PHX_HC_WINDOW_CREATE "phx.window.create"   /* (u32 w, u32 h, const char* title) -> i64 win */
#define PHX_HC_WINDOW_DESTROY "phx.window.destroy" /* (i64 win) -> 0 */
#define PHX_HC_WINDOW_SIZE "phx.window.size"       /* (i64 win) -> (w<<32)|h */
#define PHX_HC_WINDOW_SHOW "phx.window.show"
#define PHX_HC_WINDOW_SWAP "phx.window.swap"
#define PHX_HC_WINDOW_HZ "phx.window.hz"
#define PHX_HC_WINDOW_TITLE "phx.window.title"

// ---------------------------------------------------------------------------
// Window extension used by guest/compat/native_window/external_window.h.
//
// The documented window group creates a *host* window from scratch; the guest,
// though, receives a surface id from its platform layer (on HarmonyOS an ArkTS
// XComponent hands over a decimal surface id) and must turn that into an
// OHNativeWindow.  These three calls are the guest-side extension that makes
// that mapping possible, and they are deliberately separate from the documented
// group so an implementation of the documented calls alone still works: when a
// host has not registered them, phx_guest_window_* degrade to a locally
// invented handle (see oh_compat.cpp), exactly the "fake handle until the
// platform agent lands" behaviour the port needs today.
//
//   phx.window.surface_id        (i64 win)                    -> u64 surface id
//   phx.window.acquire_surface   (u64 surface id)             -> i64 win
//   phx.window.set_geometry      (i64 win, u32 w, u32 h)      -> i32 0 on success
//   phx.window.geometry          (i64 win)                    -> (w<<32)|h
//   phx.window.hz                (i64 win)                    -> u32
// ---------------------------------------------------------------------------
#define PHX_HC_WINDOW_SURFACE_ID "phx.window.surface_id"
#define PHX_HC_WINDOW_ACQUIRE_SURFACE "phx.window.acquire_surface"
#define PHX_HC_WINDOW_SET_GEOMETRY "phx.window.set_geometry"
#define PHX_HC_WINDOW_GEOMETRY "phx.window.geometry"
/* (i64 win) -> u32 scale.  The output scale (wl_output.scale), 1 when unknown.
 * WINDOW_SIZE/GEOMETRY stay in LOGICAL surface-local units because that is what
 * the compositor's configure and its pointer/touch coordinates use; the guest
 * multiplies by this to size its render target in device pixels.  Without it
 * Unity allocates a logical-sized buffer and the compositor stretches it, which
 * is what makes a HiDPI screen look soft. */
#define PHX_HC_WINDOW_BUFFER_SCALE "phx.window.buffer_scale"

/* input / audio / fs (documented elsewhere; listed for the proxies) */
#define PHX_HC_INPUT_POLL "phx.input.poll"
#define PHX_HC_INPUT_WAIT "phx.input.wait"
#define PHX_HC_INPUT_INJECT "phx.input.inject"
#define PHX_HC_AUDIO_OPEN "phx.audio.open"
#define PHX_HC_AUDIO_WRITE "phx.audio.write"
#define PHX_HC_AUDIO_CLOSE "phx.audio.close"
#define PHX_HC_AUDIO_LATENCY "phx.audio.latency"
#define PHX_HC_AUDIO_PAUSE "phx.audio.pause"
#define PHX_HC_AUDIO_RESUME "phx.audio.resume"
#define PHX_HC_FS_APK_OPEN "phx.fs.apk_open"
#define PHX_HC_VSYNC_WAIT "phx.vsync.wait"

/* audio sinks (host/platform/audio.h, "OpenSL ES" and "AAudio" sections).
 * Registered by RegisterAudioHostcalls() in host/platform/audio_alsa.cpp; the
 * guest side of them is guest/proxy/src/opensles_proxy.c and aaudio_proxy.c.
 *
 *   phx.sl.engine_create        (i32 rate, i32 ch, i32 fmt)                 -> i64
 *   phx.sl.engine_destroy       (i64 engine)                               -> 0
 *   phx.sl.player_create        (i64 engine, i32 rate, i32 ch, i32 fmt,
 *                                i32 buffer_frames)                        -> i64
 *   phx.sl.player_enqueue       (i64 player, const void* data, i32 bytes)  -> 0
 *   phx.sl.player_play_state    (i64 player, i32 state)                    -> 0
 *   phx.sl.player_position_ms   (i64 player, i32* out_ms)                  -> 0
 *   phx.sl.player_clear         (i64 player)                               -> 0
 *   phx.sl.player_destroy       (i64 player)                               -> 0
 *
 *   phx.aaudio.open             (i32 rate, i32 ch, i32 fmt, i32 device,
 *                                i32 dir, i32 sharing, i32 perf,
 *                                i32 capacity_frames)                      -> i64
 *   phx.aaudio.write            (i64 s, const void* data, i32 frames)      -> i32
 *   phx.aaudio.read             (i64 s, void* data, i32 frames)            -> i32
 *   phx.aaudio.new_burst       (i64 s, i32 frames)                        -> 0
 *   phx.aaudio.control          (i64 s, i32 ctrl, i32 value)               -> 0
 *   phx.aaudio.info             (i64 s, void* AudioStreamInfo[64])         -> 0
 *   phx.aaudio.timestamp        (i64 s, void* AaudioTimestamp[16])         -> 0
 *   phx.aaudio.close            (i64 s)                                    -> 0
 *   phx.aaudio.latency          (i64 s)                                    -> u64 ns
 * Errors come back as negative errno in the result register; a handle of 0 or
 * negative means "no stream", which the proxies report as an OpenSL ES / AAudio
 * error code. */
#define PHX_HC_SL_ENGINE_CREATE "phx.sl.engine_create"
#define PHX_HC_SL_ENGINE_DESTROY "phx.sl.engine_destroy"
#define PHX_HC_SL_PLAYER_CREATE "phx.sl.player_create"
#define PHX_HC_SL_PLAYER_ENQUEUE "phx.sl.player_enqueue"
#define PHX_HC_SL_PLAYER_PLAY_STATE "phx.sl.player_play_state"
#define PHX_HC_SL_PLAYER_POSITION_MS "phx.sl.player_position_ms"
#define PHX_HC_SL_PLAYER_CLEAR "phx.sl.player_clear"
#define PHX_HC_SL_PLAYER_DESTROY "phx.sl.player_destroy"
#define PHX_HC_AAUDIO_OPEN "phx.aaudio.open"
#define PHX_HC_AAUDIO_WRITE "phx.aaudio.write"
#define PHX_HC_AAUDIO_READ "phx.aaudio.read"
#define PHX_HC_AAUDIO_NEW_BURST "phx.aaudio.new_burst"
#define PHX_HC_AAUDIO_CONTROL "phx.aaudio.control"
#define PHX_HC_AAUDIO_INFO "phx.aaudio.info"
#define PHX_HC_AAUDIO_TIMESTAMP "phx.aaudio.timestamp"
#define PHX_HC_AAUDIO_CLOSE "phx.aaudio.close"
#define PHX_HC_AAUDIO_LATENCY "phx.aaudio.latency"

/* TapTap SDK bridge.  The guest stubs com/tds/common/bridge/Bridge and queues
 * every callHandler / registerHandler request; these two move them across.
 * The host owns TLS and the OAuth flow (see host/src/tapsdk.cpp). */
#define PHX_HC_SDK_REQUEST "phx.sdk.request" /* (const char* json, u64 len, u64 id) -> u64 accepted */
#define PHX_HC_SDK_POLL "phx.sdk.poll"       /* (char* out, u64 cap, u64* out_id) -> u64 bytes, 0 = none */

/* Name resolution.  Android bionic resolves names by asking netd over
 * /dev/socket/dnsproxyd; there is no netd here and no /etc/resolv.conf path, so
 * guest/src/platform/net_dns.cpp interposes getaddrinfo and asks the host.
 *
 *   (const char* node, const char* service, void* out, u64 cap) -> u64 bytes written
 *
 * The answer is flat and self-describing so neither side has to agree on a
 * struct addrinfo layout (the host's differs from bionic's):
 *
 *   [u32 count]  then count * { u8 family; u8 protocol; u16 port; u8 addr[16]; u32 socktype; }
 *
 * family is AF_INET (addr[0..3]) or AF_INET6 (addr[0..15]); port already has the
 * service applied.  Returns 0 when the name could not be resolved. */
#define PHX_HC_NET_RESOLVE "phx.net.resolve"

/* TLS trust anchors.  The guest's javax/net/ssl/X509TrustManager facade returns
 * these to Unity's native verifier; with none, every HTTPS request the game
 * makes itself fails with `Curl error 60: Cert verify failed`.  The host walks
 * its PEM bundle and returns one DER certificate per call:
 *
 *   (void* out, u64 cap) -> u64 bytes written, 0 = no more
 *
 * The host decodes base64; the guest stores raw DER and validates the 0x30
 * SEQUENCE prefix plus a 256..16384 length, so malformed input is dropped. */
#define PHX_HC_NET_TRUST_ROOTS "phx.net.trust_roots"
/* Identity the guest reports to the game.  The launcher fills these from its
 * config so the game sees the real machine rather than a spoofed phone.
 *   (char* out, u64 cap) -> u64 bytes written, 0 = unavailable */
#define PHX_HC_IDENTITY_LANGUAGE "phx.identity.language"
#define PHX_HC_IDENTITY_DEVICE_MODEL "phx.identity.device_model"
#define PHX_HC_IDENTITY_MANUFACTURER "phx.identity.manufacturer"

/* Live Unity scene & score telemetry + host->guest quick action channel.
 * (const PhxGameTelemetry* report) -> (action_seq << 32) | action_code */
#define PHX_HC_GAME_TELEMETRY "phx.game.telemetry"

// ---------------------------------------------------------------------------
// Shared enums for the argument packing above.  Kept next to the names so both
// sides of a call read the same numbers.
// ---------------------------------------------------------------------------

/* phx.input.inject / phx.input.poll event, matches docs/HOSTCALL_ABI.md */
typedef struct PhxInputEvent {
  int64_t time_ns;
  float x, y;
  int32_t action;      /* 0=down 1=up 2=move 3=cancel */
  int32_t pointer_id;
} PhxInputEvent;

enum {
  PHX_INPUT_DOWN = 0,
  PHX_INPUT_UP = 1,
  PHX_INPUT_MOVE = 2,
  PHX_INPUT_CANCEL = 3,
};

/* phx.audio.open format argument (AAudio-shaped) */
enum {
  PHX_AUDIO_FORMAT_S16 = 1,
  PHX_AUDIO_FORMAT_FLOAT = 2,
};

enum {
  PHX_GAME_ACTION_NONE = 0,
  PHX_GAME_ACTION_PAUSE = 1,
  PHX_GAME_ACTION_RETRY = 2,
  PHX_GAME_ACTION_BACK = 3,
};

typedef struct PhxGameTelemetry {
  uint32_t size;
  int32_t build_index;
  uint8_t in_level;
  uint8_t is_playing;
  uint8_t is_paused;
  uint8_t in_collections;
  uint8_t in_chapter_sel;
  uint8_t has_score_rect;
  uint8_t reserved0;
  uint8_t reserved1;
  int32_t perfect;
  int32_t good;
  int32_t bad;
  int32_t miss;
  int32_t combo;
  int32_t max_combo;
  float score;
  float percent;
  float score_right_x;
  float score_bottom_y;
  float score_height;
  uint32_t ack_action_seq;
  char scene_name[128];
} PhxGameTelemetry;

// Reads a host environment variable ("PHX_*") into `buffer`.
//
// The host owns the environment (docs/HOSTCALL_ABI.md), so getenv(3) in the
// guest answers about a different environment.  Returns the byte count written
// (excluding the terminator), or <= 0 when the variable is unset or the host
// has not registered `phx.getenv`.
static inline int64_t phx_hc_getenv(const char *name, char *buffer, uint64_t capacity) {
  if (!name || !buffer || capacity == 0) return 0;
  buffer[0] = '\0';
  const uint64_t written = phx_hc3(PHX_HC_GETENV, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)buffer, capacity);
  if ((int64_t)written <= 0) return 0;
  if (written >= capacity) buffer[capacity - 1] = '\0';
  return (int64_t)written;
}

static inline uint32_t phx_pack_size(uint32_t w, uint32_t h) { return (w << 16) | (h & 0xffffu); }
static inline uint32_t phx_unpack_w(uint64_t packed) { return (uint32_t)((packed >> 32) & 0xffffffffu); }
static inline uint32_t phx_unpack_h(uint64_t packed) { return (uint32_t)(packed & 0xffffffffu); }

#ifdef __cplusplus
}  // extern "C"
#endif
