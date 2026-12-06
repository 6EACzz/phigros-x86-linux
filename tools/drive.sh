#!/bin/bash
# Drive Phigros through a scripted sequence of taps and capture frames along the way.
#
#   bash .work/drive.sh <tag> <plan-file> [timeout_s]
#
# plan-file: one directive per line
#   T<seconds>              capture a frame at absolute second <seconds>
#   A<seconds> <x> <y>      tap (down+up 60ms apart) at absolute second <seconds>
#   W<seconds> <x> <y> <d>  hold a finger down for <d> ms starting at <seconds>
#   D<seconds> <x0> <y0> <x1> <y1> [steps]  press, move to (x1,y1) in steps, release
#   S<seconds> <x> <y>     swipe from (x,y) to the next A/S target (approximated as a hold)
#   # comment
#
# Coordinates are NORMALISED (0..1) fractions of the 1280x720 surface.
#
# Touch is injected through the guest's own PHX_INPUT_SOCKET backend, which is
# the only low-latency path available when /dev/input does not exist.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"; cd "$here"

tag="${1:?tag}"; plan="${2:?plan file}"; budget="${3:-90}"

mkdir -p "$here/docs" "$here/.work"
sock="$here/.work/$tag-input.sock"
log="$here/.work/$tag-run.log"
rm -f "$sock"

export XDG_RUNTIME_DIR="$here/xdg-dr-$$"; mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
# WLR_RENDERER_ALLOW_SOFTWARE=1 is REQUIRED: it is what the known-good
# tools/run_sequence.sh and .multitap.sh use, and it is the only setting under
# which the game's GL surface is actually composited (verified by capture).
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >"$here/.work/$tag-sway.log" 2>&1 &
sway_pid=$!
for _ in $(seq 1 60); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
if [ ! -S "$XDG_RUNTIME_DIR/wayland-1" ]; then echo "FATAL: sway never came up"; exit 1; fi
export WAYLAND_DISPLAY=wayland-1
# swaymsg talks to sway over its own IPC socket, NOT over the Wayland socket.
# Without SWAYSOCK it exits with "Unable to retrieve socket path", get_tree
# yields nothing, and every R* resize reports "window not found in tree".
SWAYSOCK_PATH=$(ls "$XDG_RUNTIME_DIR"/sway-ipc.*.sock 2>/dev/null | head -1)
if [ -n "$SWAYSOCK_PATH" ]; then export SWAYSOCK="$SWAYSOCK_PATH"; fi

# PHX_START_SCALE sets the output scale BEFORE the window is created, which is the
# only moment the host can adopt it (see OutputScale in window_wayland.cpp: a
# later change is logged and ignored because pairing a new scale with the buffer
# already attached is a fatal protocol error).  This is what reproduces a real
# HiDPI desktop, where the output already reports 2.0 when the game starts.
#
# PHX_START_RES enlarges the output itself.  Without it a scale of 2 halves the
# LOGICAL output to 640x360, so sway shrinks the window to fit and the buffer
# falls back to 1280x720 -- the run never exercises a real HiDPI buffer.  A real
# 2.0 screen is 2560x1440 physical = 1280x720 logical, which is what
# PHX_START_RES=2560x1440 with PHX_START_SCALE=2 reproduces.
if [ -n "${PHX_START_RES:-}" ]; then
  if swaymsg "output HEADLESS-1 resolution ${PHX_START_RES}" >/dev/null 2>&1; then
    echo "START_RES ${PHX_START_RES}"
  else
    echo "START_RES ${PHX_START_RES} FAILED"
  fi
  sleep 0.5
fi
if [ -n "${PHX_START_SCALE:-}" ]; then
  if swaymsg "output HEADLESS-1 scale ${PHX_START_SCALE}" >/dev/null 2>&1; then
    echo "START_SCALE ${PHX_START_SCALE}"
  else
    echo "START_SCALE ${PHX_START_SCALE} FAILED"
  fi
  sleep 0.5
fi

# PHX_CONFIG points at the persistent launcher settings.  The host reads it
# itself (ConfigPath), so exporting it is only needed when a run should use a
# non-default file -- which is how the log-level tests isolate themselves.
if [ -n "${PHX_CONFIG:-}" ]; then
  export PHX_CONFIG
  echo "CONFIG $PHX_CONFIG"
fi

export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
export PHX_INPUT_SOCKET="unix:$sock"

