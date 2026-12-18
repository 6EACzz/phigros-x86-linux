# Phigros on x86_64 Linux/Wayland — Digitalis/teto + platform shim

Status: work in progress. This document is the shared contract for the
subagent team working in this directory.

## Goal

Run the Android/ARM64 build of Phigros (Unity + IL2CPP) natively on an
x86_64 Linux/Wayland desktop, without an Android container or emulator:

* guest arm64 code (Unity, IL2CPP, the game's native libs) executes through a
  binary translator (Dynarmic first for bring-up, Digitalis/Berberis lite JIT
  as the target engine);
* the guest still runs on *real* Android bionic/linker64 (taken from the teto
  prebuilt bundle), so the C++ runtime, pthread, TLS and unwinder semantics are
  Android's;
* this process plays the Linux kernel (syscalls, mmap, futex, clone, signals)
  and the Android platform services (JNI fake, EGL/GLES, audio, input);
* graphics go to the host GPU/Wayland compositor through a GLES proxy, audio to
  ALSA/PipeWire, input from evdev with CLOCK_MONOTONIC timestamps.

Latency goals: touch → render p99 under one 144 Hz frame if possible; audio
buffer at/below 256 frames.

## Reference material (already on disk)

* `../axrb/` — MIT-licensed AXRB project.  `axrb/direct/` is a *Windows* port
  of the same architecture and the primary reference for the host layer:
  `src/kernel.cpp` (syscall emulation), `src/memory.cpp` (guest address space),
  `src/exec.cpp` (ELF + linker bootstrap), `src/threads.cpp`, `src/signals.cpp`,
  `src/sysroot.cpp`, `src/files.cpp`, `src/vfs.cpp`, `src/cpu.cpp`,
  `src/cpu_engine.h`, `src/linux.h` (arm64 ABI constants).
  `axrb/direct/guest/` contains NDK-built arm64 guest helpers and
  `axrb_guest.h`'s `AXRB_HOST_FUNCTION` svc#3 stub macro.
  `axrb/direct/digitalis/` is a Windows build of Digitalis's lite translator
  (`build.py`, `engine.cpp`, `builtins.cpp`, `entry.asm`, `compat/`).
* `../vendor/teto-917021cf3ecd-android17-15885347-x86_64/` — guest sysroot:
  `system/bin/arm64/linker64`, `system/lib64/arm64/*` (full bionic closure),
  `system/etc/ld.config.arm64.txt`.  Also `system/lib64/libberberis_arm64.so`
  (Android NativeBridge build, reference only).
* `../berberis/` — Digitalis `platform_frameworks_libs_binary_translation`
  source (arm64 backend); `../teto/` — Droidloom's fork (same code plus
  Android integration).
* `../ha-adapter/` — the HarmonyOS Phigros adapter (jni_emu.cpp etc.), the
  source of the fake-JNI platform layer that we port to the guest.
* APK: `upgrade-20261218/xapk-4.2.0/` (Phigros 4.2.0 split APKs, base `com.PigeonGames.Phigros.apk`).

## Layout

```
phigros-linux/
  include/phx/        runtime.h engine.h hostcall.h linux_abi_raw.h
  host/src/           Linux host layer (kernel emulation, loader, platform)
  engine/dynarmic/    Dynarmic engine wrapper
  engine/digitalis/   Digitalis/Berberis lite translator port (Linux)
  guest/              arm64 guest program: fake JNI + Unity bootstrap (NDK)
  tools/              build/run scripts
  docs/
```

## Invariants

1. **Identity mapping.**  Every guest address is a valid host address in this
   process.  The guest arena is reserved up front by `AddressSpace::Init`;
   `mmap` hands out addresses inside it.  Host code may read/write guest
   buffers directly.
2. **One guest thread = one host pthread = one Engine.**
3. **Syscalls**: `svc #0`, syscall number in x8 (arm64 Linux ABI), args x0-x5,
   result x0 (negative errno on error).
4. **Host calls**: `svc #3`, x17 = pointer to NUL-terminated name, args in
   x0-x7/v0-v7, result in x0/v0.
5. Guest binaries are Android arm64 ELF (bionic), never glibc.
6. The host process itself is glibc x86_64.

## Milestones

* **P0 boot**: `phx-run /system/bin/hello` prints Hello through bionic linker
  under Dynarmic (memory + exec + basic syscalls + threads).
* **P1 engine**: same hello runs on the Digitalis lite translator.
* **P2 unity**: guest `phigros_main` loads APK, fake JNI, dlopens
  libmain/libil2cpp/libunity and reaches `nativeRender`.
* **P3 frame**: GLES proxy + Wayland window, first frames + screenshot.
* **P4 playable**: touch injection, audio, menu/gameplay reached.
* **P5 perf**: frame time and input latency measurements on the Digitalis
  engine; tuning.

## Build

```
cmake -S phigros-linux -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j6
```

Guest arm64 binaries are built with the NDK at `../dl/ndk` (r27c) through the
`guest` CMake target or `tools/build_guest.sh`.
