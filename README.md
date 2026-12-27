# OpenCreator Live Camera Tuner (v6)

A standalone, zero-dependency **V4L2 live camera sensor tuning plugin** and optional boot-persistence hook for the **Flashforge Creator 5 Pro / OpenCreator** firmware. Tune exposure, white balance, anti-flicker, brightness, contrast, saturation, gamma, sharpness, and backlight compensation **directly on `/dev/video0` via port `7188`** while `ustreamer` is actively streaming—with zero restarts, zero external Python packages, and **zero modifications to `sep-ai`**.

> **Optional companion plugin & licensing note:** This repository is an **optional, standalone companion** to OpenCreator. It contains **no OpenCreator core code** and **no `sep-ai` code or binaries**. Because V4L2 controls adjust the raw hardware camera sensor on `/dev/video0`, Fluidd, timelapse snapshots, and any other camera consumer benefit automatically—without touching `sep-ai`.


> **Native C version:** this repository can also be installed as an OpenCreator plugin, with no Python running and no change to `30-camera.sh`: `oc-plugin install https://github.com/CosmicTroll/opencreator-camera-tuner-plugin`, page on port `8796`. See [NATIVE.md](NATIVE.md). Use one version or the other.

---

## Why This Exists

On the integrated UVC camera (`05a3:9230`, max native mode `1280x720` MJPEG @ `30 fps`), stock defaults produce:
- `50 Hz` power-line banding/flicker under `60 Hz` lighting
- Blown-out highlights and lost shroud detail from auto exposure
- Frame-rate drops (~`16 fps`) under default auto-exposure priority
- Warm/pink saturation cast and inconsistent purge-chute contrast
- No built-in UI to tune or persist raw V4L2 sensor controls across reboots

### Verified Hardware Benchmark (`05a3:9230`, `1280x720` MJPEG)

| Metric | Stock Defaults | Tuned (`60 Hz` Manual Exposure) |
| --- | --- | --- |
| Effective frame rate | ~`16 fps` (auto-exposure slowdown) | **`30 fps` locked** (focused) / ~`14 fps` (unfocused) |
| Exposure mode | Aperture Priority / Auto | **Manual (`120`)** |
| Anti-flicker | `50 Hz` | **`60 Hz` (`2`)** |
| White balance | Auto | **Auto ON (`9963788=1`)**; `4800 K` manual preset available |
| Visual clarity | Blown-out shroud, pink/purple cast | **Neutral whites, readable shroud, clean purge chute** |

---

## Hardware Testing Notes & Best Practices

- **Stay on `ustreamer` (do not revert to `mjpg_streamer`):** `ustreamer` provides `--slowdown` (`1 fps` idle to save CPU/RAM on the 228 MB board), `--tcp-nodelay`, `--drop-same-frames=30`, and `--allow-origin=*`. Writing directly to `/dev/video0` via V4L2 gives you all 13 live controls while keeping `ustreamer`'s efficiency intact.
- **Rolling-shutter / PWM LED flicker:** Dimming `[led chamber_led]` (`PB5`, `hardware_pwm: False`, `100 Hz` software PWM) causes rolling-shutter banding at shorter manual exposures (`120`). Running the chamber LED at **`1.0` (`100%` DC)** eliminates PWM flicker completely. Check your `PRINT_START` macro for legacy dimmed LED commands (e.g., `0.12`) and pair with a snap-on diffuser/baffle if foreground highlights are bright.
- **Auto WB vs. fixed `4800 K`:** Auto White Balance ON (`9963788: 1`) gives cooler, neutral whites on mixed chamber + fill lighting. Switch to fixed `4800 K` (`wb_auto=0`) in one click if printing large solid-color parts that pull Auto WB off-neutral.
- **Plug-and-play UVC upgrade note:** Because controls are queried dynamically via `VIDIOC_QUERYCTRL`, swapping the stock `05a3:9230` (720p max) module for a standard USB UVC webcam (e.g., 1080p) works out of the box—just update `--resolution` in `30-camera.sh` if upgrading.

---

## Runtime & Footprint

- **Python:** `/usr/data/python-hf/bin/python3.13` (standard library only; zero `pip` dependencies)
- **RAM / CPU:** Lightweight `ThreadingHTTPServer` launched with `nice -n 10` on port `7188`
- **Stream URL:** Embeds `http://${window.location.hostname}:8080/stream?dual_final_frames=1&advance_headers=1` automatically (no hardcoded IPs)
- **Control Method:** Direct Linux V4L2 ioctls (`VIDIOC_QUERYCTRL`, `VIDIOC_G_CTRL`, `VIDIOC_S_CTRL`, `VIDIOC_QUERYMENU`)
- **`sep-ai` Safety:** Does **not** stop, patch, wrap, or read/write `sep-ai` files or port `7180`

---

## Features & Zero-CPU Viewer Tools

All inspection tools run purely in the browser via CSS transforms and HTML5 `<canvas>` (zero extra CPU/RAM load on the printer):
- **Digital Zoom & Pan (`1.0×`–`4.0×`):** Mouse-wheel zoom, two-finger pinch zoom, clamped drag panning, double-click/double-tap reset
- **Editable Focus Presets (`localStorage`):** `Full View`, `First Layer`, `Prime Tower`, `Back-Left Corner`, and `Tool Docks`
- **Instant A/B Compare:** `Compare Saved` toggle and `Hold to Peek Stock` preview
- **Zoomed-Crop PNG Snapshot:** Downloads the currently visible `<canvas>` region (with full-frame fallback)
- **Framing Grid Overlay:** Pure-CSS rule-of-thirds grid and center crosshair
- **uStreamer v6.67 compatibility params:** Uses `/stream?dual_final_frames=1&advance_headers=1`
- **Optional Elgato Key Light Control Panel:** Proxies `http://<KEYLIGHT_IP>:9123/elgato/lights` through Python `urllib.request` with host saved atomically in local `keylight_config.json` (On/Off, Brightness `3–100%`, Color Temp `2900K–7000K` / mired `143–344`, presets: Warm / Daylight / Bright / Off). Unconfigured or unreachable lights do not affect camera controls.