# In the dev tree the host binary is build-host/phx-run; in the shipped bundle it
# is phx-run/phx-run.  Prefer whichever exists so the same harness drives both.
if [ -x "$here/build-host/phx-run" ]; then
  PHX_RUN="$here/build-host/phx-run"
else
  PHX_RUN="$here/phx-run/phx-run"
fi

# Guest env passthrough.  host/src/main.cpp GuestEnvironment() builds a
# deliberately minimal guest environment and only appends explicit --env pairs,
# so a variable exported here never reaches getenv() inside the guest.  Anything
# the guest code reads with getenv has to be forwarded on this line.
GUEST_ENV=()
for v in PHX_TOUCH_LATENCY PHX_TOUCH_PRESS PHX_GUEST_DNS PHX_GUEST_TLS_ROOTS PHX_TRUST_BUNDLE; do
  if [ -n "${!v:-}" ]; then GUEST_ENV+=(--env "$v=${!v}"); fi
done

"$PHX_RUN" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  "${GUEST_ENV[@]}" \
  --arena-size 65536 /system/bin/phigros_main >"$log" 2>&1 &
gp=$!

start=$(date +%s.%N)
wait_until() {
  # Plan times are RELATIVE to the moment phx-run was started.  Comparing them
  # against epoch seconds (date +%s.%N) makes every wait return immediately and
  # fires the whole plan at t=0, before il2cpp_init -- which wedges the boot.
  local target="$1" now elapsed
  while :; do
    now=$(date +%s.%N)
    elapsed=$(python3 -c "print($now - $start)")
    if python3 -c "import sys; sys.exit(0 if $elapsed >= $target else 1)"; then
      return 0
    fi
    sleep 0.03
  done
}

# Parse one plan line into: op time x y extra. Fractional times are kept as
# strings so wait_until can do float arithmetic on them.
parse_line() {
  local line="$1"
  set -- $line
  OP="$1"; shift
  case "$OP" in
    T*) TIME="${OP#T}"; X=""; Y=""; EXTRA="" ;;
    A*) TIME="${OP#A}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="" ;;
    W*) TIME="${OP#W}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="${3:-100}" ;;
    S*) TIME="${OP#S}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="" ;;
    Z*) TIME="${OP#Z}"; X="${1:-1}"; Y="${2:-1}"; EXTRA="" ;;
    2*) TIME="${OP#2}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="${3:-0} ${4:-0} ${5:-1000}" ;;
    3*) TIME="${OP#3}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="${3:-0} ${4:-0} ${5:-0} ${6:-0} ${7:-0} ${8:-0} ${9:-1000}" ;;
    D*) TIME="${OP#D}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="${3:-0} ${4:-0} ${5:-8}" ;;
    # R<seconds> <width> <height>: ask the compositor to resize the window.  The
    # op letter is R and the time is glued to it, same as every other directive.
    R*) TIME="${OP#R}"; X="${1:-0}"; Y="${2:-0}"; EXTRA="" ;;
    *)  OP=""; TIME=""; X=""; Y=""; EXTRA="" ;;
  esac
}

send() {
  # Blocks until the guest's socket backend is listening, then writes one line.
  for _ in $(seq 1 200); do [ -S "$sock" ] && break; sleep 0.05; done
  if [ ! -S "$sock" ]; then echo "WARN: input socket never appeared; drop $*" >&2; return 1; fi
  # NOTE: the payload must be passed as an ARGUMENT, never piped into a
  # `python3 - <<PY` heredoc -- the heredoc replaces stdin, so the piped line
  # is discarded and the guest receives a zero-byte message.  That bug made
  # every tap a silent no-op while the log still showed "injector connected".
  timeout 5 python3 -c '
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(3.0)
s.connect(sys.argv[1])
payload = sys.argv[2].encode() + b"\n"
s.sendall(payload)
s.shutdown(socket.SHUT_WR)
s.close()
' "$sock" "$*"
}

# Wait for the socket backend to be up before the plan starts timing taps.
for _ in $(seq 1 400); do [ -S "$sock" ] && break; sleep 0.05; done

