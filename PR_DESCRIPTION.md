## Summary

Adds a lightweight, zero-dependency **Live Camera Tuner** plugin (`:7188`) and an optional, backward-compatible boot persistence hook for `/usr/data/opencreator/startup/scripts/30-camera.sh` on Flashforge Creator 5 Pro / OpenCreator hardware.

Users can adjust UVC camera controls live while `ustreamer` is actively streaming (`1280x720` MJPEG on `:8080`) with zero restarts and zero flicker, and persist their tuned values across reboots in `/usr/data/opencreator/klipper/config/camera_controls.json`. Because settings are written directly into `/dev/video0` via V4L2, **every consumer benefits simultaneously**—Fluidd, `sep_ai` (print failure AI watcher on `:7180`), and timelapse snapshots.

## Why `ustreamer` (Not `mjpg_streamer`)

This PR intentionally keeps `ustreamer` instead of reverting to `mjpg_streamer`:
- `ustreamer` supports `--slowdown` (1 fps when idle to save CPU/RAM on the 228 MB board), `--tcp-nodelay` for lower latency, `--drop-same-frames=30`, and `--allow-origin=*` for Fluidd adaptive mode.
- `mjpg_streamer` lacks slowdown, and `30-camera.sh` only retries 5 hardcoded controls via `input.json`.
- Applying V4L2 controls directly to `/dev/video0` delivers all 13 live controls while keeping `ustreamer`'s efficiency intact.

## Motivation / Problem

On the integrated USB camera (`05a3:9230`), stock V4L2 defaults cause:
1. 50 Hz flicker under 60 Hz lighting
2. Blown-out highlights and lost shroud detail under auto exposure
3. Frame-rate slowdown (~16 fps) due to auto-exposure priority
4. Pink/purple saturation cast and inconsistent purge-chute visibility
5. No live UI or persistent storage for camera controls across reboots

## Verified Live Findings & Benchmark

Tested on Flashforge Creator 5 Pro (OpenCreator firmware, 228 MB RAM, `eth0` 100 Mbps, Python 3.13 stdlib, PiKVM `ustreamer` 6.67):

- **Before (stock defaults)**: ~16 fps slowdown, blown-out highlights, 50 Hz banding, warm/pink cast
- **After (manual 60 Hz exposure `120`, Auto WB ON)**: **30 fps locked** (focused) / ~14 fps (unfocused), neutral whites, readable toolhead shroud, clean purge chute
- **Stream interruption**: Zero (direct `VIDIOC_S_CTRL` ioctls while `ustreamer` runs)
- **PWM LED rolling-shutter tip**: Dimming the stock chamber LED bar (e.g., ~40%) uses PWM that beats against the rolling shutter at short manual exposures (`120`). Running the LED at **`100%`** eliminates PWM banding completely; add a snap-on diffuser/baffle if foreground highlights are bright.
- **White Balance Auto vs. fixed `4800 K`**: Fixed `4800 K` (`wb_auto=0`) prevents drift under large solid-color prints, whereas **Auto White Balance ON (`wb_auto=1`)** produced noticeably cooler, cleaner neutral whites on the empty chamber during live testing. Boot defaults ship with `9963788: 1` (Auto WB ON), and users can toggle either mode in one click.

## Hardware Upgrade Note

Because `30-camera.sh` runs standard PiKVM `ustreamer` against `/dev/video0` and Live Camera Tuner queries V4L2 controls dynamically via `VIDIOC_QUERYCTRL`, the stock `05a3:9230` (720p max) module can be swapped for any standard USB UVC webcam (e.g., a 1080p unit). It is plug-and-play on `/dev/video0`—simply bump `--resolution=1920x1080` in `30-camera.sh` if desired and restart `ustreamer` (or reboot) after the swap.

## What Changed

- `camera_tuner/camera_tuner.py` — Stdlib-only HTTP server on `0.0.0.0:7188` with:
  - Dynamic V4L2 control enumeration (`VIDIOC_QUERYCTRL` / `VIDIOC_G_CTRL` / `VIDIOC_S_CTRL` / `VIDIOC_QUERYMENU`)
  - Dependency-safe control ordering (toggles/modes applied before manual numeric values)
  - Responsive dark-mode web UI (desktop + mobile) with auto-detected `window.location.hostname` stream URL
  - Uses `/stream?dual_final_frames=1&advance_headers=1` (fixes Safari/WebKit final-frame delay under `--drop-same-frames` and Chromium/Blink bug `#527446`)
  - Pure client-side (zero printer CPU) `1×`–`4×` digital zoom & clamped pan (wheel, pinch, drag, double-tap reset)
  - Editable `localStorage` focus presets (`Full View`, `First Layer`, `Prime Tower`, `Back-Left Corner`, `Tool Docks`)
  - Instant A/B Compare (`Compare Saved` toggle + `Hold to Peek Stock`), zoomed-crop PNG snapshot (`<canvas>` with CORS fallback), and toggleable rule-of-thirds + crosshair CSS grid
  - Quick presets (*Personal Best 60Hz 30fps*, *Low-Light / Dark PETG*, *Auto Exposure*, *Stock Factory*)
  - Atomic config save (`camera_controls.json`) and `--apply-only` CLI with retry loop for boot scripts
  - Optional Elgato Key Light control panel (configurable host saved in `keylight_config.json`, On/Off toggle, Brightness `3–100%`, Color Temp `2900K–7000K` / mired `143–344`, presets: Warm / Daylight / Bright / Off) proxied server-side via `urllib.request` (`/api/keylight`, `/api/keylight/config`)
- `camera_tuner/camera_controls.json` — Verified 60 Hz / 30 fps default values (`9963788: 1`, Auto WB ON)
- `camera_tuner/plugin/run.sh` — Standard `oc-plugin` launcher running at `nice -n 10`
- `patches/30-camera.sh.patch` — Safe no-op if the tuner script or config file is missing; preserves all existing `ustreamer` flags
- `install.sh` / `uninstall.sh` — Idempotent installer with timestamped backup of `30-camera.sh`, plus clean uninstaller

## Backward Compatibility & Safety

- Zero external dependencies (`python3.13` stdlib only)
- Does not alter any existing `ustreamer` resolution, encoder, port, or origin flags
- Boot hook in `30-camera.sh` exits silently if `camera_controls.json` is not present
- No hardcoded IP addresses, credentials, or user-specific identifiers

## Test Plan / PR Checklist

- [x] Python syntax verified (`python3 -m py_compile camera_tuner/camera_tuner.py`)
- [x] Shell syntax verified (`sh -n install.sh uninstall.sh camera_tuner/plugin/run.sh`)
- [x] JSON schema validated (`camera_tuner/camera_controls.json`)
- [x] Unit-tested HTTP endpoints (`/`, `/api/health`, `/api/controls`, `/api/set`, `/api/save`, `/api/apply_saved`) and `--apply-only` retry flow with mocked V4L2 camera
- [x] Live V4L2 ioctl constants confirmed on `05a3:9230` hardware while `ustreamer` streams
- [x] Live chamber LED 100% / PWM flicker and Auto WB comparison verified
- [ ] Maintainer review of `30-camera.sh` integration point for upstream firmware image

## Credits

Contributed by CosmicHarbor.
