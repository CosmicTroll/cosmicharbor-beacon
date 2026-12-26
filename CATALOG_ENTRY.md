# Plugin Catalog Submission Notes (`unofficial`)

Ready-to-adapt metadata for submitting **OpenCreator Live Camera Tuner (v6)** under the `unofficial` section of **`FlashForge-C5-Modding-Group/plugin-catalog`**.

> Replace `<YOUR_GITHUB_REPO_URL>` and `<COMMIT_SHA_OR_TAG>` with the live values after pushing this repo to GitHub. Check the catalog repo's exact schema file before opening your PR, as field names can evolve.

## Proposed Catalog Entry (JSON Template)

```json
{
  "id": "opencreator-camera-tuner",
  "name": "Live Camera Tuner",
  "category": "unofficial",
  "description": "Zero-dependency V4L2 live camera sensor tuning UI (port 7188) and optional boot-persistence hook for the Flashforge Creator 5 Pro / OpenCreator. Adjusts /dev/video0 directly without touching sep-ai or restarting ustreamer. Includes optional Elgato Key Light Air local HTTP proxy controls.",
  "author": "CosmicHarbor (CosmicTroll)",
  "repository": "<YOUR_GITHUB_REPO_URL>",
  "ref": "<COMMIT_SHA_OR_TAG>",
  "version": "6.0.0",
  "license": "MIT",
  "port": 7188,
  "entrypoint": "camera_tuner/plugin/run.sh",
  "install": "install.sh",
  "uninstall": "uninstall.sh",
  "dependencies": [],
  "notes": [
    "Optional companion plugin; contains zero OpenCreator core code and zero sep-ai code or binaries.",
    "Pure Python 3.13 standard library (no pip packages; safe for 228 MB MIPS32 RAM).",
    "Applies V4L2 ioctls directly to /dev/video0 while ustreamer runs.",
    "Does not modify or interfere with sep-ai (port 7180)."
  ]
}
```

## PR Submission Checklist

- [ ] Push this sanitized repository to GitHub (e.g., `https://github.com/CosmicTroll/opencreator-camera-tuner-plugin`)
- [ ] Tag release `v6.0.0` so the catalog can pin to a stable ref
- [ ] Fork `FlashForge-C5-Modding-Group/plugin-catalog`
- [ ] Add the entry under the repository's `unofficial` plugins list matching the repo's exact schema
- [ ] Note clearly in the PR description that:
  - It is an **optional** companion plugin
  - It tunes raw V4L2 hardware sensor controls on `/dev/video0` via port `7188`
  - It **does not** modify or bundle `sep-ai` or OpenCreator core files
  - It is MIT-licensed and zero-dependency (Python 3.13 stdlib only)
- [ ] Link to the companion field guide (`CosmicTroll/Creator-5-Pro---OpenCreator`) for hardware LED/lighting notes
