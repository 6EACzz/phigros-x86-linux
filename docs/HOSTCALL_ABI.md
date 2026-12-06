# Hostcall ABI (guest ↔ host)

All hostcalls use `svc #3`: `x17` points at a NUL-terminated name in guest
memory (identity mapped, so the host reads it directly); arguments are passed
in `x0..x7` (and `v0..v7` for FP), the result is returned in `x0` (`v0` for FP
returns).  The host function table is registered with
`phx::RegisterHostFn(name, fn)`.

Names are grouped by subsystem: `phx.<group>.<verb>`.

## core

| name | args | returns | notes |
|---|---|---|---|
| `phx.log.write` | `const char* msg` | `i32` | append to the host log (stderr / log file) |
| `phx.log.vwrite` | `const char* fmt, uint64_t a0..a3` | `i32` | quick formatting helper |
| `phx.clock.now_ns` | – | `u64` | CLOCK_MONOTONIC |
| `phx.clock.vsync_ns` | – | `u64` | current refresh period |
| `phx.abort` | `const char* why` | – | fatal |
| `phx.getenv` | `const char* name, char* buf, u32 cap` | `i32` len | host environment (PHX_*) |

## window

| name | args | returns |
|---|---|---|
| `phx.window.create` | `u32 w, u32 h, const char* title` | `i64` handle |
| `phx.window.destroy` | `i64 win` | 0 |
| `phx.window.size` | `i64 win` | `(w<<32) \| h` |
| `phx.window.show` | `i64 win` | 0 |
| `phx.window.swap` | `i64 win` | 0 (blocks until vblank when vsync on) |
| `phx.window.hz` | `i64 win` | `u32` refresh rate |
| `phx.window.title` | `i64 win, const char*` | 0 |

Vsync is driven by `wl_surface.frame` callbacks: `phx.window.swap` blocks until
the callback for the frame just committed arrives (`HostWindow::WaitForFrame`,
1 s timeout so a wedged compositor degrades to a slow loop instead of a
deadlock), and the measured period is published through
`phx::platform::SetVsyncSource()` so `phx.clock.vsync_ns` /
`phx.clock.vsync_deadline_ns` report the compositor's real cadence. When the
compositor advertises `wp_presentation` (sway 1.11 does) the page-flip
timestamp and nominal output period are also recorded, and the refresh rate
reported by `phx.window.hz` prefers that value. `wp_fifo_manager_v1` is bound
opportunistically for an explicit refresh barrier; sway does not advertise it,
so there the frame callback is the only pacing mechanism. `PHX_NO_FIFO=1`
disables the barrier on compositors that do advertise it.

`ANativeWindow*` values that travel through the guest are opaque tokens issued
by the guest-side `libandroid` proxy and understood by the guest-side `libEGL`
proxy (e.g. `0x50000000 | id`); they are not host pointers.

### Token -> host surface

`host/platform/window_wayland.cpp` keeps `token = 0x50000000 | id` for every
window it creates. The three EGL window-surface entry points
(`eglCreateWindowSurface`, `eglCreatePlatformWindowSurface`,
`eglCreatePlatformWindowSurfaceEXT`) pass their `win`/`native_window` argument
through `phx::glhost::TranslateNativeWindow()` (`host/platform/gles_host.cpp`,
declared in `gles_host.h`) before calling the driver:

* `0` -> `EGL_NO_SURFACE`;
* a value with bits above 32 set, or without the `0x5000xxxx` prefix -> passed
  through unchanged, so host code may also hand in a real `wl_egl_window*`;
* otherwise the id is looked up in the window table and the window's
  `wl_egl_window*` is returned (the token is `Show()`n first, so the first
  surface creation is also what maps the toplevel);
* an unknown id logs
  `[phx] gl: eglCreateWindowSurface with unknown window token 0x...` and
  returns `EGL_NO_SURFACE`, so a stale token fails visibly instead of
  dereferencing host memory.

`eglGetPlatformDisplayEXT(EGL_PLATFORM_WAYLAND_KHR, ...)` does not accept a
token: it needs the real `wl_display*`. Mesa picks it up from the window layer
via `phx::glhost::WaylandDisplayForEgl()`, which returns the display of the most
recently created window; with no window, EGL goes surfaceless.

## input

`struct PhxInputEvent { int64_t time_ns; float x, y; int32_t action; int32_t pointer_id; }`
(action: 0=down 1=up 2=move 3=cancel)

| name | args | returns |
|---|---|---|
| `phx.input.poll` | `void* buf, u32 cap` | `i32` number of events written |
| `phx.input.wait` | `u32 timeout_us, void* buf, u32 cap` | `i32` |
| `phx.input.inject` | `const struct PhxInputEvent* ev` | 0 |

