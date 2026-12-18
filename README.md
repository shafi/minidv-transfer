# MiniDV Transfer — Modern Re-imagined WinDV for Windows

A native, high-DPI, dark-mode Windows application for lossless digital video transfer between DV camcorders/decks (**MiniDV, Digital8, DVCAM, DVCPRO25, DVCPRO50, HDV, and experimental MicroMV**) and a PC over **FireWire (IEEE 1394)**.

Built in pure native C++17 (DirectShow + Direct2D + DirectWrite + Win32) with zero external runtime dependencies.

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
- **Clean Filename Templates**: Fixes classic WinDV's buggy dot-naming (`{base}_{date}_{time}`, etc.) plus automatic MiniDV recording date/time file timestamping.
- **Live Preview & Low-CPU Mode**: Real-time decoded video preview with selectable 4:3 / 16:9 / Auto aspect ratio, optional deinterlacing, OSD timecode/datecode overlay, or Preview Off for minimal CPU load.
- **AV/C Deck Control**: Play, Pause, Stop, Rewind, Fast Forward, Step Back/Forward, Record, and live SMPTE timecode/status readback.

### Re-imagined WinDV & Archival Preservation Features
- **1-Click Tape Preservation Workflow**:
  1. **Pre-Flight Checks**: Verifies IEEE 1394 device connection, tape presence, writable capture folder, and free disk space.
  2. **Auto-Rewind & Signal Lock Probe**: Rewinds to start, briefly plays to establish a reliable PAL/NTSC & format signal lock, and rewinds again before starting capture.
  3. **Continuous Uninterrupted Master Capture**: Captures the entire tape into an untouched lossless preservation master, smoothly riding through blank/unrecorded tape sections without premature cutoffs, and automatically stopping at physical End-of-Tape.
  4. **Finalize & Stamp Recording Date**: Safely finalizes OpenDML AVI indices and stamps the master file's timestamp with the tape's embedded MiniDV recording date.
  5. **DVRescue-Style Error & Tape Health Analysis**: Parses every IEC 61834 / SMPTE 314M DIF block for `STA` video concealment errors, audio concealment (`0x8000`), missing blocks, blank frames, and timecode discontinuities, exporting `*_dvrescue.xml` and `*_report.json` alongside an interactive color-coded timeline.
  6. **Post-Capture Lossless Scene Splitting**: Slices the master into separate lossless scene clips (bit-for-bit copy, no re-encoding) using `REC_ST` markers, timecode jumps, and recording date/time discontinuities.
  7. **Google Photos Upload & Album Organization (Optional)**: Automatically uploads split scene clips to Google Photos via OAuth 2.0 + PKCE (`photoslibrary.appendonly`), with options to add clips to a per-tape or shared custom album, and optional FFmpeg deinterlaced MP4 transcoding preserving UTC `creation_time`.
  8. **Auto-Rewind on Completion**: Optional automatic rewind when finished.
- **Analyze & Split Existing Files**: Open any existing `.avi` or `.dv` file to inspect metadata, run DV error analysis, visualize tape health, fix file timestamps, losslessly split into scenes, or upload an existing scenes folder to Google Photos.
- **VHS / Analog USB Capture**: Dedicated **VHS Capture** tab for transferring VHS / Betamax / Hi8 tapes from a VCR through an RGB/RCA/S-Video-to-USB converter:
  - DirectShow USB video (`YUY2`, `UYVY`, `NV12`, `RGB24`, `RGB32`, `MJPEG`) + `IAMCrossbar` (Composite RCA / S-Video) + `IAMAnalogVideoDecoder` (NTSC/PAL).
  - WinMM USB stereo audio capture with live L/R dBFS VU meters and live PC speaker monitoring toggle.
  - Native **H.264/AAC MP4** (Windows Media Foundation) or **Lossless YUY2 OpenDML AVI 2.0**, Full 0–255 / Limited 16–235 YUV color range toggle, live Brightness / Contrast / Saturation adjustments (USB hardware `IAMVideoProcAmp` with software fallback), blend deinterlacing, VHS bottom head-switching overscan mask, auto-stop timer, blue-screen auto-stop, **auto-split on significant scene change** (Low/Med/High sensitivity + minimum clip length + static/blue-screen gap detection), embedded MP4 (`mvhd`/`tkhd`/`mdhd`) & AVI historical recording date stamping for Google Photos timeline accuracy, and automatic Google Photos upload of all split clips.
- **Built-in Virtual DV & VCR Simulators**: Test both FireWire DV and USB VHS workflows even without physical hardware connected.
- **Built-in MCP Server (AI Live Preview & Picture Calibration)**: Exposes a local loopback Streamable HTTP MCP service at `http://127.0.0.1:47394/mcp` (plus `/screenshot.png` and `/health`), enabling AI assistants to inspect live video PNG screenshots + luma/saturation metrics (`get_video_screenshot`, `get_app_status`, `list_vhs_devices`) and adjust VHS picture & capture settings live (`adjust_vhs_picture`, `set_vhs_settings`). Configured automatically for Antigravity via `.agents/plugins/minidv-transfer-mcp/mcp_config.json`.

### Google Photos Upload Setup
1. In [Google Cloud Console](https://console.cloud.google.com/), create a project and enable the **Photos Library API**.
2. Configure the **OAuth consent screen** (add your Google account as a Test User) and create a **Desktop app** OAuth 2.0 Client ID, then download the `client_secret_*.json` file.
3. In **MiniDV Transfer → Settings**, click **Import client_secret.json**, then **Sign in with Google** (refresh tokens are stored encrypted with Windows DPAPI).
4. Enable **Add uploaded videos to a Google Photos album** (leave Album Name as **Auto** to create/reuse an album named after each tape, or enter a shared custom album name). If `ffmpeg.exe` is in your `PATH`, scenes are automatically deinterlaced to H.264/AAC MP4 with UTC `creation_time` before upload; otherwise scene `.avi` files are uploaded directly.

## Building

Requires Visual Studio 2019 (or newer) with C++ Desktop Development tools and the Windows 10 SDK.

```powershell
.\build.ps1
```

Outputs:
- `build\MiniDVTransfer.exe` — Modern Windows desktop application
- `build\MiniDVTests.exe` — Automated unit & end-to-end verification suite

## License

Licensed under the [MIT License](LICENSE).
