# ClickGuard

Fixes a worn-out mouse that double-clicks by itself (switch "chatter"), while keeping drag & drop working.

## Download
Grab `ClickGuard.exe` (or `ClickGuard-win64.zip`) for **Windows 10/11 64-bit** from the **Releases** tab on GitHub.

## How it works
- **Chatter threshold** (default **80 ms**): if a button press comes in less than this long after a release, it's treated as a bounce and ignored.
- **Drag-safe mode** (on by default): each physical release is held back for the threshold time.
  If the switch bounces mid-drag (a release, then a press within 80 ms), both get dropped, so Windows sees the button
  as held down the whole time and the drag keeps going. If no bounce follows, the release goes through after the threshold.
  The cost is that every release lands about 80 ms late, which most people don't notice.
- With drag-safe **off**, only the bounce press and its release are blocked. Releases aren't delayed, but a bounce
  during a drag can still drop the item.
- **Alt + Click bypass**: when `Alt` is held (for example, in-game pings in Dota 2), button releases pass through immediately with zero added delay while post-click bounces are still blocked.
- Each button can be turned on or off separately (Left / Right / Middle). Movement and the scroll wheel are never touched.
- **Self-healing hook**: ClickGuard disables Windows background power throttling, monitors cursor activity, and automatically re-registers its mouse hook after sleep, Modern Standby, monitor wake, lock screen, or long idle periods.

## Usage
- Run `ClickGuard.exe` to open the settings window. Closing the window hides it to the tray; it keeps running there.
- **Tray icon:** click it to open settings. Right-click it for enable/pause, threshold presets, drag-safe, start with Windows, install/reinstall/uninstall, and exit.
- In the window, the scroll wheel or arrow keys over the threshold card change the value by 1 ms (hold Shift for 10 ms). Esc hides the window.

## Install / Reinstall / Uninstall (per-user, no admin needed)
- **Install** copies the exe to `%LOCALAPPDATA%\Programs\ClickGuard`, adds a Start menu shortcut, adds an entry under
  *Settings → Apps → Installed apps*, turns on *Start with Windows*, and restarts from the installed copy.
- **Instant startup:** *Start with Windows* registers a per-user Task Scheduler logon task (`0s` delay, normal interactive
  priority, no admin needed) to bypass Windows Explorer's `Run`-key startup delay. Legacy `HKCU\...\Run` entries are
  migrated automatically (and `Run` is used as a fallback if Task Scheduler is unavailable).
- **Reinstall** copies the running exe over the installed one (this is how you update) and rebuilds the shortcut, startup and uninstall entries.
- **Uninstall** removes the startup entry, the shortcut, the Apps entry, your settings and the files. You can also run it from *Installed apps*.

Settings are stored in `HKCU\Software\ClickGuard`.

## Notes
- Windows doesn't let a normal app filter clicks over windows that are **running as administrator**
  (UIPI). Clicks inside those windows go through unfiltered.
- The exe is unsigned, so the first time you run it SmartScreen may say "Windows protected your PC".
  Click *More info → Run anyway*.

## Build (from Linux)
```
sudo apt-get install mingw-w64 && pip install pillow
./build.sh        # -> dist/ClickGuard.exe (static, ~400 KB, Windows 10/11 x64)
```

## Publishing a Release (GitHub Actions)
This repository includes `.github/workflows/release.yml`, which automatically cross-compiles `ClickGuard.exe` and attaches `ClickGuard.exe`, `ClickGuard-win64.zip`, and `SHA256SUMS.txt` to a GitHub Release:
- Push a `v*` tag (e.g. `git tag v1.0.0 && git push origin v1.0.0`), **or**
- Go to **Actions → Build and Release ClickGuard → Run workflow** on GitHub and enter the tag name.
