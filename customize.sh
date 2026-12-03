#!/system/bin/sh
# Stealth DevOpts — KernelSU / APatch / Magisk installer script

DATA_DIR="/data/adb/stealth_devopts"
PKGS_FILE="$DATA_DIR/packages.txt"
CONF_FILE="$DATA_DIR/config.sh"

ARCH=$(getprop ro.product.cpu.abi 2>/dev/null)
SDK=$(getprop ro.build.version.sdk 2>/dev/null)
[ -z "$SDK" ] && SDK=0

ui_print "****************************************"
ui_print "  Stealth DevOpts v1.0.0 (Zero-Polling)"
ui_print "****************************************"

case "$ARCH" in
  arm64*|aarch64*) ;;
  *)
    ui_print "! Unsupported architecture: ${ARCH:-unknown}"
    ui_print "! Stealth DevOpts requires ARM64 (arm64-v8a)."
    abort "Unsupported ABI"
    ;;
esac

if [ "$KSU" = "true" ]; then
  ui_print "- Root manager: KernelSU (v${KSU_VER:-unknown})"
elif [ "$APATCH" = "true" ]; then
  ui_print "- Root manager: APatch (v${APATCH_VER:-unknown})"
elif [ -n "$MAGISK_VER" ]; then
  ui_print "- Root manager: Magisk ($MAGISK_VER)"
else
  ui_print "- Root manager: Unknown"
fi

ui_print "- ABI: $ARCH | Android API: $SDK"

mkdir -p "$DATA_DIR"

if [ ! -f "$PKGS_FILE" ]; then
  cat <<'EOF' > "$PKGS_FILE"
# One package name per line (lines starting with # are ignored)
# Manage this list easily from the KernelSU WebUI.
EOF
  ui_print "- Created $PKGS_FILE"
else
  ui_print "- Preserved existing $PKGS_FILE"
fi

if [ ! -f "$CONF_FILE" ]; then
  cat <<'EOF' > "$CONF_FILE"
# Stealth DevOpts configuration
# Changes apply instantaneously via inotify (no reboot needed).

# Seconds between foreground checks ONLY while a protected app is open
# (Idle CPU is 0% — daemon sleeps in epoll_wait with no polling)
POLL=2

# Seconds before restoring settings after leaving a listed app
RESTORE_DELAY=3

# Minimum spoof duration (seconds) after an instant launch trigger
LAUNCH_GRACE=10

# 1 = keep spoofed while any listed app process stays alive in background
HOLD_WHILE_RUNNING=0

# 1 = keep ADB & Wireless ADB enabled (only hide development_settings_enabled)
KEEP_ADB_ON=0

# 1 = verify every setting write with an extra read (stricter, slightly slower)
VERIFY_WRITES=0

# Space-separated namespace:key list to force to 0.
# Leave empty for default:
#   global:development_settings_enabled global:adb_enabled global:adb_wifi_enabled
KEYS=""
EOF
  ui_print "- Created default $CONF_FILE"
else
  ui_print "- Preserved existing $CONF_FILE"
fi

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/stealth-devopts" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755

ui_print "- Engine: Linux netlink (PROC_EVENT_COMM) + inotify + optional logcat"
ui_print "- Open KernelSU WebUI or edit $PKGS_FILE to add apps."
ui_print "- Reboot to start Stealth DevOpts."
