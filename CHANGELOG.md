# Changelog

## v0.3.1 (Hotfix Bundle — Draft for Review)

- **Mobile CSS fix (`web/index.html`)**: Keeps `<header>` above sticky preview/controls (`position: relative; z-index: 3; background: var(--bg)`), tightens mobile header padding/spacing below `640px`, and constrains `.ctl label` overflow so the Brightness label cannot overlap the "OC Camera Tuner" header on narrow viewports.
- **Stream reliability fix (`web/index.html`, `web/embed.html`)**: Added `visibilitychange` and `pageshow` handlers to cleanly drop dead MJPEG sockets when backgrounded and recreate the live stream when returning to the tab or app (including bfcache restores).
- **`src/util.c` `Content-Length` hardening**: Builds on PR #5's HTTP/1.1 `Content-Length` early-exit loop by clamping `r->len` to the declared `Content-Length` (preventing trailing bytes beyond the declared body) and trimming tabs as well as spaces on `Content-Type`.
- **Version & build/CI notes (`src/main.c`, `opencreator-plugin.json`)**: Bumped reported version from `0.2.0` to `0.3.1`. Note: `.github/workflows/build.yml` checks that `scripts/oc-camera-tuner` matches the SHA-256 recorded in `NATIVE.md`; rebuild `scripts/oc-camera-tuner` with `make zig` (or the Ingenic toolchain) and update `NATIVE.md` before merging to `main`.
- **PR #8 verification**: Confirmed PR #8 in `CosmicTroll/opencreator-camera-tuner-plugin` (`0.3.0 screen: default 90° CW rotation and rotate toggle`) was already merged into `main` as `b7b2f35` on 2026-12-28 (along with PRs #9–#12), so no rebase/fold is required here.
- **USB `bcdDevice` firmware detection (`src/camera.h`, `src/camera.c`, `src/main.c`, `web/index.html`)**: Scans `/sys/bus/usb/devices/*/idVendor == 05a3` and reads `bcdDevice` (e.g. stock `1226` vs. patched `1268`), exposing `firmware` in `GET /api/state`, displaying an `FW` badge in the header, and showing a warning banner when `1268` is detected (since V4L2 presets differ between `1226` and `1268`).
- **Experimental UVC Extension Unit 4 (XU4) live ISP registers (`src/camera.h`, `src/camera.c`, `src/main.c`, `web/index.html`)**:
  - Adds `UVCIOC_CTRL_QUERY` support on `/dev/video0` using XU unit `4` (selector `2` = little-endian register address, selector `3` = read/write value). No firmware flashing; changes are volatile.
  - Exposes safe allowlisted knobs behind a collapsed **Advanced / Experimental** section (read-only by default until explicitly unlocked): shadow offsets R/G/B (`0x2132`, `0x2136`, `0x213A` — **hard-capped at `<= 3`**, since `4+` amplifies into purple edges), medium-edge sharpening (`0x2185`, `0..255`, stock `1226` ref `48 / 0x30`), and strong-edge sharpening (`0x2186`, `0..255`, stock `1226` ref `64 / 0x40`).
  - Explicitly blocks documented dead-end registers (`0x2130`, `0x2134`, `0x2138` color gains overwritten by ISP; `0x2108` black level turns blacks red) server-side with HTTP `403`.
  - Allowlists dark-end Gamma LUT points **`0x2160–0x2165`** (`0..255`, stock `1226`: `[10, 21, 42, 62, 82, 100]` / `[0x0A, 0x15, 0x2A, 0x3E, 0x52, 0x64]`; lifted: `[18, 34, 56, 76, 92, 106]` / `[0x12, 0x22, 0x38, 0x4C, 0x5C, 0x6A]`). Upper curve `0x2166–0x216F` is left untouched at stock so the bright left deck does not clip.
  - Includes a one-click **Unicorn 0.0% / 0.0%** preset (`0x2132=1, 0x2136=-1 [raw 0xFF/255], 0x213A=3, 0x2185=56, 0x2186=126, 0x2160..0x2165=[18,34,56,76,92,106]`), a **Clean edge preset (`0x2185=56, 0x2186=126`)**, and a stock `1226` **Factory ref 1226** reset (`0,0,0,48,64,10,21,42,62,82,100`).
  - Intentionally excludes `0x2187–0x218B` (tested doubled `[0x04,0x08,0x10,0x20,0x40]` vs. stock `[0x02,0x04,0x08,0x10,0x20]` with minimal visual difference).
  - **Verified on live Creator 5 Pro hardware (`05a3:9230`, `bcdDevice=1226`)**:
    - XU4 selector lengths: `sel 1=1, 2=2, 3=1, 4=2, 5=2, 6=1, 7=1, 8=1`.
    - V4L2 Sharpness formula on stock `1226`: each step subtracts `15` (`0x0F`) from all six curve points `0x2181..0x2186` (clamping at `0`). `Sharpness 2` = `[04, 08, 10, 20, 30, 40]`; `Sharpness 0` = `[00, 00, 00, 02, 12, 22]`.
    - Verified clean-edge recipe (smooth gray walls, sharp GT2 belts/PEI/docks, `Burnt 0.1–0.3%` / `Black 0.0%`): **V4L2 Sharpness = `0`**, **XU4 `0x2185 = 56 (0x38)`**, **XU4 `0x2186 = 126 (0x7E)`**.
    - Verified **Unicorn 0.0% / 0.0%** recipe (exact readback confirmed): V4L2 (`60 Hz`, Manual Exp `83`, Auto Priority off, WB Manual `4800 K`, Brightness `135`, Contrast `30`, Saturation `80`, Hue `0`, Gamma `135`, Sharpness `0`, Backlight Comp `1`) + XU4 (`0x2132=1`, `0x2136=-1 [0xFF/255]`, `0x213A=3`, `0x2185=56`, `0x2186=126`, `0x2160–0x2165=[18, 34, 56, 76, 92, 106]`) → **`Burnt 0.0% / Black 0.0%`**.

### Credits

- XU4 live ISP register protocol, safe/dead-end register findings, and `bcdDevice` firmware detection (`1226` vs. `1268`) documented by **Cartrigger / FlashForge-C5-Modding-Group** (`opencreator-fs` commit `9411426`).
