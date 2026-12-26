#!/bin/sh
set -u
PLUGIN_DIR="${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
. "$PLUGIN_DIR/scripts/common.sh"
pkill -f "scripts/oc-camera-tuner --data-dir" 2>/dev/null || true
oc_navi remove
echo "[$TITLE] Stopped. Profiles kept in $DATA_DIR (delete it to reset)."
echo "[$TITLE] The camera keeps its current values until it loses power."
exit 0