while IFS= read -r line; do
  case "$line" in
    ''|\#*) continue ;;
  esac
  parse_line "$line"
  [ -n "$OP" ] || { echo "WARN: unknown directive '$line'"; continue; }
  # An empty TIME means the op letter was not glued to the time (e.g. "2 60"
  # instead of "260").  Without this guard wait_until spins on an empty
  # target forever and the run never finishes.
  if [ -z "$TIME" ]; then
    echo "WARN: directive '$line' has no time (write '${OP}60 ...', not '${OP} 60 ...'); skipped"
    continue
  fi
  case "$OP" in
    T*)
      wait_until "$TIME"
      out="$here/docs/$tag-${TIME}.ppm"
      # shot always writes the file but exits non-zero afterwards, so never
      # gate the analysis on its return code.
      "$here/.gl-debug/shot/shot" "$out" >/dev/null 2>&1
      if [ -s "$out" ]; then python3 "$here/.work/ppm2png.py" "$out"
      else echo "CAP $TIME FAILED (no file)"; fi
      ;;
    A*)
      wait_until "$TIME"
      # PHX_TAP_HOLD_MS defaults to 150.  A tap MUST outlast at least one engine
      # frame: Unity's legacy Input/StandaloneInputModule polls the accumulated
      # touch state once per frame, so a down+up pair injected between two polls
      # leaves only the final "Ended" phase visible and the click never happens.
      # Measured: 60 ms taps did nothing on the Chart Offset -/+ buttons while a
      # 400 ms hold produced exactly one click (+465ms -> +470ms).
      send "$X $Y down 0"; sleep "$(python3 -c "print(${PHX_TAP_HOLD_MS:-150}/1000)")"; send "$X $Y up 0"
      echo "TAP  $TIME ($X,$Y) ${PHX_TAP_HOLD_MS:-150}ms"
      ;;
    W*)
      wait_until "$TIME"
      send "$X $Y down 0"; sleep "$(python3 -c "print(${EXTRA:-100}/1000)")"; send "$X $Y up 0"
      echo "HOLD $TIME ($X,$Y) ${EXTRA:-100}ms"
      ;;
    D*)
      # D<sec> x0 y0 x1 y1 [steps]  -- press, move in `steps` increments, release.
      # A real finger never jumps from down to up at the same point: Unity's
      # EventSystem needs the pointer to MOVE before a drag registers, and a
      # 60 ms down/up at a fixed point can be swallowed as a non-drag.
      wait_until "$TIME"
      set -- $EXTRA
      dx="${1:-0}"; dy="${2:-0}"; steps="${3:-8}"
      send "$X $Y down 0"; sleep 0.05
      python3 - "$X" "$Y" "$dx" "$dy" "$steps" <<'PY' | while read -r line; do send "$line"; sleep 0.02; done
import sys
x0,y0,x1,y1,steps = (float(v) for v in sys.argv[1:6])
steps = max(1, int(steps))
for i in range(1, steps+1):
    t = i/steps
    print(f"{x0+(x1-x0)*t:.4f} {y0+(y1-y0)*t:.4f} move 0")
PY
      sleep 0.05; send "$dx $dy up 0"
      echo "DRAG $TIME ($X,$Y) -> ($dx,$dy) steps=$steps"
      ;;
    S*)
      wait_until "$TIME"
      send "$X $Y down 0"; sleep 0.08; send "$X $Y move 0"; sleep 0.08; send "$X $Y up 0"
      echo "SWIPE $TIME ($X,$Y)"
      ;;
    2*)
      # Two-finger hold: pointer 0 at (X,Y), pointer 1 at (x2,y2), for dur ms.
      # Needed to play Phigros charts, which routinely require two simultaneous
      # notes (the tutorial "Introduction" chart has exactly that).
      wait_until "$TIME"
      # shellcheck disable=SC2086
      set -- $EXTRA
      x2="${1:-0}"; y2="${2:-0}"; dur="${3:-1000}"
      send "$X $Y down 0"; send "$x2 $y2 down 1"
      sleep "$(python3 -c "print(${dur}/1000)")"
      send "$x2 $y2 up 1"; send "$X $Y up 0"
      echo "HOLD2 $TIME ($X,$Y)+($x2,$y2) ${dur}ms"
      ;;
    3*)
      # Two-finger DRAG: both fingers move together from (X,Y)/(x2,y2) to
      # (x3,y3)/(x4,y4) over dur ms.  A Phigros drag note only counts if the
      # finger actually MOVES while it crosses the judgement line, so a static
      # two-finger hold (the `2` directive) never judges it.
      wait_until "$TIME"
      # shellcheck disable=SC2086
      set -- $EXTRA
      x2="${1:-0}"; y2="${2:-0}"; x3="${3:-0}"; y3="${4:-0}"; x4="${5:-0}"; y4="${6:-0}"; dur="${7:-1000}"
      send "$X $Y down 0"; send "$x2 $y2 down 1"
      python3 - "$dur" "$X" "$Y" "$x2" "$y2" "$x3" "$y3" "$x4" "$y4" "$sock" <<'PY' &
