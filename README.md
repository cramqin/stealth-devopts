# Stealth DevOpts

**Zero-polling, native ARM64** root module for **KernelSU**, **KernelSU Next**, **APatch**, and **Magisk** that hides Developer options and ADB settings while selected apps launch or run, then restores your real settings.

No hooks, no Zygisk/Xposed injection, nothing touches the target app's process, and **0% idle CPU**.

## Why Stealth DevOpts?

- **0% Idle CPU & Zero Battery Drain**: Sleeps in `epoll_wait(..., -1)` with no timers or polling loops when no protected app is open — your device enters deep doze undisturbed.
- **Instant Kernel Event Triggers** (works even when `/system/bin/logcat` is stubbed or disabled):
  - **Linux `NETLINK_CONNECTOR` (`CN_IDX_PROC` / `PROC_EVENT_COMM`)**: Wakes in **< 1 ms** when Zygote spawns and names a protected app, beating `Application.onCreate()`.
  - **Linux `inotify`**: Watches `/data/user/0/<pkg>/{,shared_prefs,cache,files}` for warm-resume detection without polling.
  - **Optional `logcat -b events`**: Automatically attached when available and cleanly closed if stubbed.
- **Tiny Native Footprint**: ~24 KB ARM64 C binary (`bin/stealth-devopts`), < 2 MB RSS, links only against Android's built-in `libc.so` / `libdl.so`.
- **KernelSU WebUI (`webroot/`)**: Offline dark/light UI to toggle protected apps, view live kernel engine & system setting states, edit config presets, and read/clear logs.
- **One-Tap Action Button (`action.sh`)**: Check status, hot-reload config/watches, or start the daemon from KernelSU / APatch / Magisk.
- **Crash & Reboot Safe**: Original settings are saved atomically before spoofing and automatically restored on exit, crash, or reboot.

## Install

1. Download `stealth-devopts.zip` from [Releases](https://github.com/cramqin/stealth-devopts/releases/latest) and flash it in KernelSU, APatch, or Magisk, then reboot.
2. Open the module's **WebUI** in KernelSU / APatch to select apps — or add package names (one per line) to `/data/adb/stealth_devopts/packages.txt`. Changes apply instantaneously via `inotify`.

## How It Works

1. While idle, `stealth-devopts` blocks in `epoll_wait()` watching `netlink` process events, per-app `inotify` watches, and `/data/adb/stealth_devopts/`.
2. The instant a protected app launches or resumes:
   - Current values of configured `KEYS` are saved atomically to `/data/adb/stealth_devopts/original.state`.
   - All configured `KEYS` (`global:development_settings_enabled`, `global:adb_enabled`, `global:adb_wifi_enabled`) are set to `0` in parallel.
3. Only while spoofed, the daemon checks foreground focus (`dumpsys window displays`, ~10 ms) every `POLL` seconds (`2s`). After you leave the app and `RESTORE_DELAY` + `LAUNCH_GRACE` elapse, original values are restored and the daemon returns to infinite `epoll_wait` sleep.

## Configuration

Optional `/data/adb/stealth_devopts/config.sh` (editable in WebUI; applied immediately via `inotify`):

| Variable | Default | Purpose |
|---|---|---|
| `POLL` | `2` | Seconds between foreground checks **only while spoofed** |
| `RESTORE_DELAY` | `3` | Seconds before restoring after leaving the app |
| `LAUNCH_GRACE` | `10` | Minimum spoof time after a launch trigger |
| `HOLD_WHILE_RUNNING` | `0` | `1` = stay spoofed while the app process stays alive |
| `KEEP_ADB_ON` | `0` | `1` = keep USB & Wireless ADB enabled (only hide dev options) |
| `VERIFY_WRITES` | `0` | `1` = re-read every setting after writing (stricter, slower) |
| `KEYS` | all 3 keys | Space-separated `namespace:key` list to force to `0` |

Logs: `/data/adb/stealth_devopts/log.txt` (auto-rotated at 200 KB).

## Building from Source

Requires `clang` (ARM64 Android/Termux/NDK) and `zip` or `python3`:

```sh
sh build.sh
```

Compiles `src/stealth-devopts.c` -> `bin/stealth-devopts`, syntax-checks all shell scripts, and outputs `dist/stealth-devopts.zip`.

## Credits

Inspired by the no-hook settings-toggle concept from [jksalcedo/hide-developer-options](https://github.com/jksalcedo/hide-developer-options).
