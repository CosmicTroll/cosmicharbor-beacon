#!/usr/bin/env python3
"""Lightweight V4L2 Live Camera Tuner for OpenCreator / Flashforge Creator 5 Pro.

Zero external dependencies (Python 3.13 stdlib only). Adjusts UVC camera controls
in real time while ustreamer is active using direct V4L2 ioctls—zero stream
restart, zero flicker, minimal RAM footprint.

License: MIT
Author: CosmicHarbor
"""

from __future__ import annotations

import argparse
import errno
import fcntl
import json
import os
import re
import signal
import struct
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# V4L2 ioctl constants and struct layouts (Linux videodev2.h)
# ---------------------------------------------------------------------------
VIDIOC_QUERYCTRL = 0xC0445624
VIDIOC_G_CTRL = 0xC008561B
VIDIOC_S_CTRL = 0xC008561C
VIDIOC_QUERYMENU = 0xC02C5625

V4L2_CTRL_FLAG_NEXT_CTRL = 0x80000000
V4L2_CTRL_FLAG_DISABLED = 0x0001
V4L2_CTRL_FLAG_GRABBED = 0x0002
V4L2_CTRL_FLAG_READ_ONLY = 0x0004
V4L2_CTRL_FLAG_INACTIVE = 0x0010

V4L2_CTRL_TYPE_INTEGER = 1
V4L2_CTRL_TYPE_BOOLEAN = 2
V4L2_CTRL_TYPE_MENU = 3
V4L2_CTRL_TYPE_BUTTON = 4
V4L2_CTRL_TYPE_INTEGER64 = 5
V4L2_CTRL_TYPE_CTRL_CLASS = 6

QUERYCTRL_FMT = "II32siiiiI2I"  # 68 bytes
CTRL_FMT = "Ii"  # 8 bytes
QUERYMENU_FMT = "II32sI"  # 44 bytes

DEFAULT_DEVICE = os.environ.get("CAMERA_TUNER_DEVICE", "/dev/video0")
DEFAULT_HOST = os.environ.get("CAMERA_TUNER_HOST", "0.0.0.0")
DEFAULT_PORT = int(os.environ.get("CAMERA_TUNER_PORT", "7188"))
DEFAULT_STREAM_PORT = int(os.environ.get("CAMERA_STREAM_PORT", "8080"))
DEFAULT_CONFIG_PATH = os.environ.get(
    "CAMERA_TUNER_CONFIG",
    "/usr/data/opencreator/klipper/config/camera_controls.json",
)
HERE = Path(__file__).resolve().parent
BUNDLED_DEFAULTS_PATH = HERE / "camera_controls.json"

# ---------------------------------------------------------------------------
# Optional Elgato Key Light proxy defaults (stdlib only, no hardcoded IPs)
# ---------------------------------------------------------------------------
DEFAULT_KEYLIGHT_PORT = int(os.environ.get("KEYLIGHT_PORT", "9123"))
DEFAULT_KEYLIGHT_CONFIG_PATH = os.environ.get("KEYLIGHT_CONFIG", "")
KEYLIGHT_BRIGHTNESS_MIN = 3
KEYLIGHT_BRIGHTNESS_MAX = 100
KEYLIGHT_KELVIN_MIN = 2900
KEYLIGHT_KELVIN_MAX = 7000
KEYLIGHT_MIRED_MIN = 143
KEYLIGHT_MIRED_MAX = 344
KEYLIGHT_TIMEOUT = 2.5

KEYLIGHT_PRESETS: dict[str, dict[str, Any]] = {
    "warm": {"label": "Warm", "on": 1, "brightness": 40, "temperature": 310, "kelvin": 3226},
    "daylight": {"label": "Daylight", "on": 1, "brightness": 65, "temperature": 192, "kelvin": 5208},
    "bright": {"label": "Bright", "on": 1, "brightness": 100, "temperature": 179, "kelvin": 5587},
    "off": {"label": "Off", "on": 0},
}

_HOST_RE = re.compile(r"^[A-Za-z0-9._:\[\]-]+$")

# Controls that toggle automatic vs. manual modes must be applied BEFORE
# dependent manual controls (e.g. WB Temperature, Exposure Absolute).
PRIORITY_CONTROL_ORDER = (
    9963788,   # White Balance Temperature, Auto
    10094849,  # Exposure, Auto
    10094851,  # Exposure, Auto Priority
    9963800,   # Power Line Frequency
)

# Fallback menu labels when VIDIOC_QUERYMENU is unavailable on a driver.
KNOWN_MENU_LABELS: dict[int, dict[int, str]] = {
    9963800: {0: "Disabled", 1: "50 Hz", 2: "60 Hz"},
    10094849: {0: "Auto Mode", 1: "Manual Mode", 3: "Aperture Priority"},
}

# Verified winning presets for USB 05a3:9230 (1280x720 MJPEG @ 30 fps).
PRESETS: dict[str, dict[str, Any]] = {
    "personal_best": {
        "label": "Personal Best 60Hz 30fps",
        "description": "Locked 30 fps, neutral whites, readable shroud, clean purge chute.",
        "controls": {
            9963776: 148,   # Brightness
            9963777: 33,    # Contrast
            9963778: 65,    # Saturation
            9963779: 0,     # Hue
            9963788: 1,     # White Balance Temperature, Auto (on)
            9963792: 138,   # Gamma
            9963800: 2,     # Power Line Frequency (60 Hz)
            9963802: 4800,  # White Balance Temperature
            9963803: 4,     # Sharpness
            9963804: 1,     # Backlight Compensation
            10094849: 1,    # Exposure, Auto (Manual)
            10094850: 120,  # Exposure (Absolute)
            10094851: 0,    # Exposure, Auto Priority (off)
        },
    },
    "low_light": {
        "label": "Low-Light / Dark PETG",
        "description": "Brighter exposure and gamma for dark filaments in dim enclosures.",
        "controls": {
            9963776: 162,
            9963777: 36,
            9963778: 60,
            9963779: 0,
            9963788: 0,
            9963792: 148,
            9963800: 2,
            9963802: 4600,
            9963803: 4,
            9963804: 2,
            10094849: 1,
            10094850: 240,
            10094851: 0,
        },
    },
    "auto_exposure": {
        "label": "Auto Exposure",
        "description": "Enables camera auto-exposure and auto white balance (60 Hz).",
        "controls": {
            9963788: 1,     # WB Auto on
            9963800: 2,     # Power Line Frequency 60 Hz
            10094849: 3,    # Aperture Priority
            10094851: 1,    # Auto Priority on
        },
    },
}

TYPE_MAP = {
    V4L2_CTRL_TYPE_INTEGER: "int",
    V4L2_CTRL_TYPE_BOOLEAN: "bool",
    V4L2_CTRL_TYPE_MENU: "menu",
    V4L2_CTRL_TYPE_BUTTON: "button",
    V4L2_CTRL_TYPE_INTEGER64: "int64",
}


class V4L2Error(RuntimeError):
    """Raised when a V4L2 ioctl operation fails."""


def _sort_control_ids(control_ids: list[int]) -> list[int]:
    """Order toggle/mode controls before dependent manual value controls."""
    priority_index = {cid: idx for idx, cid in enumerate(PRIORITY_CONTROL_ORDER)}
    return sorted(control_ids, key=lambda cid: (0 if cid in priority_index else 1, priority_index.get(cid, cid)))


def _parse_control_dict(raw: Any) -> dict[int, int]:
    """Parse a JSON mapping with either flat {id: val} or {'controls': {id: val}}."""
    if not isinstance(raw, dict):
        raise ValueError("Expected JSON object.")
    source = raw.get("controls", raw)
    if not isinstance(source, dict):
        raise ValueError("'controls' field must be an object.")
    parsed: dict[int, int] = {}
    for key, value in source.items():
        if isinstance(value, dict) and "value" in value:
            value = value["value"]
        cid = int(key)
        parsed[cid] = int(value)
    return parsed


def load_saved_controls(config_path: Path, fallback_path: Path | None = None) -> tuple[dict[int, int], Path | None]:
    """Load saved control values from disk, optionally falling back to defaults."""
    candidates = [config_path]
    if fallback_path and fallback_path != config_path:
        candidates.append(fallback_path)
    for path in candidates:
        if path.is_file():
            with path.open("r", encoding="utf-8") as fh:
                data = json.load(fh)
            return _parse_control_dict(data), path
    return {}, None


