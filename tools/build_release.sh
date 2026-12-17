#!/usr/bin/env bash
# Single build and release entry for the HTTP-only firmware baseline.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FW="$ROOT/firmware/esp32-terminal"
VERSION_FILE="$FW/version.txt"
DIST="$FW/dist"
BUILD="$FW/build"

[ -f "$VERSION_FILE" ] || {
    echo "missing version file: $VERSION_FILE" >&2
    exit 1
}

VERSION="$(cat "$VERSION_FILE")"
if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "version.txt must contain MAJOR.MINOR.PATCH, got: $VERSION" >&2
    exit 1
fi

BUILD_UTC="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
BUILD_STAMP="$(date -u -d "$BUILD_UTC" +%Y%m%d)"
COMMIT="$(git -C "$ROOT" rev-parse --short=7 HEAD)"
FULL_VERSION="$VERSION+$BUILD_STAMP-$COMMIT"

IDF_EXPORT="${IDF_PATH:-/home/songshu/esp-idf}/export.sh"
if [ ! -f "$IDF_EXPORT" ]; then
    echo "ESP-IDF export script not found: $IDF_EXPORT" >&2
    echo "Set IDF_PATH or install ESP-IDF first." >&2
    exit 1
fi

echo "== Smart Terminal release build =="
echo "base_version=$VERSION"
echo "full_version=$FULL_VERSION"
echo "built_at=$BUILD_UTC"
echo "git_commit=$COMMIT"

# The release build intentionally starts from defaults only. It never reads
# local secret overlays.
rm -f "$FW/sdkconfig" "$FW/sdkconfig.old"
[ "$BUILD" = "$FW/build" ] || {
    echo "refusing to remove unexpected build directory: $BUILD" >&2
    exit 1
}
rm -rf -- "$BUILD"

# shellcheck disable=SC1090
source "$IDF_EXPORT" >/dev/null

export TERMINAL_BUILD_UTC="$BUILD_UTC"
export TERMINAL_GIT_COMMIT="$COMMIT"

(
    cd "$FW"
    idf.py build
)

APP_BIN="$BUILD/esp32_terminal.bin"
[ -f "$APP_BIN" ] || {
    echo "build output not found: $APP_BIN" >&2
    exit 1
}

python3 - "$BUILD/project_description.json" "$VERSION" <<'PY'
import json
import sys

path, expected = sys.argv[1], sys.argv[2]
with open(path, "r", encoding="utf-8") as handle:
    project = json.load(handle)
actual = project.get("project_version")
if actual != expected:
    raise SystemExit(
        f"project version mismatch: project={actual!r}, version.txt={expected!r}"
    )
PY

python3 - "$BUILD/compile_commands.json" "$VERSION" "$FULL_VERSION" \
    "$BUILD_UTC" "$COMMIT" <<'PY'
import json
import sys

path, base, full, built_at, commit = sys.argv[1:]
with open(path, "r", encoding="utf-8") as handle:
    commands = json.load(handle)

text = "\n".join(
    "\n".join(
        filter(None, [item.get("command", ""), *item.get("arguments", [])])
    )
    for item in commands
)
text = text.replace('\\"', '"')
required = [
    f'TERMINAL_BASE_VERSION="{base}"',
    f'TERMINAL_FULL_VERSION="{full}"',
    f'TERMINAL_BUILD_UTC="{built_at}"',
    f'TERMINAL_GIT_COMMIT="{commit}"',
]
missing = [value for value in required if value not in text]
if missing:
    raise SystemExit("compile definitions missing: " + ", ".join(missing))
PY

SIZE="$(stat -c %s "$APP_BIN")"
SHA256="$(sha256sum "$APP_BIN" | awk '{print $1}')"

python3 - "$DIST" "$VERSION" "$SHA256" <<'PY'
import glob
import json
import os
import sys

dist, version, sha256 = sys.argv[1:]
for path in glob.glob(os.path.join(dist, "**", "release.json"), recursive=True):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            release = json.load(handle)
    except (OSError, ValueError):
        continue
    if release.get("version") != version:
        continue
    old = str(release.get("sha256", ""))
    if old and old != sha256:
        raise SystemExit(
            f"base version {version} already has SHA256 {old}; "
            f"new build is {sha256}. Increment PATCH before releasing."
        )
PY

RELEASE_NAME="SmartTerminal-$VERSION"
RELEASE_DIR="$DIST/$RELEASE_NAME"
ZIP_PATH="$DIST/$RELEASE_NAME.zip"
RELEASE_JSON="$RELEASE_DIR/release.json"
FW_BIN="$RELEASE_DIR/fw.bin"

mkdir -p "$RELEASE_DIR"
install -m 644 "$APP_BIN" "$FW_BIN"

python3 - "$RELEASE_JSON" "$VERSION" "$SIZE" "$SHA256" \
    "$BUILD_UTC" "$COMMIT" <<'PY'
import json
import sys

path, version, size, sha256, built_at, commit = sys.argv[1:]
release = {
    "schema_version": 1,
    "product": "SmartTerminal",
    "hardware_id": "esp32-p4-16mb",
    "version": version,
    "channel": "dev",
    "file": "fw.bin",
    "size": int(size),
    "sha256": sha256,
    "protocol_version": 1,
    "built_at": built_at,
    "git_commit": commit,
    "notes": "M3A HTTP-only firmware with local OTA upload",
}
with open(path, "w", encoding="utf-8", newline="\n") as handle:
    json.dump(release, handle, ensure_ascii=False, indent=2)
    handle.write("\n")
PY

python3 - "$RELEASE_DIR" "$ZIP_PATH" "$SHA256" <<'PY'
import hashlib
import os
import sys
import zipfile

release_dir, zip_path, expected_sha = sys.argv[1:]
names = ["fw.bin", "release.json"]
with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
    for name in names:
        archive.write(os.path.join(release_dir, name), arcname=name)

with zipfile.ZipFile(zip_path, "r") as archive:
    actual_names = archive.namelist()
    if actual_names != names:
        raise SystemExit(f"unexpected ZIP entries: {actual_names}")
    digest = hashlib.sha256(archive.read("fw.bin")).hexdigest()
    if digest != expected_sha:
        raise SystemExit(
            f"ZIP fw.bin SHA256 mismatch: {digest} != {expected_sha}"
        )
PY

echo "== release ready =="
echo "fw:      $FW_BIN"
echo "metadata:$RELEASE_JSON"
echo "zip:     $ZIP_PATH"
echo "size:    $SIZE"
echo "sha256:  $SHA256"
sha256sum "$FW_BIN" "$RELEASE_JSON" "$ZIP_PATH"
