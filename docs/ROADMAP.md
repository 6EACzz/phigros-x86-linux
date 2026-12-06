# Roadmap & acceptance tests

Status legend: `[ ]` not started · `[~]` in progress · `[x]` done.

## P0 — host boots a guest ELF through the real bionic linker

```bash
cd phigros-linux
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPHX_ENGINE_DYNARMIC=ON
cmake --build build -j6
tools/run_hello.sh            # ../tests/hello_dyn, exit 0, prints argv
```

Acceptance: the guest `hello_dyn` (aarch64 PIE, interpreter `/system/bin/linker64`)
runs inside the teto sysroot, bionic initialises, `write(1,...)` works, and the
process exits with code 0. This proves: ELF/linker64 loading, auxv, identity
mapping, dynarmic execution, svc#0 dispatch, FdTable/VFS.

## P1 — Digitalis engine runs the same hello

```bash
cmake -S . -B build-ds -G Ninja -DCMAKE_BUILD_TYPE=Release -DPHX_ENGINE_DIGITALIS=ON -DPHX_ENGINE_DYNARMIC=OFF
cmake --build build-ds -j6 && PHX_ENGINE=digitalis tools/run_hello.sh
```

Acceptance: identical stdout/exit code; `phx-run --stats` shows translated blocks > 0.

## P2 — Unity boots (`phigros_main` reaches `nativeRender`)

```bash
tools/build_guest.sh                 # NDK arm64 build of guest/src → runtime/data/app/.../lib/arm64/
tools/run_phigros.sh --headless --frames 600
```

Acceptance: log shows fake JNI `FindClass("com/unity3d/player/UnityPlayer")`,
`initJni`, `init`, `nativeRecreateGfxState`, at least one `nativeRender` per
frame; no fatal `phx.abort`; `TOUCH_INJECT` counters present.
Dependencies: guest/proxy libs installed into the runtime sysroot
(`runtime/sysroot/system/lib64/arm64/`), `libmain.so`+`libil2cpp.so`+`libunity.so`
staged from `vendor/game/lib/arm64-v8a/`.

## P3 — first frame on a Wayland surface

```bash
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 sway -c tools/sway-headless.conf &
tools/run_phigros.sh --frames 600 --dump-frame /tmp/frame.ppm
```

Acceptance: `frame.ppm` is not a single colour, has plausible UI content;
`phx.window.swap` returns; Mesa llvmpipe is the GL renderer (`gl_smoke` passes).

## P4 — playable

```bash
tools/run_phigros.sh --play scripts/menu_to_game.json
```

Acceptance: menu → song select → gameplay transition occurs; scripted taps
produce judgement lines; audio frames are written (frames > 0, no underruns
recorded as errors); 60 s run without crash.

## P5 — performance

Acceptance on this host (llvmpipe, no GPU): steady-state frame time measured at
the swap, input-to-swap latency p50/p99 reported by the adapter's counters
(`TOUCH_INJECT_QUEUE maxWaitMs`, `frame hitch`), Digitalis engine selected and
frame time at least 1.3× better than Dynarmic for the same scene. Absolute
numbers are hardware-bound and reported, not gated.
