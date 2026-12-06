#!/bin/bash
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
trigger="${TRIGGER_MB:-1500}"
export XDG_RUNTIME_DIR="$here/xdg-ht-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >/dev/null 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1 PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size 65536 /system/bin/phigros_main >"$here/.hot-run.log" 2>&1 &
run_pid=$!
python3 - "$run_pid" "$trigger" "$here/.hot.txt" <<'PY'
import os, sys, time
pid = int(sys.argv[1]); trigger = int(sys.argv[2]); out = sys.argv[3]
def threads():
    d = {}
    for tid in os.listdir(f"/proc/{pid}/task"):
        try:
            st = open(f"/proc/{pid}/task/{tid}/stat").read()
            name = st[st.index("(")+1:st.rindex(")")]
            f = st[st.rindex(")")+2:].split()
            d[tid] = (name, int(f[11]), int(f[12]))  # utime, stime
        except OSError:
            pass
    return d
prev = threads()
lines = []
for _ in range(600):
    time.sleep(0.25)
    try:
        rss = int(open(f"/proc/{pid}/status").read().split("VmRSS:")[1].split()[0]) // 1024
    except Exception:
        break
    cur = threads()
    hot = []
    for tid, (name, u, s) in cur.items():
        if tid in prev:
            d = (u - prev[tid][1]) + (s - prev[tid][2])
            if d > 3:
                hot.append((d, tid, name))
    prev = cur
    hot.sort(reverse=True)
    lines.append(f"rss={rss}MB hot=" + " | ".join(f"{d}j {tid}:{n}" for d, tid, n in hot[:4]))
    if rss > trigger:
        break
    # keep the log small: only lines where memory moved
    if len(lines) > 6 and rss == int(lines[-7].split("MB")[0].split("=")[1]):
        lines.pop()
open(out, "w").write("\n".join(lines[-60:]) + "\n")
PY
kill -9 $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
