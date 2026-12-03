#!/usr/bin/env sh
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT_DIR="$ROOT_DIR/dist"
OUT_ZIP="$OUT_DIR/stealth-devopts.zip"

if command -v clang >/dev/null 2>&1; then
  echo "Compiling native ARM64 daemon..."
  mkdir -p "$ROOT_DIR/bin"
  clang -O2 -Wall -Wextra -Werror -march=armv8-a -s \
    "$ROOT_DIR/src/stealth-devopts.c" -o "$ROOT_DIR/bin/stealth-devopts"
  chmod 755 "$ROOT_DIR/bin/stealth-devopts"
  echo "  Built: bin/stealth-devopts ($(wc -c < "$ROOT_DIR/bin/stealth-devopts") bytes)"
elif [ ! -f "$ROOT_DIR/bin/stealth-devopts" ]; then
  echo "ERROR: clang not found and bin/stealth-devopts is missing" >&2
  exit 1
fi

MODULE_FILES="
META-INF/com/google/android/update-binary
META-INF/com/google/android/updater-script
action.sh
bin/stealth-devopts
customize.sh
module.prop
service.sh
uninstall.sh
webroot/index.html
webroot/style.css
webroot/app.js
"

echo "Checking shell script syntax..."
for f in action.sh customize.sh service.sh uninstall.sh META-INF/com/google/android/update-binary; do
  sh -n "$ROOT_DIR/$f"
  echo "  OK: $f"
done

mkdir -p "$OUT_DIR"
rm -f "$OUT_ZIP"

if command -v zip >/dev/null 2>&1; then
  (
    cd "$ROOT_DIR"
    # shellcheck disable=SC2086
    zip -9 -X "$OUT_ZIP" $MODULE_FILES
  )
elif command -v python3 >/dev/null 2>&1 || command -v python >/dev/null 2>&1; then
  PY=$(command -v python3 || command -v python)
  "$PY" - "$ROOT_DIR" "$OUT_ZIP" $MODULE_FILES <<'PYEOF'
import os, sys, zipfile

root = sys.argv[1]
out_zip = sys.argv[2]
files = sys.argv[3:]

exec_files = {
    "META-INF/com/google/android/update-binary",
    "action.sh",
    "bin/stealth-devopts",
    "customize.sh",
    "service.sh",
    "uninstall.sh",
}

with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
    for rel in files:
        full = os.path.join(root, rel)
        with open(full, "rb") as fp:
            data = fp.read()
        if rel != "bin/stealth-devopts":
            data = data.replace(b"\r\n", b"\n")
        zi = zipfile.ZipInfo(rel)
        zi.compress_type = zipfile.ZIP_DEFLATED
        mode = 0o755 if rel in exec_files else 0o644
        zi.external_attr = (0o100000 | mode) << 16
        zf.writestr(zi, data)
PYEOF
else
  echo "ERROR: neither zip nor python is installed" >&2
  exit 1
fi

echo ""
echo "Built: $OUT_ZIP"
ls -lh "$OUT_ZIP"
if command -v sha256sum >/dev/null 2>&1; then
  sha256sum "$OUT_ZIP"
fi
