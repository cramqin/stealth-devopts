#!/system/bin/sh
MODDIR="${0%/*}"
nohup "$MODDIR/bin/stealth-devopts" >/dev/null 2>&1 &
