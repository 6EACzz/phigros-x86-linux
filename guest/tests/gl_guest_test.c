/* End-to-end EGL/GLES test through the guest proxies and the host bridge. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "phx_guest_abi.h"

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface;
typedef int32_t EGLint;
typedef uint32_t EGLBoolean;

int main(void) {
  int64_t win = (int64_t)phx_hc3(PHX_HC_WINDOW_CREATE, 640, 360, (uint64_t)(uintptr_t)"phx-gl-test");
  printf("win=%lld\n", (long long)win);
  if (win <= 0) return 2;
  uint64_t token = phx_hc1(PHX_HC_WINDOW_SURFACE_ID, (uint64_t)win);
  printf("token=0x%llx\n", (unsigned long long)token);

  void *egl = dlopen("libEGL.so", RTLD_NOW);
  void *gles = dlopen("libGLESv2.so", RTLD_NOW);
  printf("egl=%p gles=%p err=%s\n", egl, gles, dlerror());
  if (!egl || !gles) return 3;
  void *(*GetDisplay)(void *) = dlsym(egl, "eglGetDisplay");
  EGLBoolean (*Initialize)(EGLDisplay, EGLint *, EGLint *) = dlsym(egl, "eglInitialize");
  EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = dlsym(egl, "eglChooseConfig");
  EGLSurface (*CreateWindowSurface)(EGLDisplay, EGLConfig, void *, const EGLint *) = dlsym(egl, "eglCreateWindowSurface");
  EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = dlsym(egl, "eglCreateContext");
  EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = dlsym(egl, "eglMakeCurrent");
  EGLBoolean (*SwapBuffers)(EGLDisplay, EGLSurface) = dlsym(egl, "eglSwapBuffers");
  EGLint (*GetError)(void) = dlsym(egl, "eglGetError");
  const char *(*QueryString)(EGLDisplay, EGLint) = dlsym(egl, "eglQueryString");

  EGLDisplay dpy = GetDisplay(0);
  EGLint major = 0, minor = 0;
  printf("display=%p init=%d\n", dpy, Initialize(dpy, &major, &minor));
  printf("EGL %d.%d vendor=%s\n", major, minor, QueryString(dpy, 0x3053));
  const EGLint cfg_attr[] = {0x3033, 0x0004, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3040, 0x0004, 0x3038};
  EGLConfig cfg = 0; EGLint ncfg = 0;
  printf("choose=%d n=%d err=0x%x\n", ChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg), ncfg, GetError());
  EGLSurface surf = CreateWindowSurface(dpy, cfg, (void *)(uintptr_t)token, 0);
  printf("surface=%p err=0x%x\n", surf, GetError());
  const EGLint ctx_attr[] = {0x3098, 2, 0x3038};
  EGLContext ctx = CreateContext(dpy, cfg, 0, ctx_attr);
  printf("context=%p err=0x%x\n", ctx, GetError());
  printf("makecurrent=%d err=0x%x\n", MakeCurrent(dpy, surf, surf, ctx), GetError());

  void (*ClearColor)(float, float, float, float) = dlsym(gles, "glClearColor");
  void (*Clear)(uint32_t) = dlsym(gles, "glClear");
  void (*Finish)(void) = dlsym(gles, "glFinish");
  void (*Viewport)(int, int, int, int) = dlsym(gles, "glViewport");
  const unsigned char *(*GetString)(uint32_t) = dlsym(gles, "glGetString");
  printf("GL_RENDERER=%s\n", GetString(0x1F01));
  printf("GL_VERSION=%s\n", GetString(0x1F02));
  Viewport(0, 0, 640, 360);
  for (int i = 0; i < 10; ++i) {
    ClearColor(i / 10.0f, 0.25f, 0.75f, 1.0f);
    Clear(0x4000);
    Finish();
    printf("frame %d swap=%d err=0x%x\n", i, SwapBuffers(dpy, surf), GetError());
  }
  return 0;
}