import socket, sys, time
dur=float(sys.argv[1])/1000.0
x1,y1,x2,y2,x3,y3,x4,y4=[float(v) for v in sys.argv[2:10]]
sock=sys.argv[10]
s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); s.settimeout(5.0); s.connect(sock)
n=max(2,int(dur/0.016))
for i in range(1,n+1):
    f=i/n
    s.sendall(("%.4f %.4f move 0\n"%(x1+(x3-x1)*f, y1+(y3-y1)*f)).encode())
    s.sendall(("%.4f %.4f move 1\n"%(x2+(x4-x2)*f, y2+(y4-y2)*f)).encode())
    time.sleep(dur/n)
s.sendall(("%.4f %.4f up 1\n"%(x4,y4)).encode())
s.sendall(("%.4f %.4f up 0\n"%(x3,y3)).encode())
s.shutdown(socket.SHUT_WR); s.close()
PY
      drag_pid=$!
      wait $drag_pid
      echo "DRAG2 $TIME ($X,$Y)+($x2,$y2) -> ($x3,$y3)+($x4,$y4) ${dur}ms"
      ;;
    R*)
      # Ask sway to resize the window, which makes the compositor send a new
      # xdg_toplevel configure.  This exercises the real resize path (configure ->
      # band clamp -> wl_egl_window_resize -> guest poll -> surface republish ->
      # Unity re-creates its render target), not a synthetic host resize.
      wait_until "$TIME"
      # Rounding to a whole pixel matters: sway rejects a fractional size and the
      # command then silently does nothing.
      rw=$(python3 -c "print(int(float('$X')))")
      rh=$(python3 -c "print(int(float('$Y')))")
      swaymsg -t get_tree >/dev/null 2>&1
      # Find the window, then ask sway to resize it.  A floating "resize set"
      # is ignored for this client (the rect snaps straight back), so the
      # reliable way to trigger a real xdg_toplevel configure is to change the
      # OUTPUT resolution and let sway re-tile -- which is exactly what a user
      # dragging the window edge produces on the client side.
      con=$(swaymsg -t get_tree 2>/dev/null | python3 -c '
import json,sys
def walk(n):
    if "Phigros" in (n.get("name") or "") and n.get("type") in ("con","floating_con"):
        return n["id"]
    for c in n.get("nodes",[])+n.get("floating_nodes",[]):
        r=walk(c)
        if r: return r
print(walk(json.load(sys.stdin)) or "")
' 2>/dev/null)
      if [ -n "$con" ]; then
        swaymsg "output HEADLESS-1 resolution ${rw}x${rh}" >/dev/null 2>&1
        echo "RESIZE $TIME ${rw}x${rh} (con_id=$con)"
      else
        echo "RESIZE $TIME ${rw}x${rh} FAILED (Phigros window not found in tree)"
      fi
      ;;
    Z*)
      # Set the OUTPUT scale.  This is the HiDPI path: sway sends wl_output.scale,
      # the host must allocate a buffer of logical*scale and declare that scale
      # with wl_surface.set_buffer_scale, and the guest must size its render
      # target to match.  Only sway's own `output ... scale` produces a real
      # wl_output.scale event, which is why this cannot be faked with an env var.
      #
      # sway only accepts 1, 2 or 3 for a non-fractional output scale, which
      # covers every realistic HiDPI case.
      wait_until "$TIME"
      zs=$(python3 -c "print(int(float('$X')))")
      if swaymsg "output HEADLESS-1 scale ${zs}" >/dev/null 2>&1; then
        echo "SCALE $TIME ${zs}"
      else
        echo "SCALE $TIME ${zs} FAILED"
      fi
      ;;
  esac
done < "$plan"

wait_until "$budget"
kill $gp 2>/dev/null; wait $gp 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR" "$sock"

echo "=== errors in $log ==="
grep -c "^E/" "$log" || true
grep -n "^E/" "$log" | head -40
echo "=== max frame ==="
grep -o "RENDER_RETURN frame=[0-9]*" "$log" | tail -1
echo "=== audio ==="
grep -n "FMOD_PCM\|FMOD_RENDERER" "$log" | tail -4
