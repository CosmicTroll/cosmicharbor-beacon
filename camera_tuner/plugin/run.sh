#!/bin/sh
# OpenCreator plugin launcher for Live Camera Tuner
# Follows the standard /usr/data/opencreator/plugins/<name>/plugin/run.sh pattern.

set -eu

HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
PLUGIN_ROOT="$(CDPATH= cd -- "$HERE/.." && pwd)"
DATA_DIR="${OC_PLUGIN_DATA:-$HERE}"

PYTHON_BIN="${CAMERA_TUNER_PYTHON:-/usr/data/python-hf/bin/python3.13}"
if [ ! -x "$PYTHON_BIN" ]; then
    PYTHON_BIN="$(command -v python3 || true)"
fi
if [ -z "$PYTHON_BIN" ]; then
    echo "[camera-tuner] ERROR: Python 3 runtime not found." >&2
    exit 1
fi

SCRIPT="${PLUGIN_ROOT}/camera_tuner.py"
if [ ! -f "$SCRIPT" ] && [ -f "/usr/data/opencreator/camera-tuner/camera_tuner.py" ]; then
    SCRIPT="/usr/data/opencreator/camera-tuner/camera_tuner.py"
fi

DEVICE="${CAMERA_TUNER_DEVICE:-/dev/video0}"
PORT="${CAMERA_TUNER_PORT:-7188}"
STREAM_PORT="${CAMERA_STREAM_PORT:-8080}"
CONFIG_PATH="${CAMERA_TUNER_CONFIG:-/usr/data/opencreator/klipper/config/camera_controls.json}"

mkdir -p "$DATA_DIR" 2>/dev/null || true

exec nice -n 10 "$PYTHON_BIN" "$SCRIPT" \
    --host 0.0.0.0 \
    --port "$PORT" \
    --device "$DEVICE" \
    --stream-port "$STREAM_PORT" \
    --config "$CONFIG_PATH"
