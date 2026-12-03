#!/system/bin/sh
# Stealth DevOpts — KernelSU / APatch / Magisk Action button handler

MODDIR="${0%/*}"
DIR="/data/adb/stealth_devopts"
PIDFILE="$DIR/daemon.pid"
STATUS="$DIR/status"
LOG="$DIR/log.txt"

echo "========================================"
echo "  Stealth DevOpts v1.0.0 - Status"
echo "========================================"

running=0
pid=""
if [ -f "$PIDFILE" ]; then
  pid=$(cat "$PIDFILE" 2>/dev/null)
  if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
    running=1
  fi
fi

if [ "$running" = 1 ]; then
  echo "Daemon: RUNNING (PID $pid)"
  kill -HUP "$pid" 2>/dev/null
  echo "Action: Sent SIGHUP (hot-reloaded config & watches)"
else
  echo "Daemon: STOPPED -> Starting now..."
  nohup "$MODDIR/bin/stealth-devopts" >/dev/null 2>&1 &
  sleep 1
  if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE" 2>/dev/null)" 2>/dev/null; then
    echo "Daemon: STARTED (PID $(cat "$PIDFILE"))"
  else
    echo "Daemon: Launch queued"
  fi
fi

if [ -f "$STATUS" ]; then
  echo ""
  echo "--- State ---"
  cat "$STATUS"
fi

echo ""
echo "--- Current Settings ---"
for key in development_settings_enabled adb_enabled adb_wifi_enabled; do
  val=$(cmd settings get global "$key" 2>/dev/null </dev/null)
  [ -z "$val" ] && val=$(settings get global "$key" 2>/dev/null </dev/null)
  echo "global:$key = ${val:-null}"
done

if [ -f "$LOG" ]; then
  echo ""
  echo "--- Recent Logs ---"
  tail -n 10 "$LOG"
fi
