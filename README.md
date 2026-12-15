# phigros-x86-linux

Phigros x86_64 Linux/Wayland 兼容层：ARM64 动态翻译 + Android 平台层模拟（host/ 平台与宿主、guest/ ARM64 客户机侧、engine/ 翻译引擎），约 14 万行手写 C/C++，含 Tab 启动器面板、延迟窗口缩放、TapTap 登录卡片与构建脚本。

---

Runs the **original ARM64 Android build of Phigros** on x86_64 Linux/Wayland by
translating ARM64 → x86_64 at runtime and emulating the Android platform layer
underneath it (JNI, EGL/GLES, Wayland, ALSA, input, DNS, TLS). It is **not** an
Android emulator and **not** a recompile: the game's own unmodified
`libunity.so` / `libil2cpp.so` run on a translated CPU.

**Want to play instead of build?** Use the **`run`** branch — it is a ready-made
bundle with a launcher script.

## Layout

| Path | What |
|---|---|
| `host/src/` | translator core: ELF loader, 367 syscalls, futex, signals, VFS, hostcalls |
| `host/platform/` | Wayland window, 1,090-entry GLES dispatch table, ALSA, input, the Tab panel |
| `guest/src/` | the ARM64 guest program: fake-JNI layer, Unity bootstrap, platform stubs |
| `guest/support/` `guest/compat/` | Android framework shims the guest links against |
| `guest/proxy/` | guest-side `.so` stand-ins (libandroid, liblog, libOpenSLES, libaaudio, …) |
| `engine/` | wrappers for the two binary translators (Dynarmic, Berberis/Digitalis) |
| `tools/` | runtime staging, catalog repair, the TapTap helper, the scripted-input harness |
| `docs/` | `DESIGN.md`, `HOSTCALL_ABI.md`, `ROADMAP.md`, `STATUS.md` |

## Build

Two halves, built separately.

```sh
# 1. host: the x86_64 translator + platform layer
cmake -S . -B build-host
cmake --build build-host -j"$(nproc)" --target phx-run

# 2. guest: the ARM64 Android program
bash guest/build_support.sh          # libguest_support.a
bash guest/build_guest.sh            # guest/build/phigros_main
cp guest/build/phigros_main runtime/sysroot/system/bin/phigros_main
```

`guest/build_guest.sh` needs an Android NDK (default `../dl/android-ndk-r27c`, or
`$ANDROID_NDK_HOME`); bionic API 35, because `backtrace(3)` needs ≥ 33.

### External dependencies the tree does not vendor

| Dependency | Where | How to get it |
|---|---|---|
| Dynarmic | `engine/dynarmic/CMakeLists.txt` expects `../../../dynarmic` with a prebuilt `build-linux/src/dynarmic/libdynarmic.a` | build Dynarmic out of tree (needs Boost), or pass `-DPHX_DYNARMIC_BUILD_DIR=…` |
| Berberis (Digitalis) | `engine/digitalis/CMakeLists.txt` expects `../../../berberis` | clone the Berberis tree, or pass `-DBERBERIS_DIR=…` |
| Android NDK | `../dl/android-ndk-r27c` | NDK r27c |
| Android userland (`runtime/sysroot/`) | staged, not committed | `tools/make_sysroot34.sh` builds it from the Android 34 emulator system image; `tools/stage_runtime.sh` stages the rest |

Both engines are **optional** — `PHX_ENGINE_DYNARMIC=OFF` / `PHX_ENGINE_DIGITALIS=OFF`
configure without them, and the host falls back to whichever one is present.

## Runtime inputs you must supply yourself

The tree deliberately contains **no game data**. To run it you need your own
copy of the Phigros Android APK (4.0.1.2 was used here) plus its Addressables
bundles, staged the way `tools/stage_runtime.sh` expects. The game, the Unity
engine and the assets are not covered by this repository's licence.

## Notes

- `host/platform/third_party/` vendors the Khronos Vulkan headers, the Wayland
  protocol headers, `stb_truetype` (public domain) and `third_party/zlib`'s
  two public headers. `host/platform/overlay_assets/` holds the OFL Noto Sans
  CJK font via Git LFS, plus `Saira-Regular.ttf` (an OFL display face for the
  accuracy HUD readout).
- `tools/drive.sh` is the scripted-input harness used to verify the game
  headlessly; it is a development tool, not part of the runtime.
- When the game starts a TapTap login, `tools/tapsdk_helper.py` pushes the
  device-code state over the `S` status line and the host draws the **login
  card** over the game window: verification URL, code, countdown, a clipboard
  copy button and a browser-open button, plus a close box. Dismissing it keeps
  the login polling; the terminal banner still prints the code.