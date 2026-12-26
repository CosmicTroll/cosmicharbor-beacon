#!/bin/sh
# Uninstaller for OpenCreator Live Camera Tuner.
# Removes the boot hook, plugin files, and stops the running server.
# Preserves /usr/data/opencreator/klipper/config/camera_controls.json unless --purge is passed.

set -eu

PURGE=0
for arg in "$@"; do
    case "$arg" in
        --purge) PURGE=1 ;;
        -h|--help)
            echo "Usage: sh uninstall.sh [--purge]"
            exit 0
            ;;
        *)
            echo "Unknown argument: $arg" >&2
            exit 1
            ;;
    esac
done

APP_DIR="/usr/data/opencreator/camera-tuner"
PLUGIN_ROOT="/usr/data/opencreator/plugins/camera-tuner"
CFG_FILE="/usr/data/opencreator/klipper/config/camera_controls.json"
BOOT_SCRIPT="/usr/data/opencreator/startup/scripts/30-camera.sh"
PID_FILE="/tmp/camera-tuner.pid"

if [ -f "$PID_FILE" ]; then
    OLD_PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        kill "$OLD_PID" 2>/dev/null || true
        sleep 1
    fi
    rm -f "$PID_FILE"
fi

if [ -f "$BOOT_SCRIPT" ] && grep -q "opencreator-camera-tuner start" "$BOOT_SCRIPT"; then
    TMP_SCRIPT="${BOOT_SCRIPT}.tmp.$$"
    awk '
        /# >>> opencreator-camera-tuner start/ { skip=1; next }
        /# <<< opencreator-camera-tuner end/   { skip=0; next }
        !skip { print }
    ' "$BOOT_SCRIPT" > "$TMP_SCRIPT"
    mv "$TMP_SCRIPT" "$BOOT_SCRIPT"
    chmod 755 "$BOOT_SCRIPT"
    echo "[uninstall] Removed boot hook from ${BOOT_SCRIPT}."
fi

rm -rf "$APP_DIR" "$PLUGIN_ROOT"
echo "[uninstall] Removed ${APP_DIR} and ${PLUGIN_ROOT}."

if [ "$PURGE" -eq 1 ]; then
    rm -f "$CFG_FILE"
    echo "[uninstall] Deleted ${CFG_FILE}."
else
    echo "[uninstall] Preserved ${CFG_FILE} (pass --purge to remove)."
fi

echo "[uninstall] Complete."