def save_controls_atomic(config_path: Path, controls: dict[int, int], names: dict[int, str] | None = None) -> None:
    """Atomically write camera_controls.json to disk."""
    config_path.parent.mkdir(parents=True, exist_ok=True)
    payload: dict[str, Any] = {
        "schema_version": 1,
        "updated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "controls": {str(cid): int(val) for cid, val in sorted(controls.items())},
    }
    if names:
        payload["labels"] = {str(cid): names[cid] for cid in sorted(controls) if cid in names}
    fd, tmp_name = tempfile.mkstemp(prefix=".camera_controls_", suffix=".tmp", dir=str(config_path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o644)
        os.replace(tmp_name, config_path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


# ---------------------------------------------------------------------------
# Elgato Key Light helpers (mired <-> Kelvin, config persistence, HTTP proxy)
# ---------------------------------------------------------------------------
def kelvin_to_mired(kelvin: int | float) -> int:
    """Convert color temperature in Kelvin (2900-7000) to Elgato mireds (143-344)."""
    k = max(KEYLIGHT_KELVIN_MIN, min(KEYLIGHT_KELVIN_MAX, float(kelvin)))
    mired = round(1_000_000.0 / k)
    return max(KEYLIGHT_MIRED_MIN, min(KEYLIGHT_MIRED_MAX, int(mired)))


def mired_to_kelvin(mired: int | float) -> int:
    """Convert Elgato mireds (143-344) to color temperature in Kelvin (2900-7000)."""
    m = max(KEYLIGHT_MIRED_MIN, min(KEYLIGHT_MIRED_MAX, float(mired)))
    k = round(1_000_000.0 / m)
    return max(KEYLIGHT_KELVIN_MIN, min(KEYLIGHT_KELVIN_MAX, int(k)))


def clamp_keylight_brightness(value: int | float) -> int:
    """Clamp Elgato Key Light brightness to 3-100%."""
    return max(KEYLIGHT_BRIGHTNESS_MIN, min(KEYLIGHT_BRIGHTNESS_MAX, int(round(float(value)))))


def resolve_keylight_config_path(config_path: Path, explicit_path: str | Path | None = None) -> Path:
    """Place keylight_config.json next to camera_controls.json unless overridden."""
    if explicit_path:
        return Path(explicit_path)
    if DEFAULT_KEYLIGHT_CONFIG_PATH:
        return Path(DEFAULT_KEYLIGHT_CONFIG_PATH)
    return config_path.parent / "keylight_config.json"


def sanitize_keylight_host(raw: Any, default_port: int = DEFAULT_KEYLIGHT_PORT) -> tuple[str, int]:
    """Validate and normalize an optional Key Light host/IP and port."""
    port = int(default_port)
    if not isinstance(raw, str):
        return "", port
    text = raw.strip()
    if not text:
        return "", port
    if text.lower().startswith("http://"):
        text = text[7:]
    elif text.lower().startswith("https://"):
        text = text[8:]
    text = text.split("/", 1)[0].split("?", 1)[0].split("#", 1)[0].strip()
    if not text:
        return "", port
    if not _HOST_RE.match(text):
        raise ValueError("Invalid Key Light host or IP address.")

    if text.startswith("[") and "]:" in text:
        host_part, port_part = text.rsplit("]:", 1)
        host = host_part + "]"
        port = int(port_part)
    elif text.count(":") == 1 and not text.startswith("["):
        host, port_part = text.split(":", 1)
        port = int(port_part)
    else:
        host = text

    if not host:
        raise ValueError("Invalid Key Light host or IP address.")
    if not (1 <= port <= 65535):
        raise ValueError("Key Light port must be between 1 and 65535.")
    return host, port


def load_keylight_config(keylight_config_path: Path) -> dict[str, Any]:
    """Load optional Key Light config from disk; returns empty host when absent."""
    if keylight_config_path.is_file():
        try:
            with keylight_config_path.open("r", encoding="utf-8") as fh:
                data = json.load(fh)
            if isinstance(data, dict):
                raw_port = int(data.get("port", DEFAULT_KEYLIGHT_PORT) or DEFAULT_KEYLIGHT_PORT)
                host, port = sanitize_keylight_host(data.get("host", ""), raw_port)
                return {"host": host, "port": port}
        except (OSError, ValueError, TypeError):
            pass
    return {"host": "", "port": DEFAULT_KEYLIGHT_PORT}


def save_keylight_config_atomic(keylight_config_path: Path, host: str, port: int = DEFAULT_KEYLIGHT_PORT) -> dict[str, Any]:
    """Atomically persist keylight_config.json next to camera_controls.json."""
    clean_host, clean_port = sanitize_keylight_host(host, port)
    keylight_config_path.parent.mkdir(parents=True, exist_ok=True)
    payload: dict[str, Any] = {
        "schema_version": 1,
        "updated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": clean_host,
        "port": clean_port,
    }
    fd, tmp_name = tempfile.mkstemp(prefix=".keylight_config_", suffix=".tmp", dir=str(keylight_config_path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2)
            fh.write("\n")
        os.chmod(tmp_name, 0o644)
        os.replace(tmp_name, keylight_config_path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise
    return {"host": clean_host, "port": clean_port}


def _normalize_keylight_response(data: dict[str, Any]) -> dict[str, Any]:
    lights = data.get("lights") or []
    light = lights[0] if lights and isinstance(lights[0], dict) else {}
    on = 1 if light.get("on") else 0
    brightness = clamp_keylight_brightness(light.get("brightness", 50))
    raw_temp = light.get("temperature", 200)
    temperature = max(KEYLIGHT_MIRED_MIN, min(KEYLIGHT_MIRED_MAX, int(round(float(raw_temp)))))
    return {
        "on": on,
        "brightness": brightness,
        "temperature": temperature,
        "kelvin": mired_to_kelvin(temperature),
    }


def _keylight_request(host: str, port: int, method: str = "GET", payload: dict[str, Any] | None = None) -> dict[str, Any]:
    url = f"http://{host}:{port}/elgato/lights"
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Accept": "application/json"}
    if data is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=KEYLIGHT_TIMEOUT) as resp:
        raw = resp.read().decode("utf-8", errors="replace")
    parsed = json.loads(raw)
    if not isinstance(parsed, dict):
        raise ValueError("Unexpected response from Key Light.")
    return _normalize_keylight_response(parsed)


def _build_keylight_patch(body: dict[str, Any]) -> dict[str, Any]:
    patch: dict[str, Any] = {}
    preset_key = body.get("preset")
    if isinstance(preset_key, str) and preset_key in KEYLIGHT_PRESETS:
        preset = KEYLIGHT_PRESETS[preset_key]
        patch["on"] = int(preset["on"])
        if "brightness" in preset:
            patch["brightness"] = clamp_keylight_brightness(preset["brightness"])
        if "temperature" in preset:
            patch["temperature"] = max(KEYLIGHT_MIRED_MIN, min(KEYLIGHT_MIRED_MAX, int(preset["temperature"])))
        return patch

    if "on" in body:
        val = body["on"]
        if isinstance(val, bool):
            patch["on"] = 1 if val else 0
        else:
            patch["on"] = 1 if int(val) != 0 else 0
    if "brightness" in body:
        patch["brightness"] = clamp_keylight_brightness(body["brightness"])
    if "kelvin" in body:
        patch["temperature"] = kelvin_to_mired(body["kelvin"])
    elif "temperature" in body:
        patch["temperature"] = max(KEYLIGHT_MIRED_MIN, min(KEYLIGHT_MIRED_MAX, int(round(float(body["temperature"])))))
    if not patch:
        raise ValueError("No Key Light parameters supplied.")
    return patch


class V4L2Camera:
    """Minimal, thread-safe V4L2 control interface using raw ioctls."""

    def __init__(self, device: str = DEFAULT_DEVICE) -> None:
        self.device = device
        self._lock = threading.Lock()

    def _open_fd(self) -> int:
        return os.open(self.device, os.O_RDWR | os.O_NONBLOCK)

    def _query_menu(self, fd: int, ctrl_id: int, minimum: int, maximum: int) -> list[dict[str, Any]]:
        items: list[dict[str, Any]] = []
        for idx in range(minimum, maximum + 1):
            buf = bytearray(struct.pack(QUERYMENU_FMT, ctrl_id, idx, b"", 0))
            try:
                fcntl.ioctl(fd, VIDIOC_QUERYMENU, buf)
            except OSError:
                continue
            _, _, name_bytes, _ = struct.unpack(QUERYMENU_FMT, buf)
            label = name_bytes.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()
            if not label:
                label = KNOWN_MENU_LABELS.get(ctrl_id, {}).get(idx, str(idx))
            items.append({"value": idx, "label": label})
        if not items and ctrl_id in KNOWN_MENU_LABELS:
            items = [{"value": k, "label": v} for k, v in sorted(KNOWN_MENU_LABELS[ctrl_id].items())]
        return items

    def list_controls(self) -> list[dict[str, Any]]:
        """Enumerate all supported V4L2 controls with current values and metadata."""
        controls: list[dict[str, Any]] = []
        with self._lock:
            fd = self._open_fd()
            try:
                ctrl_id = V4L2_CTRL_FLAG_NEXT_CTRL
                while True:
                    buf = bytearray(struct.pack(QUERYCTRL_FMT, ctrl_id, 0, b"", 0, 0, 0, 0, 0, 0, 0))
                    try:
                        fcntl.ioctl(fd, VIDIOC_QUERYCTRL, buf)
                    except OSError as exc:
                        if exc.errno == errno.EINVAL:
                            break
                        raise V4L2Error(f"VIDIOC_QUERYCTRL failed: {exc}") from exc

                    (
                        cid,
                        ctype,
                        name_bytes,
                        minimum,
                        maximum,
                        step,
                        default,
                        flags,
                        _res0,
                        _res1,
                    ) = struct.unpack(QUERYCTRL_FMT, buf)

                    ctrl_id = cid | V4L2_CTRL_FLAG_NEXT_CTRL
                    if flags & V4L2_CTRL_FLAG_DISABLED:
                        continue
                    if ctype == V4L2_CTRL_TYPE_CTRL_CLASS or ctype == V4L2_CTRL_TYPE_BUTTON:
                        continue
                    if ctype not in TYPE_MAP:
                        continue

                    name = name_bytes.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()
                    value = default
                    readable = True
                    gbuf = bytearray(struct.pack(CTRL_FMT, cid, 0))
                    try:
                        fcntl.ioctl(fd, VIDIOC_G_CTRL, gbuf)
                        _, value = struct.unpack(CTRL_FMT, gbuf)
                    except OSError:
                        readable = False

                    entry: dict[str, Any] = {
                        "id": cid,
                        "name": name,
                        "type": TYPE_MAP[ctype],
                        "value": value,
                        "min": minimum,
                        "max": maximum,
                        "step": step if step > 0 else 1,
                        "default": default,
                        "read_only": bool(flags & V4L2_CTRL_FLAG_READ_ONLY) or not readable,
                        "inactive": bool(flags & V4L2_CTRL_FLAG_INACTIVE),
                    }
                    if ctype == V4L2_CTRL_TYPE_MENU:
                        entry["menu"] = self._query_menu(fd, cid, minimum, maximum)
                    controls.append(entry)
            finally:
                os.close(fd)
        return controls

    def set_controls(self, values: dict[int, int]) -> dict[str, Any]:
        """Set one or more V4L2 controls in dependency-safe order."""
        applied: dict[str, int] = {}
        errors: dict[str, str] = {}
        ordered_ids = _sort_control_ids(list(values.keys()))

        with self._lock:
            fd = self._open_fd()
            try:
                for cid in ordered_ids:
                    val = int(values[cid])
                    sbuf = bytearray(struct.pack(CTRL_FMT, cid, val))
                    try:
                        fcntl.ioctl(fd, VIDIOC_S_CTRL, sbuf)
                    except OSError as exc:
                        errors[str(cid)] = exc.strerror or str(exc)
                        continue
                    # Read back actual hardware value in case driver clamped it.
                    gbuf = bytearray(struct.pack(CTRL_FMT, cid, 0))
                    try:
                        fcntl.ioctl(fd, VIDIOC_G_CTRL, gbuf)
                        _, actual = struct.unpack(CTRL_FMT, gbuf)
                        applied[str(cid)] = actual
                    except OSError:
                        applied[str(cid)] = val
            finally:
                os.close(fd)
        return {"applied": applied, "errors": errors}


# ---------------------------------------------------------------------------
# Responsive Dark-Mode Web UI (zero external assets, auto-detects host IP)
# ---------------------------------------------------------------------------
HTML_TEMPLATE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Live Camera Tuner</title>
<style>
  :root {
    --bg: #0f1115;
    --panel: #171b22;
    --panel-alt: #1f252f;
    --border: #2a3240;
    --text: #eef1f5;
    --muted: #9aa4b2;
    --accent: #3b82f6;
    --accent-hover: #2563eb;
    --ok: #22c55e;
    --warn: #f59e0b;
    --err: #ef4444;
    --radius: 12px;
  }
  * { box-sizing: border-box; }
  html, body {
    margin: 0; padding: 0;
    background: var(--bg); color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    line-height: 1.4;
  }
  header {
    display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
    gap: 10px; padding: 14px 18px;
    background: var(--panel); border-bottom: 1px solid var(--border);
  }
  header h1 { margin: 0; font-size: 1.05rem; font-weight: 600; letter-spacing: 0.01em; }
  .meta { display: flex; flex-wrap: wrap; align-items: center; gap: 8px; font-size: 0.8rem; color: var(--muted); }
  .badge {
    padding: 3px 9px; border-radius: 999px;
    background: var(--panel-alt); border: 1px solid var(--border);
    color: var(--text); font-variant-numeric: tabular-nums;
  }
  .badge.ok { border-color: rgba(34,197,94,0.45); color: #86efac; }
  .badge.accent { border-color: rgba(59,130,246,0.55); color: #93c5fd; }
  .layout {
    display: grid; grid-template-columns: minmax(0, 1.38fr) minmax(300px, 1fr);
    gap: 16px; padding: 16px; max-width: 1460px; margin: 0 auto;
  }
  @media (max-width: 920px) {
    .layout { grid-template-columns: 1fr; padding: 12px; }
  }
  .card {
    background: var(--panel); border: 1px solid var(--border);
    border-radius: var(--radius); overflow: hidden;
  }
  .stream-wrap {
    position: relative; background: #000;
    aspect-ratio: 16 / 9; width: 100%;
    overflow: hidden;
    touch-action: none;
    user-select: none;
    -webkit-user-select: none;
    cursor: grab;
  }
  .stream-wrap.dragging { cursor: grabbing; }
  .stream-wrap img {
    position: absolute; inset: 0;
    width: 100%; height: 100%;
    object-fit: cover;
    display: block;
    transform-origin: center center;
    will-change: transform;
    pointer-events: none;
  }
  .stream-wrap img.smooth { transition: transform 0.2s ease-out; }
  .grid-overlay {
    position: absolute; inset: 0;
    pointer-events: none;
    opacity: 0;
    transition: opacity 0.15s ease;
    z-index: 4;
  }
  .grid-overlay.show { opacity: 1; }
  .grid-overlay::before {
    content: ""; position: absolute; inset: 0;
    background-image:
      linear-gradient(to right, rgba(255,255,255,0.28) 1px, transparent 1px),
      linear-gradient(to bottom, rgba(255,255,255,0.28) 1px, transparent 1px);
    background-size: 33.3333% 33.3333%;
    background-position: 0 0;
  }
  .crosshair {
    position: absolute; left: 50%; top: 50%;
    width: 24px; height: 24px;
    transform: translate(-50%, -50%);
  }
  .crosshair::before, .crosshair::after {
    content: ""; position: absolute; background: rgba(96,165,250,0.85);
  }
  .crosshair::before { left: 50%; top: 0; width: 1.5px; height: 100%; transform: translateX(-50%); }
  .crosshair::after { top: 50%; left: 0; height: 1.5px; width: 100%; transform: translateY(-50%); }
  .stream-hud {
    position: absolute; right: 10px; top: 10px; z-index: 5;
    display: flex; gap: 6px; pointer-events: none;
  }
  .hud-pill {
    padding: 3px 8px; border-radius: 999px;
    background: rgba(15,17,21,0.72); border: 1px solid rgba(255,255,255,0.18);
    color: #eef1f5; font-size: 0.74rem; font-variant-numeric: tabular-nums;
    backdrop-filter: blur(4px);
  }
  .viewer-bar {
    display: flex; flex-direction: column; gap: 10px;
    padding: 11px 14px; border-top: 1px solid var(--border);
    background: var(--panel);
  }
  .zoom-row {
    display: flex; flex-wrap: wrap; align-items: center; gap: 10px;
  }
  .zoom-row input[type="range"] { flex: 1; min-width: 120px; accent-color: var(--accent); height: 22px; }
  .focus-row {
    display: flex; flex-wrap: wrap; align-items: center; gap: 6px;
  }
  .stream-bar {
    display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
    gap: 8px; padding: 10px 14px; font-size: 0.82rem; color: var(--muted);
    border-top: 1px solid var(--border);
  }
  .btn-group { display: flex; flex-wrap: wrap; gap: 6px; align-items: center; }
  .presets {
    display: grid; grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 8px; padding: 12px 14px; border-bottom: 1px solid var(--border);
  }
  @media (max-width: 520px) { .presets { grid-template-columns: 1fr; } }
  .compare-bar {
    display: flex; flex-wrap: wrap; gap: 8px;
    padding: 10px 14px; border-bottom: 1px solid var(--border);
    background: rgba(31,37,47,0.45);
  }
  .actions {
    display: flex; flex-wrap: wrap; gap: 8px;
    padding: 12px 14px; border-top: 1px solid var(--border);
    background: var(--panel);
  }
  button {
    appearance: none; border: 1px solid var(--border);
    background: var(--panel-alt); color: var(--text);
    padding: 8px 11px; border-radius: 9px;
    font-size: 0.84rem; font-weight: 500; cursor: pointer;
    transition: background 0.15s, border-color 0.15s;
  }
  button:hover { background: #262e3b; border-color: #3d485d; }
  button.primary { background: var(--accent); border-color: var(--accent); color: #fff; }
  button.primary:hover { background: var(--accent-hover); border-color: var(--accent-hover); }
  button.active {
    background: rgba(59,130,246,0.22); border-color: var(--accent); color: #bfdbfe;
  }
  button.warn-active {
    background: rgba(245,158,11,0.22); border-color: var(--warn); color: #fde68a;
  }
  button.sm { padding: 6px 9px; font-size: 0.78rem; border-radius: 8px; }
  button.preset { text-align: left; }
  button.preset small { display: block; color: var(--muted); font-weight: 400; font-size: 0.74rem; margin-top: 2px; }
  .controls-list {
    padding: 10px 14px 14px; display: flex; flex-direction: column; gap: 12px;
    max-height: 62vh; overflow-y: auto;
  }
  @media (max-width: 920px) { .controls-list { max-height: none; } }
  .ctrl {
    padding: 10px 12px; border-radius: 10px;
    background: var(--panel-alt); border: 1px solid var(--border);
  }
  .ctrl.inactive { opacity: 0.58; }
  .ctrl-head {
    display: flex; align-items: center; justify-content: space-between;
    gap: 8px; margin-bottom: 6px; font-size: 0.88rem;
  }
  .ctrl-name { font-weight: 500; }
  .ctrl-val { font-variant-numeric: tabular-nums; color: #93c5fd; font-size: 0.84rem; min-width: 44px; text-align: right; }
  .ctrl-range { display: flex; align-items: center; gap: 10px; }
  input[type="range"] { flex: 1; accent-color: var(--accent); height: 22px; }
  select {
    width: 100%; background: var(--panel); color: var(--text);
    border: 1px solid var(--border); border-radius: 8px;
    padding: 8px 10px; font-size: 0.88rem;
  }
  .toggle-row { display: flex; align-items: center; justify-content: space-between; }
  .toggle-row input[type="checkbox"] { width: 20px; height: 20px; accent-color: var(--accent); }
  .toast {
    position: fixed; left: 50%; bottom: 18px; transform: translateX(-50%);
    background: #111827; color: var(--text); border: 1px solid var(--border);
    padding: 9px 16px; border-radius: 999px; font-size: 0.84rem;
    opacity: 0; pointer-events: none; transition: opacity 0.2s;
    box-shadow: 0 8px 24px rgba(0,0,0,0.45);
    z-index: 50;
  }
  .toast.show { opacity: 1; }
  .hint { font-size: 0.78rem; color: var(--muted); }
  .left-col { display: flex; flex-direction: column; gap: 16px; min-width: 0; }
  .kl-card { padding: 12px 14px; display: flex; flex-direction: column; gap: 10px; }
  .kl-head { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 8px; }
  .kl-title { font-size: 0.94rem; font-weight: 600; display: flex; align-items: center; gap: 8px; }
  .kl-config-row { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
  .kl-config-row input[type="text"] {
    flex: 1; min-width: 170px;
    background: var(--panel-alt); color: var(--text);
    border: 1px solid var(--border); border-radius: 8px;
    padding: 7px 10px; font-size: 0.84rem;
  }
  .kl-controls { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 10px; }
  @media (max-width: 600px) { .kl-controls { grid-template-columns: 1fr; } }
  .kl-controls.disabled { opacity: 0.5; pointer-events: none; }
  .kl-box {
    padding: 9px 11px; border-radius: 10px;
    background: var(--panel-alt); border: 1px solid var(--border);
  }
  .kl-presets { display: flex; flex-wrap: wrap; gap: 6px; align-items: center; }
  .kl-presets.disabled { opacity: 0.5; pointer-events: none; }
  button.kl-on { background: rgba(34,197,94,0.2); border-color: rgba(34,197,94,0.55); color: #86efac; }
  .badge.warn { border-color: rgba(245,158,11,0.55); color: #fde68a; }
  .badge.err { border-color: rgba(239,68,68,0.55); color: #fca5a5; }
</style>
</head>
<body>
<header>
  <h1>Live Camera Tuner</h1>
  <div class="meta">
    <span class="badge" id="device-badge">/dev/video0</span>
    <span class="badge ok" id="fps-hint">1280×720 MJPEG • Target 30 fps</span>
    <span class="badge accent" id="zoom-badge">1.0×</span>
    <span class="badge" id="status-badge">Loading…</span>
  </div>
</header>

<main class="layout">
  <div class="left-col">
  <section class="card">
    <div class="stream-wrap" id="stream-wrap" title="Scroll or pinch to zoom • Drag to pan • Double-click to reset">
      <img id="live-stream" alt="Live camera stream" crossorigin="anonymous" draggable="false">
      <div class="grid-overlay" id="grid-overlay"><div class="crosshair"></div></div>
      <div class="stream-hud">
        <span class="hud-pill" id="hud-zoom">1.0× Full View</span>
      </div>
    </div>

    <div class="viewer-bar">
      <div class="zoom-row">
        <span class="hint" style="min-width:42px;">Zoom</span>
        <input type="range" id="zoom-slider" min="1" max="4" step="0.05" value="1">
        <span class="ctrl-val" id="zoom-val">1.0×</span>
        <button type="button" class="sm" id="btn-grid">Grid</button>
        <button type="button" class="sm" id="btn-reset-view">Reset 1×</button>
      </div>
      <div class="focus-row" id="focus-presets"></div>
      <div class="btn-group" style="justify-content:space-between;">
        <span class="hint" id="focus-hint">Scroll/pinch to zoom, drag to pan, double-tap to reset.</span>
        <button type="button" class="sm" id="btn-save-view">Save Current View to Selected Preset</button>
      </div>
    </div>

    <div class="stream-bar">
      <span id="stream-url" class="hint">Connecting to stream…</span>
      <div class="btn-group">
        <button type="button" class="sm" id="reload-stream">Reload Stream</button>
        <button type="button" class="sm primary" id="btn-save-crop">Save Crop</button>
        <a id="snapshot-link" target="_blank" rel="noopener"><button type="button" class="sm">Full Snapshot</button></a>
      </div>
    </div>
  </section>

  <section class="card kl-card" id="keylight-panel">
    <div class="kl-head">
      <div class="kl-title">
        <span>Key Light</span>
        <span class="badge" id="kl-status">Not configured</span>
      </div>
      <div class="btn-group">
        <button type="button" class="sm" id="kl-toggle" disabled>Off</button>
        <button type="button" class="sm" id="kl-refresh" title="Refresh Key Light state">Refresh</button>
      </div>
    </div>

    <div class="kl-config-row">
      <input type="text" id="kl-host" placeholder="Optional Key Light IP or host (e.g. keylight.local)" autocomplete="off" spellcheck="false">
      <button type="button" class="sm" id="kl-save-host">Save Host</button>
    </div>

    <div class="kl-controls disabled" id="kl-controls">
      <div class="kl-box">
        <div class="ctrl-head">
          <span class="ctrl-name">Brightness</span>
          <span class="ctrl-val" id="kl-brightness-val">—</span>
        </div>
        <div class="ctrl-range">
          <input type="range" id="kl-brightness" min="3" max="100" step="1" value="50">
        </div>
      </div>
      <div class="kl-box">
        <div class="ctrl-head">
          <span class="ctrl-name">Color Temp</span>
          <span class="ctrl-val" id="kl-kelvin-val">—</span>
        </div>
        <div class="ctrl-range">
          <input type="range" id="kl-kelvin" min="2900" max="7000" step="50" value="5000">
        </div>
        <div class="hint" id="kl-mired-hint">Mired: — (143–344)</div>
      </div>
    </div>

    <div class="kl-presets disabled" id="kl-presets">
      <span class="hint" style="margin-right:2px;">Presets:</span>
      <button type="button" class="sm" data-kl-preset="warm">Warm (40%, ~3200K)</button>
      <button type="button" class="sm" data-kl-preset="daylight">Daylight (65%, ~5200K)</button>
      <button type="button" class="sm" data-kl-preset="bright">Bright (100%, ~5600K)</button>
      <button type="button" class="sm" data-kl-preset="off">Off</button>
    </div>
  </section>
  </div>

  <section class="card">
    <div class="presets" id="presets-container"></div>
    <div class="compare-bar">
      <button type="button" class="sm" id="btn-compare-saved">Compare Saved</button>
      <button type="button" class="sm" id="btn-peek-stock">Hold to Peek Stock</button>
      <span class="hint" id="compare-hint" style="align-self:center;">Instant A/B check</span>
    </div>
    <div class="controls-list" id="controls-list">
      <div class="hint">Querying V4L2 controls…</div>
    </div>
    <div class="actions">
      <button type="button" class="primary" id="btn-save">Save as Boot Default</button>
      <button type="button" id="btn-apply-saved">Apply Saved</button>
      <button type="button" id="btn-reset-stock">Reset to Stock</button>
    </div>
  </section>
</main>

<div class="toast" id="toast"></div>

<script>
(() => {
  const STREAM_PORT = __STREAM_PORT__;
  const host = window.location.hostname || "localhost";
  const proto = window.location.protocol === "https:" ? "https:" : "http:";
  const streamBase = `${proto}//${host}:${STREAM_PORT}`;
  const streamUrl = `${streamBase}/stream?dual_final_frames=1&advance_headers=1`;
  const snapshotUrl = `${streamBase}/?action=snapshot`;

  const STORAGE_PRESETS_KEY = "oc_camera_tuner_focus_presets_v2";
  const STORAGE_GRID_KEY = "oc_camera_tuner_grid_v1";

  // With CSS `translate3d(tx, ty, 0) scale(z)` around center-center,
  // bringing image point (targetX, targetY) in [0..1] to the viewport center
  // requires panXNorm = z * (0.5 - targetX) and panYNorm = z * (0.5 - targetY).
  function targetToPan(z, targetX, targetY) {
    return {
      panXNorm: Number((z * (0.5 - targetX)).toFixed(4)),
      panYNorm: Number((z * (0.5 - targetY)).toFixed(4)),
    };
  }

  const DEFAULT_FOCUS_PRESETS = {
    full: { label: "Full View", zoom: 1.0, ...targetToPan(1.0, 0.50, 0.50) },
    first_layer: { label: "First Layer", zoom: 1.8, ...targetToPan(1.8, 0.50, 0.45) },
    prime_tower: { label: "Prime Tower", zoom: 2.2, ...targetToPan(2.2, 0.28, 0.36) },
    back_left: { label: "Back-Left Corner", zoom: 2.6, ...targetToPan(2.6, 0.16, 0.33) },
    tool_docks: { label: "Tool Docks", zoom: 2.3, ...targetToPan(2.3, 0.72, 0.18) },
  };

  const streamWrap = document.getElementById("stream-wrap");
  const streamImg = document.getElementById("live-stream");
  const gridOverlay = document.getElementById("grid-overlay");
  const streamLabel = document.getElementById("stream-url");
  const snapLink = document.getElementById("snapshot-link");
  const statusBadge = document.getElementById("status-badge");
  const deviceBadge = document.getElementById("device-badge");
  const zoomBadge = document.getElementById("zoom-badge");
  const hudZoom = document.getElementById("hud-zoom");
  const zoomSlider = document.getElementById("zoom-slider");
  const zoomVal = document.getElementById("zoom-val");
  const focusContainer = document.getElementById("focus-presets");
  const btnGrid = document.getElementById("btn-grid");
  const btnSaveView = document.getElementById("btn-save-view");
  const btnCompareSaved = document.getElementById("btn-compare-saved");
  const btnPeekStock = document.getElementById("btn-peek-stock");
  const compareHint = document.getElementById("compare-hint");
  const controlsList = document.getElementById("controls-list");
  const presetsContainer = document.getElementById("presets-container");
  const toastEl = document.getElementById("toast");

  streamImg.src = streamUrl;
  streamLabel.textContent = streamUrl;
  snapLink.href = snapshotUrl;

  let controls = [];
  let presets = {};
  let savedControls = {};
  const pending = {};
  let flushTimer = null;
  let toastTimer = null;

  // Digital Zoom & Pan state (pure CSS/client-side; pan stored normalized to viewport size)
  let zoom = 1.0;
  let panXNorm = 0.0;
  let panYNorm = 0.0;
  let activeFocusKey = "full";
  let focusPresets = loadFocusPresets();

  // Pointer / touch tracking
  let isDragging = false;
  let dragStartX = 0;
  let dragStartY = 0;
  let dragOriginPanX = 0;
  let dragOriginPanY = 0;
  let pinchStartDist = 0;
  let pinchStartZoom = 1.0;
  let lastTapTime = 0;

  // A/B compare state
  let comparingSaved = false;
  let peekingStock = false;
  let stashedLive = null;

  function loadFocusPresets() {
    const merged = {};
    for (const [k, v] of Object.entries(DEFAULT_FOCUS_PRESETS)) merged[k] = { ...v };
    try {
      const raw = localStorage.getItem(STORAGE_PRESETS_KEY);
      if (raw) {
        const parsed = JSON.parse(raw);
        for (const k of Object.keys(merged)) {
          if (parsed && parsed[k]) {
            merged[k].zoom = clamp(Number(parsed[k].zoom) || 1.0, 1.0, 4.0);
            merged[k].panXNorm = Number(parsed[k].panXNorm) || 0.0;
            merged[k].panYNorm = Number(parsed[k].panYNorm) || 0.0;
          }
        }
      }
    } catch (_) {}
    return merged;
  }

  function persistFocusPresets() {
    try {
      localStorage.setItem(STORAGE_PRESETS_KEY, JSON.stringify(focusPresets));
    } catch (_) {}
  }

  function clamp(v, lo, hi) {
    return Math.min(hi, Math.max(lo, v));
  }

  function toast(msg, isErr = false) {
    toastEl.textContent = msg;
    toastEl.style.borderColor = isErr ? "rgba(239,68,68,0.6)" : "rgba(34,197,94,0.45)";
    toastEl.classList.add("show");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => toastEl.classList.remove("show"), 2600);
  }

  function applyTransform(smooth = false) {
    zoom = clamp(zoom, 1.0, 4.0);
    const maxPanNorm = (zoom - 1.0) / 2.0;
    panXNorm = zoom <= 1.001 ? 0.0 : clamp(panXNorm, -maxPanNorm, maxPanNorm);
    panYNorm = zoom <= 1.001 ? 0.0 : clamp(panYNorm, -maxPanNorm, maxPanNorm);

    const w = streamWrap.clientWidth || 1;
    const h = streamWrap.clientHeight || 1;
    const tx = panXNorm * w;
    const ty = panYNorm * h;

    streamImg.classList.toggle("smooth", smooth);
    streamImg.style.transform = `translate3d(${tx.toFixed(1)}px, ${ty.toFixed(1)}px, 0) scale(${zoom.toFixed(3)})`;

    const zText = `${zoom.toFixed(1)}×`;
    zoomSlider.value = zoom.toFixed(2);
    zoomVal.textContent = zText;
    zoomBadge.textContent = zText;
    const pLabel = focusPresets[activeFocusKey] ? focusPresets[activeFocusKey].label : "Custom";
    hudZoom.textContent = zoom <= 1.01 ? "1.0× Full View" : `${zText} ${pLabel}`;
  }

  function selectFocusPreset(key) {
    const p = focusPresets[key];
    if (!p) return;
    activeFocusKey = key;
    zoom = p.zoom;
    panXNorm = p.panXNorm;
    panYNorm = p.panYNorm;
    applyTransform(true);
    renderFocusPresets();
  }

  function resetView() {
    selectFocusPreset("full");
  }

  function renderFocusPresets() {
    focusContainer.innerHTML = "";
    for (const [key, p] of Object.entries(focusPresets)) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = "sm" + (key === activeFocusKey ? " active" : "");
      btn.textContent = p.label;
      btn.addEventListener("click", () => selectFocusPreset(key));
      focusContainer.appendChild(btn);
    }
    btnSaveView.disabled = activeFocusKey === "full";
  }

  btnSaveView.addEventListener("click", () => {
    if (activeFocusKey === "full") {
      toast("Select a zoom preset (other than Full View) first", true);
      return;
    }
    focusPresets[activeFocusKey].zoom = Number(zoom.toFixed(2));
    focusPresets[activeFocusKey].panXNorm = Number(panXNorm.toFixed(4));
    focusPresets[activeFocusKey].panYNorm = Number(panYNorm.toFixed(4));
    persistFocusPresets();
    toast(`Saved view to "${focusPresets[activeFocusKey].label}" (${zoom.toFixed(1)}×)`);
  });

  zoomSlider.addEventListener("input", () => {
    zoom = Number(zoomSlider.value);
    applyTransform(false);
  });

  document.getElementById("btn-reset-view").addEventListener("click", resetView);

  // Framing grid toggle
  let gridOn = false;
  try { gridOn = localStorage.getItem(STORAGE_GRID_KEY) === "1"; } catch (_) {}
  function syncGrid() {
    gridOverlay.classList.toggle("show", gridOn);
    btnGrid.classList.toggle("active", gridOn);
  }
  btnGrid.addEventListener("click", () => {
    gridOn = !gridOn;
    try { localStorage.setItem(STORAGE_GRID_KEY, gridOn ? "1" : "0"); } catch (_) {}
    syncGrid();
  });
  syncGrid();

  // Desktop scroll-wheel zoom centered on cursor
  streamWrap.addEventListener("wheel", (e) => {
    e.preventDefault();
    const rect = streamWrap.getBoundingClientRect();
    const cx = (e.clientX - rect.left) / rect.width - 0.5;
    const cy = (e.clientY - rect.top) / rect.height - 0.5;
    const oldZoom = zoom;
    const factor = e.deltaY < 0 ? 1.16 : 1 / 1.16;
    const newZoom = clamp(oldZoom * factor, 1.0, 4.0);
    if (Math.abs(newZoom - oldZoom) < 0.001) return;
    const ratio = newZoom / oldZoom;
    panXNorm = panXNorm * ratio - cx * (ratio - 1);
    panYNorm = panYNorm * ratio - cy * (ratio - 1);
    zoom = newZoom;
    applyTransform(false);
  }, { passive: false });

  // Desktop drag pan
  streamWrap.addEventListener("mousedown", (e) => {
    if (e.button !== 0 || zoom <= 1.001) return;
    isDragging = true;
    streamWrap.classList.add("dragging");
    dragStartX = e.clientX;
    dragStartY = e.clientY;
    dragOriginPanX = panXNorm;
    dragOriginPanY = panYNorm;
  });
  window.addEventListener("mousemove", (e) => {
    if (!isDragging) return;
    const w = streamWrap.clientWidth || 1;
    const h = streamWrap.clientHeight || 1;
    panXNorm = dragOriginPanX + (e.clientX - dragStartX) / w;
    panYNorm = dragOriginPanY + (e.clientY - dragStartY) / h;
    applyTransform(false);
  });
  window.addEventListener("mouseup", () => {
    isDragging = false;
    streamWrap.classList.remove("dragging");
  });

  // Double-click reset
  streamWrap.addEventListener("dblclick", () => resetView());

  // Touch pinch-zoom, drag-pan, and double-tap reset (mobile/iPhone)
  function touchDist(t1, t2) {
    const dx = t2.clientX - t1.clientX;
    const dy = t2.clientY - t1.clientY;
    return Math.hypot(dx, dy);
  }
  streamWrap.addEventListener("touchstart", (e) => {
    if (e.touches.length === 2) {
      e.preventDefault();
      isDragging = false;
      pinchStartDist = touchDist(e.touches[0], e.touches[1]);
      pinchStartZoom = zoom;
    } else if (e.touches.length === 1) {
      const now = Date.now();
      if (now - lastTapTime < 280) {
        e.preventDefault();
        resetView();
        lastTapTime = 0;
        return;
      }
      lastTapTime = now;
      if (zoom > 1.001) {
        isDragging = true;
        dragStartX = e.touches[0].clientX;
        dragStartY = e.touches[0].clientY;
        dragOriginPanX = panXNorm;
        dragOriginPanY = panYNorm;
      }
    }
  }, { passive: false });
  streamWrap.addEventListener("touchmove", (e) => {
    if (e.touches.length === 2 && pinchStartDist > 0) {
      e.preventDefault();
      const d = touchDist(e.touches[0], e.touches[1]);
      zoom = clamp(pinchStartZoom * (d / pinchStartDist), 1.0, 4.0);
      applyTransform(false);
    } else if (e.touches.length === 1 && isDragging) {
      e.preventDefault();
      const w = streamWrap.clientWidth || 1;
      const h = streamWrap.clientHeight || 1;
      panXNorm = dragOriginPanX + (e.touches[0].clientX - dragStartX) / w;
      panYNorm = dragOriginPanY + (e.touches[0].clientY - dragStartY) / h;
      applyTransform(false);
    }
  }, { passive: false });
  streamWrap.addEventListener("touchend", () => {
    isDragging = false;
    pinchStartDist = 0;
  });

  // Zoomed-crop PNG snapshot with CORS fallback
  document.getElementById("btn-save-crop").addEventListener("click", () => {
    const natW = streamImg.naturalWidth;
    const natH = streamImg.naturalHeight;
    if (!natW || !natH) {
      window.open(snapshotUrl, "_blank", "noopener");
      return;
    }
    try {
      const srcW = natW / zoom;
      const srcH = natH / zoom;
      const centerX = natW * (0.5 - panXNorm / zoom);
      const centerY = natH * (0.5 - panYNorm / zoom);
      const sx = clamp(centerX - srcW / 2, 0, natW - srcW);
      const sy = clamp(centerY - srcH / 2, 0, natH - srcH);

      const canvas = document.createElement("canvas");
      canvas.width = Math.round(srcW);
      canvas.height = Math.round(srcH);
      const ctx = canvas.getContext("2d");
      ctx.drawImage(streamImg, sx, sy, srcW, srcH, 0, 0, canvas.width, canvas.height);

      // Triggers SecurityError if CORS blocks canvas readback
      const dataUrl = canvas.toDataURL("image/png");
      const a = document.createElement("a");
      a.href = dataUrl;
      const slug = activeFocusKey || "view";
      a.download = `camera-crop-${slug}-${zoom.toFixed(1)}x.png`;
      document.body.appendChild(a);
      a.click();
      a.remove();
      toast(`Saved cropped snapshot (${canvas.width}×${canvas.height})`);
    } catch (_) {
      toast("Canvas blocked by CORS — opening full snapshot instead");
      window.open(snapshotUrl, "_blank", "noopener");
    }
  });

  // Controls & API
  function snapshotCurrentControls() {
    const map = {};
    for (const c of controls) {
      if (!c.read_only) map[String(c.id)] = Number(c.value);
    }
    return map;
  }

  function queueSet(id, value) {
    if (comparingSaved || peekingStock) return;
    pending[String(id)] = Number(value);
    clearTimeout(flushTimer);
    flushTimer = setTimeout(flushPending, 80);
  }

  async function flushPending() {
    const batch = { ...pending };
    for (const k of Object.keys(pending)) delete pending[k];
    if (Object.keys(batch).length === 0) return;
    await setControls(batch, false);
  }

  async function setControls(map, refreshAfter = true) {
    statusBadge.textContent = "Applying…";
    try {
      const res = await fetch("/api/set", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ controls: map }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "Failed to update controls");
      const errCount = Object.keys(data.errors || {}).length;
      statusBadge.textContent = errCount > 0 ? `Applied (${errCount} skipped)` : "Live";
      if (refreshAfter) await loadControls();
    } catch (err) {
      statusBadge.textContent = "Error";
      toast(err.message || "Update failed", true);
    }
  }

  // A/B Compare: Toggle Saved
  btnCompareSaved.addEventListener("click", async () => {
    if (peekingStock) return;
    if (!comparingSaved) {
      if (!savedControls || Object.keys(savedControls).length === 0) {
        toast("No saved boot defaults found", true);
        return;
      }
      stashedLive = snapshotCurrentControls();
      comparingSaved = true;
      btnCompareSaved.classList.add("active");
      btnCompareSaved.textContent = "Back to Live";
      compareHint.textContent = "Viewing saved boot defaults";
      await setControls(savedControls, false);
    } else {
      comparingSaved = false;
      btnCompareSaved.classList.remove("active");
      btnCompareSaved.textContent = "Compare Saved";
      compareHint.textContent = "Instant A/B check";
      if (stashedLive) {
        await setControls(stashedLive, true);
        stashedLive = null;
      }
    }
  });

  // A/B Compare: Hold to Peek Stock
  async function startPeekStock(e) {
    e.preventDefault();
    if (comparingSaved || peekingStock || !controls.length) return;
    peekingStock = true;
    stashedLive = snapshotCurrentControls();
    const defaults = {};
    for (const c of controls) {
      if (!c.read_only) defaults[String(c.id)] = Number(c.default);
    }
    btnPeekStock.classList.add("warn-active");
    compareHint.textContent = "Peeking stock defaults…";
    await setControls(defaults, false);
  }
  async function stopPeekStock() {
    if (!peekingStock) return;
    peekingStock = false;
    btnPeekStock.classList.remove("warn-active");
    compareHint.textContent = "Instant A/B check";
    if (stashedLive) {
      const restore = stashedLive;
      stashedLive = null;
      await setControls(restore, false);
    }
  }
  btnPeekStock.addEventListener("pointerdown", startPeekStock);
  btnPeekStock.addEventListener("pointerup", stopPeekStock);
  btnPeekStock.addEventListener("pointerleave", stopPeekStock);
  btnPeekStock.addEventListener("pointercancel", stopPeekStock);

  function renderPresets() {
    presetsContainer.innerHTML = "";
    const order = ["personal_best", "low_light", "auto_exposure", "stock_factory"];
    for (const key of order) {
      let label, desc, handler;
      if (key === "stock_factory") {
        label = "Stock Factory";
        desc = "Hardware default values reported by V4L2.";
        handler = resetToStock;
      } else if (presets[key]) {
        label = presets[key].label;
        desc = presets[key].description;
        handler = async () => {
          await setControls(presets[key].controls, true);
          toast(`Applied preset: ${label}`);
        };
      } else {
        continue;
      }
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = "preset";
      btn.innerHTML = `<strong>${label}</strong><small>${desc}</small>`;
      btn.addEventListener("click", handler);
      presetsContainer.appendChild(btn);
    }
  }

  function renderControls() {
    controlsList.innerHTML = "";
    if (!controls.length) {
      controlsList.innerHTML = '<div class="hint">No adjustable V4L2 controls reported.</div>';
      return;
    }
    for (const c of controls) {
      const box = document.createElement("div");
      box.className = "ctrl" + (c.inactive ? " inactive" : "");

      if (c.type === "bool") {
        const row = document.createElement("div");
        row.className = "toggle-row";
        const lbl = document.createElement("span");
        lbl.className = "ctrl-name";
        lbl.textContent = c.name;
        const cb = document.createElement("input");
        cb.type = "checkbox";
        cb.checked = Number(c.value) !== 0;
        cb.disabled = !!c.read_only;
        cb.addEventListener("change", () => setControls({ [c.id]: cb.checked ? 1 : 0 }, true));
        row.append(lbl, cb);
        box.appendChild(row);
      } else if (c.type === "menu") {
        const head = document.createElement("div");
        head.className = "ctrl-head";
        head.innerHTML = `<span class="ctrl-name">${c.name}</span><span class="ctrl-val">#${c.value}</span>`;
        const sel = document.createElement("select");
        sel.disabled = !!c.read_only;
        for (const item of (c.menu || [])) {
          const opt = document.createElement("option");
          opt.value = item.value;
          opt.textContent = `${item.label} (${item.value})`;
          if (Number(item.value) === Number(c.value)) opt.selected = true;
          sel.appendChild(opt);
        }
        sel.addEventListener("change", () => setControls({ [c.id]: Number(sel.value) }, true));
        box.append(head, sel);
      } else {
        const head = document.createElement("div");
        head.className = "ctrl-head";
        const nameEl = document.createElement("span");
        nameEl.className = "ctrl-name";
        nameEl.textContent = c.name;
        const valEl = document.createElement("span");
        valEl.className = "ctrl-val";
        valEl.textContent = String(c.value);
        head.append(nameEl, valEl);

        const row = document.createElement("div");
        row.className = "ctrl-range";
        const slider = document.createElement("input");
        slider.type = "range";
        slider.min = c.min;
        slider.max = c.max;
        slider.step = c.step || 1;
        slider.value = c.value;
        slider.disabled = !!c.read_only;
        slider.addEventListener("input", () => {
          c.value = Number(slider.value);
          valEl.textContent = slider.value;
          queueSet(c.id, slider.value);
        });
        row.appendChild(slider);

        const meta = document.createElement("div");
        meta.className = "hint";
        meta.textContent = `Range ${c.min}–${c.max} • Default ${c.default}`;
        box.append(head, row, meta);
      }
      controlsList.appendChild(box);
    }
  }

  async function loadControls() {
    try {
      const res = await fetch("/api/controls", { cache: "no-store" });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "Failed to load controls");
      controls = data.controls || [];
      presets = data.presets || {};
      savedControls = data.saved_controls || {};
      deviceBadge.textContent = data.device || "/dev/video0";
      renderPresets();
      renderControls();
      statusBadge.textContent = "Live";
    } catch (err) {
      statusBadge.textContent = "Offline";
      controlsList.innerHTML = `<div class="hint" style="color:#fca5a5;">${err.message}</div>`;
    }
  }

  async function resetToStock() {
    const defaults = {};
    for (const c of controls) {
      if (!c.read_only) defaults[String(c.id)] = Number(c.default);
    }
    await setControls(defaults, true);
    toast("Reset controls to stock factory defaults");
  }

  document.getElementById("reload-stream").addEventListener("click", () => {
    streamImg.src = `${streamUrl}&t=${Date.now()}`;
  });

  document.getElementById("btn-save").addEventListener("click", async () => {
    try {
      const res = await fetch("/api/save", { method: "POST" });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "Save failed");
      savedControls = data.controls || {};
      toast(`Saved ${data.count} controls for boot persistence`);
    } catch (err) {
      toast(err.message || "Save failed", true);
    }
  });

  document.getElementById("btn-apply-saved").addEventListener("click", async () => {
    try {
      const res = await fetch("/api/apply_saved", { method: "POST" });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "Apply saved failed");
      await loadControls();
      toast(`Applied ${Object.keys(data.applied || {}).length} saved controls`);
    } catch (err) {
      toast(err.message || "Apply saved failed", true);
    }
  });

  document.getElementById("btn-reset-stock").addEventListener("click", resetToStock);

  // Optional Elgato Key Light control panel (proxied via backend to avoid CORS)
  const klStatus = document.getElementById("kl-status");
  const klHostInput = document.getElementById("kl-host");
  const klSaveHostBtn = document.getElementById("kl-save-host");
  const klToggleBtn = document.getElementById("kl-toggle");
  const klRefreshBtn = document.getElementById("kl-refresh");
  const klControlsWrap = document.getElementById("kl-controls");
  const klPresetsWrap = document.getElementById("kl-presets");
  const klBrightness = document.getElementById("kl-brightness");
  const klBrightnessVal = document.getElementById("kl-brightness-val");
  const klKelvin = document.getElementById("kl-kelvin");
  const klKelvinVal = document.getElementById("kl-kelvin-val");
  const klMiredHint = document.getElementById("kl-mired-hint");

  let klConfigured = false;
  let klState = { on: 0, brightness: 50, temperature: 200, kelvin: 5000 };
  let klPending = {};
  let klFlushTimer = null;

  function klKelvinToMired(k) {
    const clampedK = clamp(Number(k) || 5000, 2900, 7000);
    return clamp(Math.round(1000000 / clampedK), 143, 344);
  }

  function klMiredToKelvin(m) {
    const clampedM = clamp(Number(m) || 200, 143, 344);
    return clamp(Math.round(1000000 / clampedM), 2900, 7000);
  }

  function setKlEnabled(enabled) {
    klControlsWrap.classList.toggle("disabled", !enabled);
    klPresetsWrap.classList.toggle("disabled", !enabled);
    klToggleBtn.disabled = !enabled;
  }

  function renderKeylightState(light) {
    if (!light) return;
    klState = {
      on: light.on ? 1 : 0,
      brightness: clamp(Number(light.brightness) || 50, 3, 100),
      temperature: clamp(Number(light.temperature) || 200, 143, 344),
      kelvin: clamp(Number(light.kelvin) || klMiredToKelvin(light.temperature), 2900, 7000),
    };
    klBrightness.value = klState.brightness;
    klBrightnessVal.textContent = `${klState.brightness}%`;
    klKelvin.value = Math.round(klState.kelvin / 50) * 50;
    klKelvinVal.textContent = `${klState.kelvin}K`;
    klMiredHint.textContent = `Mired: ${klState.temperature} (143–344)`;
    klToggleBtn.textContent = klState.on ? "On" : "Off";
    klToggleBtn.classList.toggle("kl-on", !!klState.on);
    klStatus.className = klState.on ? "badge ok" : "badge";
    klStatus.textContent = klState.on ? `On • ${klState.brightness}% • ${klState.kelvin}K` : "Off";
  }

  async function loadKeylight() {
    try {
      const cfgRes = await fetch("/api/keylight/config", { cache: "no-store" });
      const cfg = await cfgRes.json();
      klHostInput.value = cfg.host || "";
      klConfigured = !!cfg.configured;
      if (!klConfigured) {
        klStatus.className = "badge";
        klStatus.textContent = "Not configured";
        setKlEnabled(false);
        return;
      }
      const res = await fetch("/api/keylight", { cache: "no-store" });
      const data = await res.json();
      if (data.ok && data.light) {
        setKlEnabled(true);
        renderKeylightState(data.light);
      } else {
        setKlEnabled(false);
        klStatus.className = "badge warn";
        klStatus.textContent = "Unreachable";
      }
    } catch (_) {
      setKlEnabled(false);
      klStatus.className = "badge warn";
      klStatus.textContent = "Unreachable";
    }
  }

  async function sendKeylightUpdate(patch) {
    if (!klConfigured) return;
    try {
      const res = await fetch("/api/keylight", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(patch),
      });
      const data = await res.json();
      if (data.ok && data.light) {
        setKlEnabled(true);
        renderKeylightState(data.light);
      } else {
        klStatus.className = "badge warn";
        klStatus.textContent = data.configured === false ? "Not configured" : "Unreachable";
        toast(data.error || "Key Light unreachable", true);
      }
    } catch (_) {
      klStatus.className = "badge warn";
      klStatus.textContent = "Unreachable";
      toast("Key Light request failed", true);
    }
  }

  function queueKeylight(patch) {
    if (!klConfigured) return;
    Object.assign(klPending, patch);
    clearTimeout(klFlushTimer);
    klFlushTimer = setTimeout(() => {
      const batch = { ...klPending };
      klPending = {};
      if (Object.keys(batch).length > 0) sendKeylightUpdate(batch);
    }, 80);
  }

  klSaveHostBtn.addEventListener("click", async () => {
    try {
      const res = await fetch("/api/keylight/config", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ host: klHostInput.value.trim() }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || "Failed to save Key Light host");
      toast(data.configured ? `Saved Key Light host (${data.host})` : "Cleared Key Light host");
      await loadKeylight();
    } catch (err) {
      toast(err.message || "Invalid host", true);
    }
  });

  klHostInput.addEventListener("keydown", (e) => {
    if (e.key === "Enter") klSaveHostBtn.click();
  });

  klRefreshBtn.addEventListener("click", () => loadKeylight());

  klToggleBtn.addEventListener("click", () => {
    sendKeylightUpdate({ on: klState.on ? 0 : 1 });
  });

  klBrightness.addEventListener("input", () => {
    const val = Number(klBrightness.value);
    klBrightnessVal.textContent = `${val}%`;
    queueKeylight({ brightness: val });
  });

  klKelvin.addEventListener("input", () => {
    const k = Number(klKelvin.value);
    const mired = klKelvinToMired(k);
    klKelvinVal.textContent = `${k}K`;
    klMiredHint.textContent = `Mired: ${mired} (143–344)`;
    queueKeylight({ kelvin: k });
  });

  klPresetsWrap.querySelectorAll("[data-kl-preset]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const key = btn.getAttribute("data-kl-preset");
      sendKeylightUpdate({ preset: key });
    });
  });

  window.addEventListener("resize", () => applyTransform(false));
  renderFocusPresets();
  applyTransform(false);
  loadControls();
  loadKeylight();
})();
</script>
</body>
</html>
"""


def create_handler(
    camera: V4L2Camera,
    config_path: Path,
    stream_port: int = DEFAULT_STREAM_PORT,
    fallback_config: Path | None = BUNDLED_DEFAULTS_PATH,
    keylight_config_path: Path | None = None,
) -> type[BaseHTTPRequestHandler]:
    """Build an HTTP request handler bound to the given camera and config path."""
    rendered_html = HTML_TEMPLATE.replace("__STREAM_PORT__", str(stream_port)).encode("utf-8")
    kl_cfg_path = resolve_keylight_config_path(config_path, keylight_config_path)

    class TunerHandler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            sys.stderr.write(f"[camera-tuner] {self.address_string()} - {format % args}\n")

        def _send_json(self, code: int, payload: dict[str, Any]) -> None:
            body = json.dumps(payload).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _read_json_body(self) -> dict[str, Any]:
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length <= 0:
                return {}
            if length > 65536:
                raise ValueError("Request body too large.")
            raw = self.rfile.read(length)
            return json.loads(raw.decode("utf-8"))

        def do_GET(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            if path in ("/", "/index.html"):
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(rendered_html)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(rendered_html)
                return

            if path == "/api/health":
                self._send_json(
                    200,
                    {
                        "ok": True,
                        "device": camera.device,
                        "config_path": str(config_path),
                        "config_exists": config_path.is_file(),
                    },
                )
                return

            if path == "/api/controls":
                try:
                    controls = camera.list_controls()
                    saved, saved_from = load_saved_controls(config_path, fallback_config)
                    self._send_json(
                        200,
                        {
                            "device": camera.device,
                            "controls": controls,
                            "presets": PRESETS,
                            "saved_controls": {str(k): v for k, v in saved.items()},
                            "saved_source": str(saved_from) if saved_from else None,
                        },
                    )
                except Exception as exc:
                    self._send_json(500, {"error": str(exc)})
                return

            if path == "/api/keylight/config":
                cfg = load_keylight_config(kl_cfg_path)
                self._send_json(
                    200,
                    {
                        "ok": True,
                        "host": cfg["host"],
                        "port": cfg["port"],
                        "configured": bool(cfg["host"]),
                        "path": str(kl_cfg_path),
                    },
                )
                return

            if path == "/api/keylight":
                cfg = load_keylight_config(kl_cfg_path)
                if not cfg["host"]:
                    self._send_json(
                        200,
                        {
                            "ok": False,
                            "configured": False,
                            "reachable": False,
                            "host": "",
                            "port": cfg["port"],
                            "presets": KEYLIGHT_PRESETS,
                            "error": "Key Light host not configured.",
                        },
                    )
                    return
                try:
                    light = _keylight_request(cfg["host"], cfg["port"], method="GET")
                    self._send_json(
                        200,
                        {
                            "ok": True,
                            "configured": True,
                            "reachable": True,
                            "host": cfg["host"],
                            "port": cfg["port"],
                            "light": light,
                            "presets": KEYLIGHT_PRESETS,
                        },
                    )
                except (urllib.error.URLError, TimeoutError, OSError, ValueError, KeyError) as exc:
                    self._send_json(
                        200,
                        {
                            "ok": False,
                            "configured": True,
                            "reachable": False,
                            "host": cfg["host"],
                            "port": cfg["port"],
                            "presets": KEYLIGHT_PRESETS,
                            "error": f"Key Light unreachable: {exc}",
                        },
                    )
                return

            self._send_json(404, {"error": "Not found"})

        def do_POST(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            if path == "/api/set":
                try:
                    body = self._read_json_body()
                    values = _parse_control_dict(body)
                    if not values:
                        self._send_json(400, {"error": "No control values supplied."})
                        return
                    result = camera.set_controls(values)
                    self._send_json(200, {"ok": True, **result})
                except ValueError as exc:
                    self._send_json(400, {"error": str(exc)})
                except Exception as exc:
                    self._send_json(500, {"error": str(exc)})
                return

            if path == "/api/save":
                try:
                    controls = camera.list_controls()
                    current = {c["id"]: int(c["value"]) for c in controls if not c.get("read_only")}
                    names = {c["id"]: c["name"] for c in controls}
                    save_controls_atomic(config_path, current, names)
                    self._send_json(
                        200,
                        {
                            "ok": True,
                            "path": str(config_path),
                            "count": len(current),
                            "controls": {str(k): v for k, v in current.items()},
                        },
                    )
                except Exception as exc:
                    self._send_json(500, {"error": str(exc)})
                return

            if path == "/api/apply_saved":
                try:
                    saved, source = load_saved_controls(config_path, fallback_config)
                    if not saved:
                        self._send_json(404, {"error": f"No saved config found at {config_path}"})
                        return
                    result = camera.set_controls(saved)
                    self._send_json(200, {"ok": True, "source": str(source), **result})
                except Exception as exc:
                    self._send_json(500, {"error": str(exc)})
                return

            if path == "/api/keylight/config":
                try:
                    body = self._read_json_body()
                    if not isinstance(body, dict):
                        raise ValueError("Expected JSON object.")
                    current_cfg = load_keylight_config(kl_cfg_path)
                    raw_host = body.get("host", "")
                    raw_port = body.get("port", current_cfg["port"] or DEFAULT_KEYLIGHT_PORT)
                    saved_cfg = save_keylight_config_atomic(kl_cfg_path, raw_host, int(raw_port))
                    self._send_json(
                        200,
                        {
                            "ok": True,
                            "host": saved_cfg["host"],
                            "port": saved_cfg["port"],
                            "configured": bool(saved_cfg["host"]),
                            "path": str(kl_cfg_path),
                        },
                    )
                except (ValueError, TypeError) as exc:
                    self._send_json(400, {"error": str(exc)})
                except Exception as exc:
                    self._send_json(500, {"error": str(exc)})
                return

            if path == "/api/keylight":
                try:
                    body = self._read_json_body()
                    if not isinstance(body, dict):
                        raise ValueError("Expected JSON object.")
                    patch = _build_keylight_patch(body)
                except (ValueError, TypeError) as exc:
                    self._send_json(400, {"error": str(exc)})
                    return

                cfg = load_keylight_config(kl_cfg_path)
                if not cfg["host"]:
                    self._send_json(
                        200,
                        {
                            "ok": False,
                            "configured": False,
                            "reachable": False,
                            "error": "Key Light host not configured.",
                        },
                    )
                    return

                try:
                    light = _keylight_request(
                        cfg["host"],
                        cfg["port"],
                        method="PUT",
                        payload={"numberOfLights": 1, "lights": [patch]},
                    )
                    self._send_json(
                        200,
                        {
                            "ok": True,
                            "configured": True,
                            "reachable": True,
                            "host": cfg["host"],
                            "port": cfg["port"],
                            "light": light,
                        },
                    )
                except (urllib.error.URLError, TimeoutError, OSError, ValueError, KeyError) as exc:
                    self._send_json(
                        200,
                        {
                            "ok": False,
                            "configured": True,
                            "reachable": False,
                            "host": cfg["host"],
                            "port": cfg["port"],
                            "error": f"Key Light unreachable: {exc}",
                        },
                    )
                return

            self._send_json(404, {"error": "Not found"})

    return TunerHandler


def apply_saved_with_retry(
    camera: V4L2Camera,
    config_path: Path,
    fallback_config: Path | None = None,
    retries: int = 15,
    retry_delay: float = 1.0,
) -> int:
    """Apply saved controls once the V4L2 device becomes ready."""
    saved, source = load_saved_controls(config_path, fallback_config)
    if not saved:
        sys.stderr.write(f"[camera-tuner] No saved config at {config_path}; skipping.\n")
        return 0

    last_err: Exception | None = None
    for attempt in range(1, max(1, retries) + 1):
        try:
            if not os.path.exists(camera.device):
                raise FileNotFoundError(f"{camera.device} not ready yet")
            result = camera.set_controls(saved)
            applied = result["applied"]
            errors = result["errors"]
            sys.stdout.write(
                f"[camera-tuner] Applied {len(applied)} control(s) from {source} "
                f"(attempt {attempt}/{retries}, skipped={len(errors)}).\n"
            )
            if errors:
                for cid, msg in errors.items():
                    sys.stderr.write(f"[camera-tuner] Skipped control {cid}: {msg}\n")
            return 0 if applied else 1
        except OSError as exc:
            last_err = exc
            time.sleep(retry_delay)

    sys.stderr.write(f"[camera-tuner] Failed after {retries} attempts: {last_err}\n")
    return 1


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Live V4L2 Camera Tuner for OpenCreator")
    parser.add_argument("--host", default=DEFAULT_HOST, help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="HTTP port (default: 7188)")
    parser.add_argument("--device", default=DEFAULT_DEVICE, help="V4L2 device path (default: /dev/video0)")
    parser.add_argument("--config", default=DEFAULT_CONFIG_PATH, help="Persistent JSON config path")
    parser.add_argument("--keylight-config", default="", help="Optional Key Light JSON config path (default: next to --config)")
    parser.add_argument("--stream-port", type=int, default=DEFAULT_STREAM_PORT, help="ustreamer HTTP port (default: 8080)")
    parser.add_argument("--apply-only", action="store_true", help="Apply saved controls and exit (for boot scripts)")
    parser.add_argument("--retries", type=int, default=15, help="Retry count for --apply-only")
    parser.add_argument("--retry-delay", type=float, default=1.0, help="Seconds between retries for --apply-only")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    camera = V4L2Camera(args.device)
    config_path = Path(args.config)

    if args.apply_only:
        return apply_saved_with_retry(
            camera=camera,
            config_path=config_path,
            fallback_config=None,
            retries=args.retries,
            retry_delay=args.retry_delay,
        )

    handler = create_handler(
        camera=camera,
        config_path=config_path,
        stream_port=args.stream_port,
        fallback_config=BUNDLED_DEFAULTS_PATH,
        keylight_config_path=args.keylight_config or None,
    )
    ThreadingHTTPServer.allow_reuse_address = True
    server = ThreadingHTTPServer((args.host, args.port), handler)
    server.daemon_threads = True

    def _shutdown(_signum: int, _frame: Any) -> None:
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _shutdown)
    signal.signal(signal.SIGINT, _shutdown)

    sys.stdout.write(
        f"[camera-tuner] Listening on http://{args.host}:{args.port} "
        f"(device={args.device}, config={config_path}, stream_port={args.stream_port})\n"
    )
    sys.stdout.flush()
    try:
        server.serve_forever()
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
