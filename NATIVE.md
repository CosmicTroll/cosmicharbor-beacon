# OC Camera Tuner (native C version)

OpenCreator plugin for the **Flashforge Creator 5 / 5 Pro (SoC)**: adjust the printer camera live, while the
stream is running. Exposure, white balance, anti-flicker, brightness, contrast, gamma and every other control
the camera offers. **Native C**, one small static binary: no Python running, no restart of the stream.

## Install

On the Creator, over SSH:

```sh
oc-plugin install https://github.com/CosmicTroll/opencreator-camera-tuner-plugin
```

Then open `http://<printer IP>:8796/` (also in the Mainsail menu). Update with `oc-plugin update oc-camera-tuner`,
remove with `oc-plugin remove oc-camera-tuner`.

The camera is not changed until you do it from the page.

## Features

- **Live controls**: read from the camera itself, so other USB cameras show their own.
- **Profiles**: save as many as you like (light PLA, black PETG...), apply, export and import them as JSON.
- **Written again when needed**: the camera forgets its settings when it loses power. The active profile is
  written at boot and every time the camera is reconnected.
- **Light meter**: histogram, burnt and black areas in percent, and what to change.
- **Hold to compare** with the saved profile, a mark on each value that differs from it, reset of a single value.
- **Anti-flicker help**: 50 or 60 Hz, with the exposure times that stay free of bands.
- Starting points: fixed and sharp, dark parts, all automatic, factory values.
- **Saved views**: first layer, prime tower, tool docks, or your own, saved on the printer.
- **Elgato Key Light** (optional): on/off, brightness and colour of the Wi-Fi lamp, by its IP.
- Hold to see the factory values too. Zoom, grid, photo of the whole picture or of the zoomed area.
- Page in Italian and English (Auto).

First thing to check: **mains frequency, 50 Hz in Europe, 60 Hz in the USA**.

If you use a print failure detector, set the camera before the print: a big change of light can change its result.

## From a script

```sh
curl -H 'Content-Type: application/json' -d '{"name": "black PETG"}' http://127.0.0.1:8796/api/profile/apply
```

## Files

- Settings and profiles: `/usr/data/opencreator/oc_camera_tuner_data/config.json` (kept when you remove the plugin)
- Log: `/tmp/oc-camera-tuner.log`

No system file is changed: `30-camera.sh` stays as it is.

## Build

The binary is included in `scripts/`: build it only if you change the C sources in `src/`. The web page
(`web/index.html`) needs no build. Two ways, both make `scripts/oc-camera-tuner`: a static binary that needs nothing else on
the printer. With Zig (musl) it is about 200 KB, with the Ingenic toolchain (glibc) about 710 KB.

The included one is built from the sources of this repository with the **Ingenic toolchain r6.0.0** (GCC 12.1, static glibc):
729264 bytes. To check that the file on the printer or in your copy is the same one:

```sh
sha256sum scripts/oc-camera-tuner
# 9c970bc2fb295fdfb28e269d4c66a5dc5dffa14e4448d7fa64ad6355cf74a1a5
```

### With the Ingenic toolchain (used for the included binary)

```sh
make clean && make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-
```

Ingenic downloads (public account of the manufacturer):

- Toolchain: `ftp://ingenic_public:BFdg2f9B12@ftp.ingenic.com.cn/Ingenic-MIPS-Toolchain/releases/ingenic-mips-toolchain-r6.0.0`
- Buildroot: `ftp://ingenic_public:BFdg2f9B12@ftp.ingenic.com.cn/DevSupport/buildroot/00_buildroot-2020.02.x_dl-20221222`

Buildroot is not needed for this plugin: it is here for those who want to build other software for the Creator.

### With Zig

No toolchain to download: [Zig](https://ziglang.org) is also a C cross compiler and brings its own libc (musl).
On any PC with Linux, Python 3 and `make`:

```sh
pip install ziglang==0.17.1      # on newer systems add --break-system-packages, or use a venv
make clean && make zig
```

What it does, in one command:

```sh
python3 -m ziglang cc -target mipsel-linux-musleabihf -mcpu=mips32r2+nan2008+fp64 \
    -Os -std=gnu99 -static -s -Wl,--gc-sections -ffunction-sections -fdata-sections -pthread \
    -o scripts/oc-camera-tuner src/*.c -lm
```

- `mipsel-linux-musleabihf`: MIPS little endian, hardware floating point.
- `mips32r2+nan2008+fp64`: what the Ingenic X2600E of the Creator needs. **Without `nan2008` the stock kernel
  refuses the binary.**
- `-static`: nothing else to install on the printer.

### Check the result

It must say `nan2008` and `mips32r2`:

```sh
readelf -h scripts/oc-camera-tuner | grep Flags      # 0x70001405, noreorder, cpic, nan2008, o32, mips32r2
```

Try it on the PC, without the printer (`sudo apt install qemu-user-static`):

```sh
qemu-mipsel-static scripts/oc-camera-tuner --data-dir /tmp/tuner --port 8796
```

### On GitHub

`.github/workflows/build.yml` runs on every push and pull request: it checks that the SHA-256 above is the one of the
included binary, builds the sources with Zig, and starts both binaries with qemu. The Zig build is an artifact of the run;
nothing is committed. If you change the binary, update its SHA-256 here too.

## Credits

Idea, starting values and views: CosmicHarbor, author of Live Camera Tuner. C version: pappicio.
Use one version or the other: both write to the same camera.

MIT License, see [LICENSE](LICENSE).
