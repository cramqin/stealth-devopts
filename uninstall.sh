#!/system/bin/sh
DIR="/data/adb/stealth_devopts"
PIDFILE="$DIR/daemon.pid"
STATE="$DIR/original.state"

if [ -f "$PIDFILE" ]; then
  pid=$(cat "$PIDFILE" 2>/dev/null)
  [ -n "$pid" ] && kill -TERM "$pid" 2>/dev/null
fi
pkill -x stealth-devopts 2>/dev/null

i=0
while [ "$i" -lt 5 ]; do
  [ ! -f "$STATE" ] && [ ! -f "$PIDFILE" ] && break
  sleep 1
  i=$((i + 1))
done

rm -rf "$DIR"
