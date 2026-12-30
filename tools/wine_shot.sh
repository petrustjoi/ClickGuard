#!/usr/bin/env bash
# Smoke test: run the exe under Wine in a virtual display and screenshot it.
set -u
cd "$(dirname "$0")/.."
export WINEDEBUG=-all WINEPREFIX=$HOME/.wine-cg
OUT=${1:-/tmp/cg_shot.png}
xvfb-run -a -s "-screen 0 1100x1000x24" bash -c "
  wineboot -i >/dev/null 2>&1
  wine dist/ClickGuard.exe >/tmp/cg_wine.log 2>&1 &
  sleep 12
  import -window root $OUT
  wineserver -k
" 
echo "screenshot: $OUT"
