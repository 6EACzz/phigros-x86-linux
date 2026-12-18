# phigros-linux status

Updated: 2026-12-18 (baseline upgraded to Phigros 4.2.0)

> 2026-12-18: 基线已升级到 Phigros 4.2.0（base.apk、assets、Addressables catalog、
> libmain/libunity/libil2cpp/libnativeaudioe7/libtapsdkcore、global-metadata 均已更新；
> libunity 代码段与 4.0.1.2 完全相同，libil2cpp 无活动硬编码偏移依赖）。
> 下方 2026-12-04 的记录保留为历史。

## What this is
A from-scratch x86_64 Linux host that runs the *unmodified Android arm64* Phigros
libraries (libmain/libunity/libil2cpp from the 4.1.0.1 arm64 APK) on top of:
- a Linux-arm64 syscall layer (host plays the kernel),
- a plain AOSP Android 14 arm64 bionic sysroot (`runtime/sysroot`, linker64 +
  libc/libm/libdl/libc++ from the com.android.runtime APEX),
- an arm64->x86_64 engine (Digitalis berberis lite translator; Dynarmic optional),
- a platform shim: Wayland window + Mesa EGL/GLES via a generated hostcall
  bridge (1247 entry points), ALSA/null audio, evdev/scripted input,
- the HarmonyOS adapter's fake-JNI bootstrap ported as the guest program
  (`/system/bin/phigros_main`).

## Milestones
- P0 - plain bionic hello through linker64: **DONE** (`tests/hello_dyn`,
  `guest/build/gl_guest_test` boot; scudo needs `--arena-size 65536`).
- P1 - Digitalis engine executes guest code: **DONE**.
- P2 - Unity bootstrap to nativeRender: **DONE** (`il2cpp assemblies count=96`,
  `Assembly-CSharp.dll classes=944`, FMOD up, live frame loop).
- P3 - GL frame on Wayland: **DONE** (boot warning, title screen, Privacy Policy,
  Gameplay Settings, Loading screen all render; 60 fps steady at 16 ms/frame on llvmpipe).
- P4 - playable touch + audio: **PARTIAL** (fixed normalized-to-pixel touch scaling
  in `guest/compat/oh_compat.cpp`; touch navigates Title -> Privacy Policy -> Settings
  -> Loading; FMOD renders nonzero PCM at 48 kHz / 192-frame buffers; WAV sink in sandbox).
- P5 - perf tuning: **PENDING**.

## Resolved blocker (2026-12-04)
- **Root cause of the frame 500 freeze**: During scene cleanup (`0x5b394c..0x5b3a14` in
  `libunity.so`), `UnityMain` calls `il2cpp_stop_gc_world` (`0x5b3074` -> `0x6aa8c8`), then
  schedules and waits on Unity's native `Job.Worker 0..4` (`0x5b2f1c` / `0x5b2f84` ->
  futex `0x2d0020f730`) before calling `il2cpp_start_gc_world` (`0x5b3148` -> `0x6aa8d8`).
  `guest/src/platform/thread_attach.cpp` was interposing `pthread_create` globally and
  attaching every native thread into `il2cpp` / Boehm GC's `GC_threads` table, causing
  `il2cpp_stop_gc_world` to suspend `Job.Worker 0..4` in `sigsuspend` while `UnityMain`
  waited on them. Changed `thread_attach.cpp` to default to `AttachMode::kDetachOnly`
  (detach on exit if attached, never attach native threads on entry).
- **Touch coordinate scaling bug**: `guest/compat/oh_compat.cpp` (`ReaCompatPumpInput`)
  was passing normalized `[0, 1]` `PhxInputEvent` coordinates directly into `DispatchTouchFrame`
  without multiplying by window pixel geometry (`ReaCompatWindowGeometry`), causing scripted/evdev
  touches to land in the top-left corner `(0..1 px, 0..1 px)`. Fixed by scaling with `winW`/`winH`.
- **Remaining issue**: Addressables throws `NullReferenceException` / `OperationException`
  when loading certain bundles (`584281739b355980d23720afec155ffc.bundle`,
  `3eec84cad604cb298e1b5370592bc826.bundle`, `1269814b28d67150758ff79bed099496.bundle`),
  leaving `ChapterSelector` showing only its blurred background after `Loading...`.

## Layout
host/src - kernel, VFS, ELF loader, memory, threads, signals, hostcall registry, cpu loop
engine/digitalis - berberis lite translator port (guest code -> x86_64)
host/platform - Wayland window, EGL/GLES host bridge, ALSA, evdev, clock
guest/src - fake JNI + bootstrap (ported from Phigros_HarmonyOS_adapter)
guest/support - asset zip, java prefs, il2cpp data, engine state
guest/compat - HarmonyOS API shims (hilog, native_window, ohaudio, napi...)
guest/proxy - guest arm64 proxy libs (GL/EGL, libandroid, liblog, mediandk, OpenSLES, AAudio)
runtime/sysroot - guest bionic sysroot + game libs
runtime/data - /data view (assets staged from the APKs)
