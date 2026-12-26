#!/bin/sh
# Idempotent installer for OpenCreator Live Camera Tuner.
# Usage: sh install.sh [--force]
#   --force  Overwrite existing /usr/data/opencreator/klipper/config/camera_controls.json

set -eu

FORCE=0
for arg in "$@"; do
    case "$arg" in
        --force) FORCE=1 ;;
        -h|--help)
            echo "Usage: sh install.sh [--force]"
            exit 0
            ;;
        *)
            echo "Unknown argument: $arg" >&2
            exit 1
            ;;
    esac
done

SRC_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
APP_DIR="/usr/data/opencreator/camera-tuner"
PLUGIN_DIR="/usr/data/opencreator/plugins/camera-tuner/plugin"
CFG_DIR="/usr/data/opencreator/klipper/config"
CFG_FILE="${CFG_DIR}/camera_controls.json"
BOOT_SCRIPT="/usr/data/opencreator/startup/scripts/30-camera.sh"
PID_FILE="/tmp/camera-tuner.pid"
LOG_FILE="/tmp/camera-tuner.log"
PORT="${CAMERA_TUNER_PORT:-7188}"

PYTHON_BIN="${CAMERA_TUNER_PYTHON:-/usr/data/python-hf/bin/python3.13}"
if [ ! -x "$PYTHON_BIN" ]; then
    PYTHON_BIN="$(command -v python3 || true)"
fi
if [ -z "$PYTHON_BIN" ]; then
    echo "[install] ERROR: Python 3 runtime not found at /usr/data/python-hf/bin/python3.13 or PATH." >&2
    exit 1
fi

echo "[install] Installing Live Camera Tuner into ${APP_DIR}..."
mkdir -p "$APP_DIR" "$PLUGIN_DIR" "$CFG_DIR"

cp "$SRC_DIR/camera_tuner/camera_tuner.py" "$APP_DIR/camera_tuner.py"
cp "$SRC_DIR/camera_tuner/camera_controls.json" "$APP_DIR/camera_controls.json"
cp "$SRC_DIR/camera_tuner/plugin/run.sh" "$PLUGIN_DIR/run.sh"
chmod 755 "$APP_DIR/camera_tuner.py" "$PLUGIN_DIR/run.sh"

# Link camera_tuner.py inside plugin root so oc-plugin can find it cleanly.
if [ ! -e "/usr/data/opencreator/plugins/camera-tuner/camera_tuner.py" ]; then
    ln -sf "$APP_DIR/camera_tuner.py" "/usr/data/opencreator/plugins/camera-tuner/camera_tuner.py"
fi

if [ ! -f "$CFG_FILE" ] || [ "$FORCE" -eq 1 ]; then
    cp "$SRC_DIR/camera_tuner/camera_controls.json" "$CFG_FILE"
    chmod 644 "$CFG_FILE"
    echo "[install] Installed boot defaults to ${CFG_FILE}"
else
    echo "[install] Preserving existing ${CFG_FILE} (pass --force to overwrite)."
fi

# Hook 30-camera.sh idempotently (with timestamped backup).
if [ -f "$BOOT_SCRIPT" ]; then
    if grep -q "opencreator-camera-tuner start" "$BOOT_SCRIPT"; then
        echo "[install] Boot hook already present in ${BOOT_SCRIPT}."
    else
        BACKUP="${BOOT_SCRIPT}.bak.$(date +%Y%m%d%H%M%S)"
        cp "$BOOT_SCRIPT" "$BACKUP"
        echo "[install] Backed up ${BOOT_SCRIPT} -> ${BACKUP}"

        cat >> "$BOOT_SCRIPT" <<'EOF'

# >>> opencreator-camera-tuner start
CAMERA_TUNER_PY="${CAMERA_TUNER_PY:-/usr/data/opencreator/camera-tuner/camera_tuner.py}"
CAMERA_TUNER_CFG="${CAMERA_TUNER_CFG:-/usr/data/opencreator/klipper/config/camera_controls.json}"
PYTHON_BIN="${CAMERA_TUNER_PYTHON:-/usr/data/python-hf/bin/python3.13}"
if [ -x "$PYTHON_BIN" ] && [ -f "$CAMERA_TUNER_PY" ] && [ -f "$CAMERA_TUNER_CFG" ]; then
    (
        sleep 2
        "$PYTHON_BIN" "$CAMERA_TUNER_PY" \
            --device /dev/video0 \
            --config "$CAMERA_TUNER_CFG" \
            --apply-only --retries 15 --retry-delay 1
    ) >/tmp/camera-tuner-boot.log 2>&1 &
fi
# <<< opencreator-camera-tuner end
EOF
        echo "[install] Appended boot hook to ${BOOT_SCRIPT}."
    fi
else
    echo "[install] NOTE: ${BOOT_SCRIPT} not found. Add the snippet from patches/30-camera.sh.patch manually."
fi

# Apply saved V4L2 controls immediately if /dev/video0 exists.
if [ -e /dev/video0 ]; then
    echo "[install] Applying saved V4L2 controls..."
    "$PYTHON_BIN" "$APP_DIR/camera_tuner.py" --device /dev/video0 --config "$CFG_FILE" --apply-only --retries 5 --retry-delay 1 || true
else
    echo "[install] NOTE: /dev/video0 not present; skipping immediate V4L2 apply."
fi

# Stop any previous instance cleanly.
if [ -f "$PID_FILE" ]; then
    OLD_PID="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        kill "$OLD_PID" 2>/dev/null || true
        sleep 1
    fi
    rm -f "$PID_FILE"
fi

echo "[install] Starting Live Camera Tuner on port ${PORT}..."
nohup nice -n 10 "$PYTHON_BIN" "$APP_DIR/camera_tuner.py" \
    --host 0.0.0.0 \
    --port "$PORT" \
    --device /dev/video0 \
    --config "$CFG_FILE" \
    >"$LOG_FILE" 2>&1 &
NEW_PID=$!
echo "$NEW_PID" > "$PID_FILE"
sleep 1

if kill -0 "$NEW_PID" 2>/dev/null; then
    echo "[install] Running (PID ${NEW_PID}). Log: ${LOG_FILE}"
else
    echo "[install] ERROR: Process exited early. Check ${LOG_FILE}" >&2
    exit 1
fi

# Verify HTTP 200 OK using Python stdlib (no curl dependency).
if "$PYTHON_BIN" - <<PY
import urllib.request
with urllib.request.urlopen("http://127.0.0.1:${PORT}/api/health", timeout=3) as resp:
    assert resp.status == 200, resp.status
    print("[install] Health check OK:", resp.read().decode("utf-8"))
PY
then
    echo "[install] Done! Open http://<PRINTER_IP>:${PORT} in your browser."
else
    echo "[install] WARNING: Health check failed. Inspect ${LOG_FILE}." >&2
    exit 1
fi
