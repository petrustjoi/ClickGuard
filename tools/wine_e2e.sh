#!/usr/bin/env bash
# End-to-end test under Wine: click handling (with the filter active),
# install, relaunch from installed copy, uninstall via --uninstall.
set -u
cd "$(dirname "$0")/.."
export WINEDEBUG=-all WINEPREFIX=$HOME/.wine-cg
INST="$WINEPREFIX/drive_c/users/$USER/AppData/Local/Programs/ClickGuard"
q() { wine reg query "$1" ${2:+/v $2} 2>/dev/null | tr -d '\r' | grep -E "${3:-.}" ; }
click() { xdotool mousemove "$1" "$2"; sleep 0.4; xdotool mousedown 1; sleep 0.08; xdotool mouseup 1; sleep 1.2; }

xvfb-run -a -s "-screen 0 1100x1000x24" bash -c "
$(declare -f q click); INST='$INST'
wine reg delete 'HKCU\\Software\\ClickGuard' /f >/dev/null 2>&1
wine dist/ClickGuard.exe & sleep 10
echo '== click Right pill (filter active, drag-safe on)'
click 649 511
q 'HKCU\\Software\\ClickGuard' Buttons Buttons
import -window root /tmp/e2e_portable.png
echo '== click Install'
click 708 769; sleep 6
echo '-- files:'; ls \"\$INST\"
echo '-- startup (task or run key):'
find \"\$WINEPREFIX/drive_c/windows/system32\" -maxdepth 2 -iname 'ClickGuard*' 2>/dev/null | grep . || true
q 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run' ClickGuard ClickGuard || true
echo '-- uninstall entry:'; q 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ClickGuard' '' 'DisplayName|DisplayVersion|UninstallString'
echo '-- processes:'; ps -eo args | grep -i 'clickguard.exe' | grep -v grep
import -window root /tmp/e2e_installed.png
echo '== run --uninstall (as Apps & features would)'
wine \"\$INST/ClickGuard.exe\" --uninstall & sleep 6
xdotool mousemove 516 540; sleep 0.2; xdotool click 1; sleep 3; xdotool key Return; sleep 6
echo '-- files after:'; ls \"\$INST\" 2>&1
echo '-- tasks after:'; find \"\$WINEPREFIX/drive_c/windows/system32\" -maxdepth 2 -iname 'ClickGuard*' 2>/dev/null | grep . || echo none
echo '-- run key after:'; q 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run' ClickGuard ClickGuard || echo none
echo '-- uninstall entry after:'; q 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ClickGuard' '' DisplayName || echo none
echo '-- processes after:'; ps -eo args | grep -i 'clickguard.exe' | grep -v grep || echo none
wineserver -k
"