## audio

| name | args | returns |
|---|---|---|
| `phx.audio.open` | `i32 rate, i32 channels, i32 format, i32 burst_frames, i32 usage` | `i64` handle |
| `phx.audio.write` | `i64 h, const void* data, i32 frames, i32 timeout_ms` | `i32` frames written |
| `phx.audio.close` | `i64 h` | 0 |
| `phx.audio.latency` | `i64 h` | `u64` ns |
| `phx.audio.pause` / `phx.audio.resume` | `i64 h` | 0 |

## GL / EGL

The guest-side `libEGL.so` / `libGLESv2.so` proxies are generated from
`gl.xml`; each entry point forwards to a hostcall named after the function
itself (`eglSwapBuffers`, `glDrawArrays`, …).  The host dispatcher resolves the
real function with `dlopen("libEGL.so.1"/"libGLESv2.so.2")` + `dlsym` and
marshals arguments per the generated prototype.  Pointers are passed through
unchanged (identity mapping).

### Wire form

Two forms exist, and the generator picks one per entry point:

* **register form** (1213 of 1247 hostcalls).  The guest stub is exactly

  ```
  adr x17, 1f        ; x17 -> "glClearColor\0"
  svc #3
  ret
  1: .asciz "glClearColor"
  ```

  and the arguments stay where the AAPCS64 compiler left them: integer and
  pointer arguments in `x0..x7`, `float`/`double` arguments in `v0..v7`.  The
  host reads `x[0..7]` / `v[0..7]` and narrows each value back to its declared
  width before calling the real function.  The result comes back in `x0`
  (integer/pointer) or the low word of `v0` (float/double).  Because the stub
  never touches the argument registers, the guest ABI is bit-for-bit the native
  one — no manual marshalling and no risk of a class-reordering bug.

* **packed form** (34 hostcalls: `glBlitFramebuffer`, `glCompressedTexImage3D`,
  `glCopyImageSubData`, …).  When a prototype needs more than 8 integer or more
  than 8 floating-point registers, the guest stub builds `uint64_t args[N]` of
  bit patterns and issues `phx_packed_hostcall(name, args, count)`, whose asm
  moves them to `x17 = name`, `x0 = args`, `x1 = count` before the `svc #3`.
  The host reads `x[0]` (array) and `x[1]` (count) and passes the same register
  file through to the dispatcher, so the ABI stays one `HostFn`.

Strings the driver *returns* (`glGetString`, `glGetStringi`, `eglQueryString`)
cannot be handed back as guest pointers, because they live in host memory the
guest cannot read.  They are copied into a per-thread 16 KB staging buffer
inside the guest arena first; `phx.gl.scratch` lets the guest create that buffer
explicitly.

### Entry point inventory

`tools/gen_gl_bridge.py` generates one hostcall per entry point from the Khronos
registries.  Current totals (**1248 entry points**, **1247 hostcalls** -- every
one of them except `eglGetProcAddress`, see below):

| family | count | source |
|---|---|---|
| GL core | 358 | `GL_ES_VERSION_2_0/3_0/3_1/3_2` |
| GL extensions | 732 | every `<extension supported="gles1\|gles2">` |
| **GL total** | **1090** | |
| EGL core | 44 | `EGL_VERSION_1_0..1_5` |
| EGL extensions | 114 | every `<extension supported="egl">` |
| **EGL total** | **158** | |

`eglGetProcAddress` is deliberately *not* a hostcall: the guest implementation
resolves against the weak externs of every stub the generated `libGLESv2.so`
exports and returns 0 for anything else, which is what a driver without the
extension returns anyway.

Names the host driver does not implement are reported once as
`[phx] GL bridge: <name> not provided by the driver` and then answer 0.

### Support hostcalls (not entry-point passthroughs)

| name | args | returns |
|---|---|---|
| `phx.gl.scratch` | `u32 bytes` | `u64` guest address (or 0) |
| `phx.gl.stats` | `u64* out` (3 × u64: calls, misses, packed) | 0 |
| `phx.gl.probe` | `const char* name` | `u32` 1 = driver provides it |

Regenerate with `python3 tools/gen_gl_bridge.py` (idempotent; `--check` fails if
the checked-in output is stale).  The registry XMLs are cached under
`.deps/reg/` and downloaded from Khronos if missing.

## guest stdio / misc

Guest bionic's `libc` provides stdio; only things the host must inject:

| name | args | returns |
|---|---|---|
| `phx.fs.apk_open` | `const char* apk, const char* entry, u64* out_len` | `i32` fd |
| `phx.sysinfo.abi` | – | `u32` 1=host x86_64 |