---

## Tested Starting Profiles (`camera_controls.json`)

The bundled `camera_tuner/camera_controls.json` ships with the **v6 verified baseline** (`60 Hz`, Manual Exposure `120`, Auto WB ON):

| Control ID | Name | v6 Default (`camera_controls.json`) | Lower-Glare Variant (Field Guide) | Range / Options |
| --- | --- | --- | --- | --- |
| `9963776` | Brightness | `148` | `127` | `0–255` |
| `9963777` | Contrast | `33` | `33` | `0–255` |
| `9963778` | Saturation | `65` | `55` | `0–100` |
| `9963779` | Hue | `0` | `0` | `-180–180` |
| `9963788` | White Balance Temperature, Auto | `1` | `1` | `0` (Off) / `1` (On) |
| `9963792` | Gamma | `138` | `130` | `90–150` |
| `9963800` | Power Line Frequency | `2` | `2` | `0=Off, 1=50 Hz, 2=60 Hz` |
| `9963802` | White Balance Temperature | `4800` | `4800` | `2800–6500` (when Auto WB is Off) |
| `9963803` | Sharpness | `4` | `4` | `0–7` |
| `9963804` | Backlight Compensation | `1` | `1` | `0–2` |
| `10094849` | Exposure, Auto | `1` | `1` | `0=Auto, 1=Manual, 3=Aperture Priority` |
| `10094850` | Exposure (Absolute) | `120` | `120` | `10–2500` |
| `10094851` | Exposure, Auto Priority | `0` | `0` | `0` (Off) |

> **Tip:** If your enclosure runs bright external fill lighting (such as an Elgato Key Light Air) or reflective foreground parts, try the lower-glare variant (`Brightness 127`, `Saturation 55`, `Gamma 130`) in the live UI and click **Save**.

---

## Repository Structure

```text
opencreator-camera-tuner-plugin/
├── .gitignore
├── CATALOG_ENTRY.md
├── LICENSE
├── PR_DESCRIPTION.md
├── README.md
├── camera_tuner/
│   ├── camera_controls.json
│   ├── camera_tuner.py
│   └── plugin/
│       └── run.sh
├── install.sh
├── patches/
│   └── 30-camera.sh.patch
└── uninstall.sh
```

---

## Quick Install

Copy the repository folder to the printer and run:

```sh
sh install.sh
```

Then open `http://<PRINTER_IP>:7188` in your desktop or mobile browser.

- `install.sh` creates a timestamped backup of `30-camera.sh` before appending the optional boot hook.
- Pass `--force` to overwrite an existing `/usr/data/opencreator/klipper/config/camera_controls.json`.
- Apply saved defaults manually anytime:
  ```sh
  /usr/data/python-hf/bin/python3.13 /usr/data/opencreator/camera-tuner/camera_tuner.py --apply-only
  ```

### Optional Manual Boot Hook

If you prefer not to run `install.sh`'s automatic `30-camera.sh` edit, apply `patches/30-camera.sh.patch` manually. It is a safe no-op if `camera_tuner.py` or `camera_controls.json` is absent.

## Uninstall

```sh
sh uninstall.sh
```

Pass `--purge` to also delete `/usr/data/opencreator/klipper/config/camera_controls.json`.

---

## API Reference

| Method | Path | Purpose |
| --- | --- | --- |
| `GET` | `/` | Responsive dark-mode tuning UI (auto-detects host for `:8080`) |
| `GET` | `/api/health` | Health status and config path check |
| `GET` | `/api/controls` | Live V4L2 controls, ranges, defaults, presets, and saved values |
| `POST` | `/api/set` | Immediately set one or more `{id: value}` controls via `VIDIOC_S_CTRL` |
| `POST` | `/api/save` | Atomically persist current live values to `camera_controls.json` |
| `POST` | `/api/apply_saved` | Re-apply `camera_controls.json` to `/dev/video0` |
| `GET` | `/api/keylight/config` | Read configured optional Key Light host and port (`keylight_config.json`) |
| `POST` | `/api/keylight/config` | Save or clear optional Key Light host/IP atomically |
| `GET` | `/api/keylight` | Proxy live status from `http://<KEYLIGHT_IP>:9123/elgato/lights` |
| `POST` | `/api/keylight` | Update Key Light state (`on`, `brightness`, `kelvin`/`temperature`, or `preset`) |

---

## Credits & Companion Docs

- **Author:** CosmicHarbor / CosmicTroll
- **Native C plugin port:** [pappicio](https://github.com/pappicio) (PR #2)
- **Companion field guide:** `CosmicTroll/Creator-5-Pro---OpenCreator`
- **Plugin catalog target:** `unofficial` section of `FlashForge-C5-Modding-Group/plugin-catalog` (see [`CATALOG_ENTRY.md`](CATALOG_ENTRY.md))

## License

MIT License — Copyright (c) 2026 CosmicHarbor. See [`LICENSE`](LICENSE).
