// gl_smoke: proves the whole graphics path on this box.
//
// What it exercises, in the order the game will use it:
//
//   1. host/platform/window_wayland.cpp creates an xdg-shell toplevel on the
//      compositor named by $WAYLAND_DISPLAY (sway headless in CI, a real session
//      on a desktop);
//   2. host/platform/gles_host.cpp dlopen()s libEGL.so.1 / libGLESv2.so.2 and
//      brings up EGL_PLATFORM_WAYLAND_KHR on that surface -- or falls back to
//      EGL_PLATFORM_SURFACELESS_MESA with an FBO when there is no compositor,
//      which is the path a headless CI run takes;
//   3. the *generated* dispatcher host/platform/gl_dispatch.cpp is called
//      through its real hostcall entry points (phx::glhost::H_glClear and
//      friends), so this is not a test of Mesa through our own wrappers: the
//      argument marshalling, the type conversion and the return path are the
//      ones the guest will use;
//   4. 60 frames of alternating red/green are drawn, each one swapped through
//      phx.window.swap, which blocks on a Wayland frame callback (vsync);
//   5. frame 30 is read back with glReadPixels and written to a PPM;
//   6. the EGL/GL strings, the refresh rate, the measured frame period and the
//      bridge statistics are printed, so a failing box shows *where* it broke.
//
// Build:
//   cmake --build build-gl -j6 --target gl_smoke
// Run (headless compositor):
//   XDG_RUNTIME_DIR=$PWD/run WLR_BACKENDS=headless WLR_RENDERER=pixman \
//     sway --unsupported-gpu -d > /dev/null 2>&1 &
//   WAYLAND_DISPLAY=wayland-1 ./build-gl/host/platform/gl_smoke --frames 60 --out frames.ppm
// Run (no compositor at all):
//   ./build-gl/host/platform/gl_smoke --surfaceless --out frames.ppm
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

#include "phx/hostcall.h"
#include "phx/runtime.h"

#include "gl_api_types.h"
#include "gl_dispatch.h"
#include "gles_host.h"
#include "window.h"

namespace {

// The generated hostcalls take the guest's register snapshot, so the smoke test
// drives them exactly the way the hostcall trampoline does: fill x[] / v[], call
// H_xxx, read the result back out of x[0].
struct Regs {
  uint64_t x[8] = {};
  alignas(16) phx::Vec128 v[8] = {};
  uint64_t result() const { return x[0]; }
};

Regs Make() { return Regs(); }

void Set(Regs& regs, int index, uint64_t value) { regs.x[index] = value; }

template <typename T>
uint64_t Ptr(T* pointer) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pointer));
}

struct Gl {
  PFN_glGetString get_string = nullptr;
  PFN_glClearColor clear_color = nullptr;
  PFN_glClear clear = nullptr;
  PFN_glViewport viewport = nullptr;
  PFN_glReadPixels read_pixels = nullptr;
  PFN_glGetError get_error = nullptr;
  PFN_glFinish finish = nullptr;
};

bool WritePpm(const std::string& path, const std::vector<uint8_t>& rgb, int width, int height) {
  FILE* file = std::fopen(path.c_str(), "wb");
  if (!file) {
    std::fprintf(stderr, "gl_smoke: cannot write %s: %s\n", path.c_str(), std::strerror(errno));
    return false;
  }
  std::fprintf(file, "P6\n%d %d\n255\n", width, height);
  // glReadPixels returns bottom-up rows; PPM stores top-down.
  for (int y = height - 1; y >= 0; --y) {
    std::fwrite(rgb.data() + size_t(y) * size_t(width) * 3, 1, size_t(width) * 3, file);
  }
  std::fclose(file);
  return true;
}

struct Options {
  int frames = 60;
  int width = 640;
  int height = 360;
  bool surfaceless = false;
  bool fullscreen = false;
  // Optional mid-run resize: proves wl_egl_window_resize + EGL re-query work,
  // which is what the guest's SurfaceHolder -> setBuffersGeometry path needs.
  int resize_width = 0;
  int resize_height = 0;
  std::string out = "gl_smoke.ppm";
  std::string title = "Phigros gl_smoke";
};

