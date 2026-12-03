# Changelog

## v1.0.0
- **Zero-Polling Native ARM64 C Daemon (`bin/stealth-devopts`, ~24 KB, <2 MB RAM)**:
  - Sleeps in `epoll_wait(..., -1)` with **0% idle CPU and zero wakeups** when no protected app is open.
  - **Linux `NETLINK_CONNECTOR` (`CN_IDX_PROC` / `PROC_EVENT_COMM`)**: Sub-millisecond cold-launch detection before `Application.onCreate()`.
  - **Linux `inotify`**: Watches `/data/user/0/<pkg>/{,shared_prefs,cache,files}` for warm-resume detection even when `/system/bin/logcat` is stubbed or disabled.
  - **Optional `logcat -b events`**: Automatically used when available and cleanly closed when stubbed.
  - **Instant Hot-Reload**: Watches `/data/adb/stealth_devopts/` via `inotify` for live `packages.txt`, `config.sh`, and `cmd` updates.
  - **Parallel Settings Writes**: Atomically saves original state before setting configured keys to `0` concurrently, with crash/reboot recovery.
- **KernelSU WebUI (`webroot/`)**: Offline dark/light UI for app selection, live engine/settings status, config presets, and log viewer.
- **Action Button (`action.sh`)**: One-tap status, live reload, and daemon start from KernelSU / APatch / Magisk.
- **Full Installer (`customize.sh` + `META-INF`)**: Non-destructive upgrades across KernelSU, KernelSU Next, APatch, and Magisk.
