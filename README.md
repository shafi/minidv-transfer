# MiniDV Transfer — Modern Re-imagined WinDV for Windows

A native, high-DPI, dark-mode Windows application for lossless digital video transfer between DV camcorders/decks (**MiniDV, Digital8, DVCAM, DVCPRO25, DVCPRO50, HDV, and experimental MicroMV**) over **FireWire (IEEE 1394)**, as well as **analog VHS / VCR capture** through **RGB / RCA / S-Video-to-USB converters**.

Built in pure native C++17 (DirectShow + Direct2D + DirectWrite + Windows Media Foundation + WIC + Win32) with zero external runtime dependencies.

**[Download Latest Release](https://github.com/shafi/minidv-transfer/releases/latest)**

![MiniDV Transfer — 1-Click Tape Preservation](docs/screenshot-dv.png)

## Features

### Classic WinDV Features (Preserved & Fixed)
- **Bidirectional Transfer**:
  - **Capture from DV**: Pulls raw 1:1 DV streams from camcorders/VCRs over IEEE 1394 with zero re-encoding.
  - **Record to DV (DV-In)**: Streams existing Type-1/Type-2 DV-AVI or raw `.dv` files back onto MiniDV/Digital8 tape with AV/C deck recording control.
- **AVI & Stream Formats**:
  - **Type-2 AVI (OpenDML 2.0, >4 GB safe)** — separate raw DV video stream + uncompressed PCM audio (2-ch or 4-ch).
  - **Type-1 AVI (OpenDML 2.0, >4 GB safe)** — interleaved DV audio/video stream.
  - **Raw `.dv`** — pure archival DIF frame stream.
  - **HDV / MicroMV `.m2t`** — MPEG-2 Transport Stream over FireWire.
- **Large RAM Ring Buffer**: Configurable in-memory frame queue (32–2048 frames) to prevent dropped frames during disk I/O spikes.
- **Scene Splitting Controls**: Configurable **Discontinuity Threshold (seconds)** (`0` = continuous master), **Max AVI Size (frames)** (defaults to `1,000,000` frames), and **Every N-th Frame** sampling.
- **Clean Filename Templates**: Fixes classic WinDV's buggy dot-naming (`{base}_{date}_{time}`, etc.) plus automatic MiniDV recording date/time file timestamping (`ICRD` + top-level `IDIT` + Windows file times).
- **Live Preview & Low-CPU Mode**: Real-time decoded video preview with selectable 4:3 / 16:9 / Auto aspect ratio, optional deinterlacing, OSD timecode/datecode overlay, or Preview Off for minimal CPU load.
- **AV/C Deck Control**: Play, Pause, Stop, Rewind, Fast Forward, Step Back/Forward, Record, and live SMPTE timecode/status readback.

### Re-imagined WinDV & Archival Preservation Features
- **1-Click Tape Preservation Workflow**:
  1. **Pre-Flight Checks**: Verifies IEEE 1394 device connection, tape presence, writable capture folder, and free disk space.
  2. **Auto-Rewind & Signal Lock Probe**: Rewinds fully to Beginning-of-Tape (with spin-up/debounce confirmation), briefly plays to establish a reliable PAL/NTSC & format signal lock, and rewinds again before starting capture.
  3. **Continuous Uninterrupted Master Capture**: Captures the entire tape into an untouched lossless preservation master, smoothly riding through blank/unrecorded tape sections without premature cutoffs, and automatically stopping at physical End-of-Tape.
  4. **Finalize & Stamp Recording Date**: Safely finalizes OpenDML AVI indices and stamps the master file's header (`ICRD` + `IDIT`) and NTFS timestamps (historical DST-accurate) with the tape's embedded MiniDV recording date.
  5. **DVRescue-Style Error & Tape Health Analysis**: Parses every IEC 61834 / SMPTE 314M DIF block for `STA` video concealment errors, audio concealment (`0x8000`), missing blocks, blank frames, and timecode discontinuities, exporting `*_dvrescue.xml` and `*_report.json` alongside an interactive color-coded timeline.
  6. **Post-Capture Lossless Scene Splitting**: Slices the master into separate lossless scene clips (bit-for-bit copy, no re-encoding) using `REC_ST` markers, timecode jumps, and recording date/time discontinuities.
  7. **Google Photos Upload & Album Organization (Optional)**: Automatically uploads split scene clips to Google Photos via OAuth 2.0 + PKCE (`photoslibrary.appendonly`), with options to add clips to a per-tape or shared custom album, and optional FFmpeg deinterlaced MP4 transcoding preserving UTC `creation_time`.
  8. **Auto-Rewind on Completion**: Optional automatic rewind when finished.
- **Analyze & Split Existing Files**: Open any existing `.avi` or `.dv` file to inspect metadata, run DV error analysis, visualize tape health, fix file timestamps, losslessly split into scenes, or upload an existing scenes folder to Google Photos.

### VHS / Analog USB Capture

![MiniDV Transfer — VHS / Analog USB Capture](docs/screenshot-vhs.png)

- **Universal USB Converter Support**: DirectShow analog video capture (`YUY2`, `UYVY`, `NV12`, `RGB24`, `RGB32`, and `MJPEG` decoder fallback) with `IAMCrossbar` (**Composite RCA / S-Video**) routing and `IAMAnalogVideoDecoder` (**Auto / NTSC / PAL**) configuration.
- **USB Stereo Audio & Speaker Monitor**: WinMM 48 kHz stereo PCM capture with live L/R dBFS VU meters and low-latency **PC Speaker Monitoring** pass-through.
- **Zero-Dependency Native Recording Formats**:
  - **MP4 (H.264 / AAC 48 kHz)** via Windows Media Foundation (`IMFSinkWriter`) with **High (10 Mbps)**, **Standard (6 Mbps)**, and **Compact (3.5 Mbps)** presets.
  - **Lossless 4:2:2 YUY2 AVI** (OpenDML 2.0, >4 GB safe) + uncompressed 48 kHz PCM audio for raw archival masters.
- **Live Picture & Color Controls**:
  - Toggle **Range: Full 0-255** vs **Range: TV 16-235** YUV-to-RGB decoding live.
  - Adjust **Brightness**, **Contrast**, **Saturation**, and **Hue** (`-50` to `+50`) directly on your USB converter's hardware **`IAMVideoProcAmp`** registers (`PICTURE CONTROLS (USB HARDWARE)`), with automatic fixed-point software fallback for converters without ProcAmp.
  - Includes **Blend Deinterlacing**, **VHS Overscan Mask** (masks bottom head-switching static and side borders), **Auto-Stop Timer** (`Manual` / `30m`–`240m`), and **15s Blue-Screen Auto-Stop**.
- **Auto-Split on Scene Change**: Real-time luma/chroma histogram + `16×12` spatial-block detector with **Low / Med / High** sensitivity, configurable **Min Clip** length (`5s`–`60s`), 2-frame anti-glitch confirmation, and blue-screen/static gap boundary splitting with seamless live MP4/AVI file rotation.
- **Google Photos Timeline Date Stamping**: Optionally enter a tape recording date (`YYYY-MM-DD` or `YYYY-MM-DD HH:MM:SS`). Finalized MP4 files have their `moov/mvhd`, `tkhd`, and `mdhd` UTC timestamps patched in-place (chronologically offset across split scenes) so clips sort onto the exact historical date in Google Photos; finished clips can upload automatically to your selected album.

### Built-in Virtual Simulators
- **Virtual DV Camcorder & Virtual VCR Simulators**: Test both FireWire DV (`MiniDV`, `DVCAM`, `DVCPRO50`, PAL/NTSC) and USB VHS (`YUY2` + multi-scene color transitions + simulated head-switching noise) workflows end-to-end without physical hardware connected.

### Built-in MCP Server (AI Live Preview & Picture Calibration)
- Runs a local loopback **Model Context Protocol (Streamable HTTP `2025-03-26`)** server inside the app at `http://127.0.0.1:47394/mcp` (toggleable in **Settings**, plus `GET /screenshot.png` and `GET /health`).
- Allows an AI assistant (such as Antigravity via `.agents/plugins/minidv-transfer-mcp/mcp_config.json`) to inspect live PNG screenshots alongside objective luma/clipping/saturation signal metrics and adjust picture settings while you watch or record:
  - `get_video_screenshot` — capture live PNG preview + signal telemetry (`avgLuma`, `p05Luma`, `p95Luma`, clipping/crush %, saturation)
  - `adjust_vhs_picture` — live-adjust `color_range`, `brightness`, `contrast`, `saturation`, `hue`, `deinterlace`, `overscan_mask`
  - `get_app_status` — inspect active tab, device info, settings, and raw hardware `IAMVideoProcAmp` min/max/default/current ranges
  - `set_vhs_settings` — configure video standard, Composite/S-Video input, scene auto-splitting, and monitoring
  - `list_vhs_devices` — enumerate connected USB video & audio capture devices

```json
{
  "mcpServers": {
    "minidv-transfer": {
      "url": "http://127.0.0.1:47394/mcp"
    }
  }
}
```

### Google Photos Upload Setup
1. In [Google Cloud Console](https://console.cloud.google.com/), create a project and enable the **Photos Library API**.
2. Configure the **OAuth consent screen** (add your Google account as a Test User) and create a **Desktop app** OAuth 2.0 Client ID, then download the `client_secret_*.json` file.
3. In **MiniDV Transfer → Settings**, click **Import client_secret.json**, then **Sign in with Google** (refresh tokens are stored encrypted with Windows DPAPI).
4. Enable **Add uploaded videos to a Google Photos album** (leave Album Name as **Auto** to create/reuse an album named after each tape, or enter a shared custom album name). For DV `.avi` files, if `ffmpeg.exe` is in your `PATH`, scenes are automatically deinterlaced to H.264/AAC MP4 with UTC `creation_time` before upload; native VHS `.mp4` captures already embed UTC `creation_time` directly.

## Building

Requires Visual Studio 2019 (or newer) with C++ Desktop Development tools and the Windows 10 SDK.

```powershell
.\build.ps1 -Configuration Release -RunTests
```

Outputs:
- `build\MiniDVTransfer.exe` — Modern Windows desktop application
- `build\MiniDVTests.exe` — Automated unit & end-to-end verification suite (7 test suites covering DV DIF parsing, OpenDML AVI, 1-Click Preservation, Google Photos OAuth/DPAPI, VHS MP4/AVI + scene splitting, and the embedded MCP server)

## License

Licensed under the [MIT License](LICENSE).
