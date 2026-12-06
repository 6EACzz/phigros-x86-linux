#!/bin/bash
# Sample a running phx-run's largest memory mappings while it boots.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
pid="$1"; out="${2:-.smaps.txt}"
for i in $(seq 1 40); do
  sleep 1
  kill -0 "$pid" 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$pid/status 2>/dev/null)
  echo "=== t=${i}s rss=${rss}MB" >> "$out"
  awk '/^[0-9a-f]+-[0-9a-f]+ /{addr=$1; name=$0} /^Rss:/{if ($2>20000) printf "  %s rss=%dMB %s\n", addr, $2/1024, name}' /proc/$pid/smaps 2>/dev/null | sort -t= -k2 -rn | head -6 >> "$out"
done
echo "[probe] done" >> "$out"