Options ParseArgs(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (std::strcmp(arg, "--frames") == 0) {
      if (const char* value = next()) options.frames = std::atoi(value);
    } else if (std::strcmp(arg, "--size") == 0) {
      if (const char* value = next()) std::sscanf(value, "%dx%d", &options.width, &options.height);
    } else if (std::strcmp(arg, "--out") == 0) {
      if (const char* value = next()) options.out = value;
    } else if (std::strcmp(arg, "--title") == 0) {
      if (const char* value = next()) options.title = value;
    } else if (std::strcmp(arg, "--surfaceless") == 0) {
      options.surfaceless = true;
    } else if (std::strcmp(arg, "--fullscreen") == 0) {
      options.fullscreen = true;
    } else if (std::strcmp(arg, "--resize") == 0) {
      if (const char* value = next()) {
        std::sscanf(value, "%dx%d", &options.resize_width, &options.resize_height);
      }
    } else if (std::strcmp(arg, "--help") == 0) {
      std::printf(
          "usage: gl_smoke [--frames N] [--size WxH] [--out FILE.ppm]\n"
          "                [--title T] [--surfaceless] [--fullscreen]\n"
          "                [--resize WxH]\n");
      std::exit(0);
    } else {
      std::fprintf(stderr, "gl_smoke: unknown argument %s\n", arg);
      std::exit(2);
    }
  }
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  const Options options = ParseArgs(argc, argv);

  if (!phx::glhost::Initialize()) {
    std::fprintf(stderr, "gl_smoke: FAIL: Mesa EGL is not loadable\n");
    return 1;
  }

  // ---- 1. window ---------------------------------------------------------
  phx::platform::HostWindow window;
  bool have_window = false;
  if (!options.surfaceless) {
    have_window = window.Create(static_cast<uint32_t>(options.width),
                                static_cast<uint32_t>(options.height), options.title);
    if (have_window) {
      std::printf("gl_smoke: window id=%u token=0x%llx %ux%u\n", window.id(),
                  static_cast<unsigned long long>(window.Token()), window.width(),
                  window.height());
      window.Show();
      if (options.fullscreen) window.SetFullscreen(true);
    } else {
      std::printf("gl_smoke: no compositor, using the surfaceless fallback\n");
    }
  }

  // ---- 2. EGL ------------------------------------------------------------
  auto egl_get_proc_address =
      reinterpret_cast<PFN_eglGetProcAddress>(phx::glhost::LoadEglSymbol("eglGetProcAddress"));
  auto egl_query_string =
      reinterpret_cast<PFN_eglQueryString>(phx::glhost::LoadEglSymbol("eglQueryString"));
  auto egl_get_display =
      reinterpret_cast<PFN_eglGetDisplay>(phx::glhost::LoadEglSymbol("eglGetDisplay"));
  auto egl_initialize =
      reinterpret_cast<PFN_eglInitialize>(phx::glhost::LoadEglSymbol("eglInitialize"));
  auto egl_choose_config =
      reinterpret_cast<PFN_eglChooseConfig>(phx::glhost::LoadEglSymbol("eglChooseConfig"));
  auto egl_create_context =
      reinterpret_cast<PFN_eglCreateContext>(phx::glhost::LoadEglSymbol("eglCreateContext"));
  auto egl_create_window_surface = reinterpret_cast<PFN_eglCreateWindowSurface>(
      phx::glhost::LoadEglSymbol("eglCreateWindowSurface"));
  auto egl_create_pbuffer_surface = reinterpret_cast<PFN_eglCreatePbufferSurface>(
      phx::glhost::LoadEglSymbol("eglCreatePbufferSurface"));
  auto egl_make_current =
      reinterpret_cast<PFN_eglMakeCurrent>(phx::glhost::LoadEglSymbol("eglMakeCurrent"));
  auto egl_swap_buffers =
      reinterpret_cast<PFN_eglSwapBuffers>(phx::glhost::LoadEglSymbol("eglSwapBuffers"));

  auto egl_get_error =
      reinterpret_cast<PFN_eglGetError>(phx::glhost::LoadEglSymbol("eglGetError"));
  auto egl_bind_api =
      reinterpret_cast<PFN_eglBindAPI>(phx::glhost::LoadEglSymbol("eglBindAPI"));
  auto egl_query_surface =
      reinterpret_cast<PFN_eglQuerySurface>(phx::glhost::LoadEglSymbol("eglQuerySurface"));

  if (!egl_get_display || !egl_initialize) {
    std::fprintf(stderr, "gl_smoke: FAIL: libEGL has no eglGetDisplay/eglInitialize\n");
    return 1;
  }

  EGLDisplay display = EGL_NO_DISPLAY;
  const char* platform_name = "unknown";
  if (have_window) {
    // EGL_PLATFORM_WAYLAND_KHR = 0x31D8.  The display connection is the one the
    // window already holds; Mesa looks at the wl_display behind the native
    // display handle.
    auto get_platform_display = reinterpret_cast<PFN_eglGetPlatformDisplayEXT>(
        egl_get_proc_address("eglGetPlatformDisplayEXT"));
    void* native_display = phx::glhost::WaylandDisplayForEgl();
    if (get_platform_display && native_display) {
      display = get_platform_display(0x31D8 /*EGL_PLATFORM_WAYLAND_KHR*/, native_display, nullptr);
      platform_name = "wayland";
    }
    if (display == EGL_NO_DISPLAY) {
      display = egl_get_display(EGL_DEFAULT_DISPLAY);
      platform_name = "wayland(default)";
    }
  } else {
    // EGL_PLATFORM_SURFACELESS_MESA = 0x31DD, which is what llvmpipe renders
    // into with no compositor at all.
    auto get_platform_display = reinterpret_cast<PFN_eglGetPlatformDisplayEXT>(
        egl_get_proc_address("eglGetPlatformDisplayEXT"));
    if (get_platform_display) {
      display = get_platform_display(0x31DD, EGL_DEFAULT_DISPLAY, nullptr);
      platform_name = "surfaceless";
    }
    if (display == EGL_NO_DISPLAY) {
      display = egl_get_display(EGL_DEFAULT_DISPLAY);
      platform_name = "default";
    }
  }
  if (display == EGL_NO_DISPLAY) {
    std::fprintf(stderr, "gl_smoke: FAIL: eglGetDisplay returned EGL_NO_DISPLAY\n");
    return 1;
  }

  EGLint major = 0;
  EGLint minor = 0;
  if (!egl_initialize(display, &major, &minor)) {
    std::fprintf(stderr, "gl_smoke: FAIL: eglInitialize 0x%x\n", egl_get_error());
    return 1;
  }
  std::printf("gl_smoke: egl %d.%d via EGL_PLATFORM=%s (%s)\n", major, minor, platform_name,
              egl_query_string(display, EGL_VENDOR));

  egl_bind_api(EGL_OPENGL_ES_API);
  const EGLint config_attribs[] = {EGL_SURFACE_TYPE,
                                   have_window ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT,
                                   EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                   EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE};
  EGLConfig config = nullptr;
  EGLint config_count = 0;
  if (!egl_choose_config(display, config_attribs, &config, 1, &config_count) || config_count == 0) {
    std::fprintf(stderr, "gl_smoke: FAIL: eglChooseConfig 0x%x\n", egl_get_error());
    return 1;
  }

  const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext context = egl_create_context(display, config, EGL_NO_CONTEXT, context_attribs);
  if (context == EGL_NO_CONTEXT) {
    std::fprintf(stderr, "gl_smoke: FAIL: eglCreateContext 0x%x\n", egl_get_error());
    return 1;
  }

  EGLSurface surface = EGL_NO_SURFACE;
  if (have_window) {
    // The token -> wl_egl_window translation the guest relies on: the smoke test
    // goes through the same host helper the generated eglCreateWindowSurface
    // hostcall calls.
    surface = egl_create_window_surface(
        display, config,
        phx::glhost::TranslateNativeWindow(
            reinterpret_cast<void*>(static_cast<uintptr_t>(window.Token()))),
        nullptr);
    if (surface == EGL_NO_SURFACE) {
      std::fprintf(stderr, "gl_smoke: FAIL: eglCreateWindowSurface 0x%x\n", egl_get_error());
      return 1;
    }
  } else {
    const EGLint pbuffer_attribs[] = {EGL_WIDTH, options.width, EGL_HEIGHT, options.height,
                                      EGL_NONE};
    surface = egl_create_pbuffer_surface(display, config, pbuffer_attribs);
    if (surface == EGL_NO_SURFACE) {
      std::fprintf(stderr, "gl_smoke: FAIL: eglCreatePbufferSurface 0x%x\n", egl_get_error());
      return 1;
    }
  }

  if (!egl_make_current(display, surface, surface, context)) {
    std::fprintf(stderr, "gl_smoke: FAIL: eglMakeCurrent 0x%x\n", egl_get_error());
    return 1;
  }

  EGLint surface_width = 0;
  EGLint surface_height = 0;
  egl_query_surface(display, surface, EGL_WIDTH, &surface_width);
  egl_query_surface(display, surface, EGL_HEIGHT, &surface_height);
  std::printf("gl_smoke: surface %dx%d\n", surface_width, surface_height);

  // ---- 3. GL strings through the generated bridge ------------------------
  Gl gl;
  gl.get_string = reinterpret_cast<PFN_glGetString>(phx::glhost::LoadGlesSymbol("glGetString"));
  gl.clear_color = reinterpret_cast<PFN_glClearColor>(phx::glhost::LoadGlesSymbol("glClearColor"));
  gl.clear = reinterpret_cast<PFN_glClear>(phx::glhost::LoadGlesSymbol("glClear"));
  gl.viewport = reinterpret_cast<PFN_glViewport>(phx::glhost::LoadGlesSymbol("glViewport"));
  gl.read_pixels = reinterpret_cast<PFN_glReadPixels>(phx::glhost::LoadGlesSymbol("glReadPixels"));
  gl.get_error = reinterpret_cast<PFN_glGetError>(phx::glhost::LoadGlesSymbol("glGetError"));
  gl.finish = reinterpret_cast<PFN_glFinish>(phx::glhost::LoadGlesSymbol("glFinish"));
  if (!gl.clear || !gl.clear_color) {
    std::fprintf(stderr, "gl_smoke: FAIL: libGLESv2 has no glClear/glClearColor\n");
    return 1;
  }

  auto dump_string = [&](const char* name, GLenum enum_value) {
    Regs regs = Make();
    Set(regs, 0, enum_value);
    phx::glhost::H_glGetString(regs.x, regs.v);
    const char* text = reinterpret_cast<const char*>(static_cast<uintptr_t>(regs.result()));
    std::printf("gl_smoke: %s = %s\n", name, text ? text : "(null)");
  };
  dump_string("GL_VENDOR", 0x1F00);
  dump_string("GL_RENDERER", 0x1F01);
  dump_string("GL_VERSION", 0x1F02);
  dump_string("GL_SHADING_LANGUAGE_VERSION", 0x8B8C);

  // ---- 4. 60 frames, red/green alternating -------------------------------
  gl.viewport(0, 0, surface_width, surface_height);
  // glReadPixels with GL_RGBA writes 4 bytes per pixel; the conversion to RGB
  // happens below, so the staging buffer is RGBA-sized.
  std::vector<uint8_t> pixels(size_t(surface_width) * size_t(surface_height) * 4, 0);
  // The mid-run capture goes into its own buffer: the post-loop readback below
  // overwrites `pixels`, so sharing one buffer would silently turn
  // "captured_frame=N" into "captured the last frame".
  std::vector<uint8_t> captured_pixels;
  bool captured = false;
  bool frames_presented = true;
  const int capture_frame = options.frames / 2;

  for (int frame = 0; frame < options.frames; ++frame) {
    const bool red = (frame & 1) == 0;
    // Drive glClearColor through its hostcall (float arguments arrive in v0..v3)
    // and glClear through its own, so both marshalling paths are covered.
    Regs color = Make();
    color.v[0].lo = [&] {
      float value = red ? 1.0f : 0.0f;
      uint32_t bits;
      std::memcpy(&bits, &value, sizeof bits);
      return static_cast<uint64_t>(bits);
    }();
    // Green on odd frames, so a correct readback is unambiguously red or green.
    color.v[1].lo = [&] {
      float value = red ? 0.0f : 1.0f;
      uint32_t bits;
      std::memcpy(&bits, &value, sizeof bits);
      return static_cast<uint64_t>(bits);
    }();
    color.v[2].lo = 0;
    color.v[3].lo = 0;
    phx::glhost::H_glClearColor(color.x, color.v);

    Regs clear = Make();
    Set(clear, 0, 0x4000 /*GL_COLOR_BUFFER_BIT*/);
    phx::glhost::H_glClear(clear.x, clear.v);

    if (have_window && options.resize_width > 0 && frame == options.frames / 3) {
      // Resize mid-run: the compositor is told about the new geometry through
      // wl_egl_window_resize, and EGL must report the new surface size without
      // us recreating the surface.
      window.Resize(static_cast<uint32_t>(options.resize_width),
                    static_cast<uint32_t>(options.resize_height));
      window.Dispatch();
      EGLint new_width = 0;
      EGLint new_height = 0;
      egl_query_surface(display, surface, EGL_WIDTH, &new_width);
      egl_query_surface(display, surface, EGL_HEIGHT, &new_height);
      // xdg-shell has no "set my size" request: the compositor owns the
      // toplevel geometry and answers a local resize with its own configure.
      // Under sway's headless backend that configure is "fill the output", so
      // the reported size is the compositor's decision, not ours.  What this
      // line proves is the whole path: wl_egl_window_resize, the resulting
      // xdg_toplevel.configure, and EGL re-querying the surface size.
      std::printf(
          "gl_smoke: resize requested=%dx%d, compositor configured the surface to %dx%d\n",
          options.resize_width, options.resize_height, new_width, new_height);
      if (new_width > 0 && new_height > 0) {
        surface_width = new_width;
        surface_height = new_height;
        pixels.assign(size_t(surface_width) * size_t(surface_height) * 4, 0);
        gl.viewport(0, 0, surface_width, surface_height);
      }
    }

    if (frame == capture_frame && gl.read_pixels) {
      captured_pixels.resize(pixels.size());
      gl.read_pixels(0, 0, surface_width, surface_height, 0x1908 /*GL_RGBA*/,
                     0x1401 /*GL_UNSIGNED_BYTE*/, captured_pixels.data());
      captured = true;
    }

    if (have_window) {
      // Arm the frame callback, present, then wait for the compositor to show
      // the frame.  Waiting is what makes the guest's eglSwapBuffers throttle
      // to the refresh rate, and it also proves the buffer really reached the
      // compositor instead of being dropped.
      window.RequestFrame();
      egl_swap_buffers(display, surface);
      if (window.WaitForFrame(1000000000) != 0) {
        std::printf("gl_smoke: frame %d not presented by the compositor\n", frame);
        frames_presented = false;
      }
    } else if (gl.finish) {
      // A pbuffer is single-buffered: eglSwapBuffers is a no-op there, and on a
      // surfaceless Mesa display it faults inside glvnd's dispatch, so flush
      // explicitly instead.
      gl.finish();
    }
  }
  if (gl.finish) gl.finish();
  if (gl.get_error) {
    GLenum error = gl.get_error();
    std::printf("gl_smoke: glGetError after %d frames = 0x%x\n", options.frames, error);
  }

  // ---- 5. Readback + PPM -------------------------------------------------
  const size_t pixel_count = size_t(surface_width) * size_t(surface_height) * 3;
  std::vector<uint8_t> rgb(pixel_count, 0);
  if (captured) {
    pixels = captured_pixels;          // report the frame the loop captured
  } else if (gl.read_pixels) {
    gl.read_pixels(0, 0, surface_width, surface_height, 0x1908 /*GL_RGBA*/,
                   0x1401 /*GL_UNSIGNED_BYTE*/, pixels.data());
  }
  size_t non_zero = 0;
  for (size_t pixel = 0; pixel < size_t(surface_width) * size_t(surface_height); ++pixel) {
    rgb[pixel * 3 + 0] = pixels[pixel * 4 + 0];
    rgb[pixel * 3 + 1] = pixels[pixel * 4 + 1];
    rgb[pixel * 3 + 2] = pixels[pixel * 4 + 2];
    if (rgb[pixel * 3] || rgb[pixel * 3 + 1] || rgb[pixel * 3 + 2]) ++non_zero;
  }
  // The capture frame deliberately alternates, so a correct readback is solid
  // red or solid green; anything else means the path is broken.
  const bool looks_red = rgb[0] > 200 && rgb[1] < 60 && rgb[2] < 60;
  const bool looks_green = rgb[0] < 60 && rgb[1] > 200 && rgb[2] < 60;
  const int frame_hz = have_window ? window.RefreshHz() : 0;
  const int64_t period = have_window ? window.LastFramePeriodNs() : 0;

  std::fprintf(stderr, "gl_smoke: first pixel rgb=(%u,%u,%u) => %s, %zu/%zu non-black\n",
               rgb[0], rgb[1], rgb[2],
               looks_red ? "RED" : (looks_green ? "GREEN" : "UNEXPECTED"), non_zero,
               pixel_count / 3);

  if (!WritePpm(options.out, rgb, surface_width, surface_height)) return 1;
  std::printf("gl_smoke: wrote %s (%dx%d)\n", options.out.c_str(), surface_width, surface_height);
  std::printf("gl_smoke: captured_frame=%d captured_mid_run=%d frames_presented=%d\n",
              capture_frame, captured ? 1 : 0, frames_presented ? 1 : 0);
  if (have_window) {
    std::printf("gl_smoke: window hz=%d measured_period_ns=%lld (%d frames, swap blocked on "
                "frame callbacks)\n",
                frame_hz, static_cast<long long>(period), options.frames);
    // wp_presentation: the compositor's own page-flip timestamp and the nominal
    // output period it advertised (0 when the global is absent, e.g. on a bare
    // headless compositor built without it).
    const int64_t presented = window.LastPresentedNs();
    const uint32_t refresh = window.PresentedRefreshNs();
    if (presented != 0) {
      std::printf("gl_smoke: wp_presentation last_presented_ns=%lld refresh_ns=%u\n",
                  static_cast<long long>(presented), refresh);
    } else {
      std::printf("gl_smoke: wp_presentation unavailable (frame-callback pacing only)\n");
    }
  }
  // Sixth check: the same hostcall names must be reachable through the real
  // dispatcher (RegisterPlatformHostFns -> InvokeHostFn), not just through the
  // direct H_xxx entry points above.  This is what proves the weak registration
  // hook in host/src/hostcall.cpp survived the static archive.
  int resolved = 0;
  int unresolved = 0;
  // RegisterPlatformHostFns() is what the runtime calls once at boot; it
  // reaches our group through the weak hooks in host/src/hostcall.cpp:80-84.
  phx::RegisterPlatformHostFns();
  for (const char* name : {"glClear", "glClearColor", "glReadPixels", "glGetString",
                           "eglSwapBuffers", "eglCreateWindowSurface",
                           "phx.window.create", "phx.window.swap", "phx.gl.scratch"}) {
    if (phx::FindHostFn(name) != nullptr) {
      ++resolved;
    } else {
      ++unresolved;
      std::printf("gl_smoke: hostcall '%s' not registered\n", name);
    }
  }
  std::printf("gl_smoke: hostcall dispatch %s (%d/%d sampled names registered)\n",
              unresolved == 0 ? "OK" : "INCOMPLETE", resolved, resolved + unresolved);

  const auto stats = phx::glhost::Stats();
  std::printf("gl_smoke: bridge calls=%llu misses=%llu\n",
              static_cast<unsigned long long>(stats.calls),
              static_cast<unsigned long long>(stats.misses));

  egl_make_current(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  window.Destroy();

  const bool ok = (looks_red || looks_green) && non_zero > 0 && unresolved == 0 &&
                  captured && frames_presented;
  std::printf("gl_smoke: %s\n", ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}
