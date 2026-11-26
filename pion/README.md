# Recappi Mini — Pion + Invar Phase 0 POC

Cross-platform desktop POC sharing UI and app state between **macOS (arm64 / Metal)** and **Windows (x64 / D3D11)** via [Pion](https://github.com/AFK-surf/pion) and [Invar](https://github.com/AFK-surf/invar), with thin per-platform native bridges for system tray, floating windows, and audio capture.

## Pinned Dependencies

Check out the following commits under `pion/deps/` (ignored by git):

- `AFK-surf/pion`: `8c1e46d10d254853366f406926347c39f5365e4d`
- `AFK-surf/invar`: `ed80d6e03ba33b895a1bf3311a3d6ab017a20486`
- `AFK-surf/pion-packages`: `8014f92596624ab01af599b03851c7d3ad1f9701`

## Build & Test

### macOS (Apple Silicon)

```bash
export PIONC=/path/to/pion/out/pionc2
export PION_QBE=/path/to/pion/out/qbe
export PION_RT_LIB=/path/to/pion/out/libpionrt.a

"$PIONC" test .
bash scripts/build-mac.sh
./out/Release/recappi-poc
```

### Windows (x64 MSVC ABI)

```powershell
powershell -ExecutionPolicy Bypass -File scripts/build-win.ps1 `
  -Configuration Release `
  -Pionc C:\path\to\pion\out\pionc_release.exe `
  -PionQbe C:\path\to\pion\out\qbe.exe `
  -Test
.\out\Release\recappi-poc.exe
```

## Verification CLI Flags

- `--smoke-audio [both|sys|mic]` — runs native audio capture for 1.2s and prints JSON packet/RMS telemetry.
- `--snap-gpu <dir> <prefix>` — captures 2x GPU renders of the floating pill (idle & recording), live caption panel, and dashboard.
- `--snap-live <dir>` — opens all 3 native windows (main, floating pill, live captions) and captures their live framebuffers (supports `RECAPPI_TEST_CLOAKED=1` on Windows).
