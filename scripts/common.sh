#!/bin/sh
# Shared by install.sh / update.sh / uninstall.sh
PYTHON="/usr/data/python-hf/bin/python3"
DATA_DIR="/usr/data/opencreator/oc_camera_tuner_data"
PORT=8796
TITLE="OC Camera Tuner"
ICON="M4,4H7L9,2H15L17,4H20A2,2 0 0,1 22,6V18A2,2 0 0,1 20,20H4A2,2 0 0,1 2,18V6A2,2 0 0,1 4,4M12,7A5,5 0 0,0 7,12A5,5 0 0,0 12,17A5,5 0 0,0 17,12A5,5 0 0,0 12,7M12,9A3,3 0 0,1 15,12A3,3 0 0,1 12,15A3,3 0 0,1 9,12A3,3 0 0,1 12,9Z"

soc_ip() {
    ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p' | head -n 1
}

oc_navi() {   # add | remove
    [ -x "$PYTHON" ] || return 0
    OC_NAVI_HOST="$(soc_ip)" "$PYTHON" -I "$PLUGIN_DIR/scripts/oc_navi.py" "$1" "$TITLE" $PORT "/" "$ICON" 95 ||
        echo "[$TITLE] WARNING: Mainsail menu not changed."
}

oc_setup() {
    [ -d /usr/data/opencreator ] || { echo "[$TITLE] ERROR: this plugin is for the Creator 5 (SoC)"; exit 1; }
    BIN="$PLUGIN_DIR/scripts/oc-camera-tuner"
    [ -f "$BIN" ] || { echo "[$TITLE] ERROR: native binary missing: $BIN (run make first)"; exit 1; }
    [ -x "$BIN" ] || chmod 755 "$BIN" 2>/dev/null || true
    mkdir -p "$DATA_DIR"
    [ -e /dev/video0 ] || echo "[$TITLE] WARNING: /dev/video0 not found, is the camera connected?"
    if grep -qs "opencreator-camera-tuner start" /usr/data/opencreator/startup/scripts/30-camera.sh; then
        echo "[$TITLE] WARNING: Live Camera Tuner (Python) is installed too: at boot it writes its own values."
        echo "[$TITLE] Keep only one: run its uninstall.sh. Its camera_controls.json can be imported from the page."
    fi
    oc_navi add
    IP="$(soc_ip)"
    echo "[$TITLE] Web page: http://${IP:-<printer IP>}:$PORT/"
    echo "[$TITLE] The camera is not changed until you do it from the page."
}
