#pragma once

#include "dv_types.h"
#include <string>

namespace dv {

struct CaptureConfig {
    // Destination & naming (fixes classic WinDV dot-naming issues)
    std::wstring outputFolder;
    std::wstring baseFilename = L"Tape01";
    std::wstring filenameTemplate = L"{base}_{date}_{time}"; // clean default: Tape01_2005-07-18_14-30-00.avi
    bool createTapeSubfolder = true;

    // Classic WinDV settings
    ContainerFormat containerFormat = ContainerFormat::AviType2;
    int discontinuityThresholdSec = 2;     // 0 = disabled (single continuous file), >=1 = split on gap
    uint64_t maxAviFrames = 1000000;       // Default 1,000,000 frames (~11 hrs, fixes old WinDV 22,500 trap)
    int everyNthFrame = 1;                 // 1 = every frame, N = sample every N-th frame
    int ringBufferFrames = 250;            // RAM ring buffer (32..2048 frames)
    bool enableDeviceControl = true;       // AV/C transport control
    bool enableLivePreview = true;         // Toggle off for minimal CPU usage
    bool showOsdOverlay = true;            // Timecode/datecode/REC overlay on preview
    AspectOverride aspectOverride = AspectOverride::Auto;
    DeinterlaceMode deinterlace = DeinterlaceMode::Blend;

    // Re-imagined WinDV Preservation Workflow settings
    bool autoRewindBeforeCapture = true;
    bool signalLockProbeBeforeCapture = true;
    bool rideThroughBlankTape = true;       // Never cut off prematurely on blank sections
    int endOfTapeBlankTimeoutSec = 12;      // Continuous blank/no-signal seconds to confirm physical EOT
    bool applyRecordingDateTimestamp = true;// Stamp Windows file mtime with MiniDV recording date
    bool runErrorAnalysisReport = true;     // Generate DVRescue-style XML + JSON report
    bool autoSplitScenesAfterMaster = true; // Losslessly split master into individual scene clips
    bool autoRewindOnComplete = true;       // Rewind tape after capture finishes
    bool prefer4ChannelAudio = false;       // Capture all 4 channels when available (DVCPRO50 / 32kHz-4ch)

    // Google Photos upload settings (Library API photoslibrary.appendonly)
    bool uploadScenesToGooglePhotos = false;
    bool googlePhotosCreateAlbum = true;
    std::wstring googlePhotosAlbumName;     // Empty = auto-use tape/folder name; non-empty = shared album
    bool googlePhotosTranscodeMp4 = true;   // Auto-uses FFmpeg if available; falls back to AVI upload
    std::wstring googleClientId;
    std::wstring googleClientSecret;
    std::wstring ffmpegPath;                // Optional override; auto-searches PATH when empty

    // Record-to-DV (PC -> Camcorder) settings
    std::wstring recordSourceFile;
    int recordLeadInSeconds = 2;

    // Analyze & Split existing file
    std::wstring analyzeSourceFile;

    // VHS / Analog USB Capture settings
    std::wstring vhsTapeName = L"VHS_Tape01";
    std::wstring vhsManualDate;             // Optional YYYY-MM-DD
    int vhsOutputFormat = 0;                // 0 = MP4 H.264/AAC, 1 = Lossless YUY2 AVI
    int vhsVideoStandard = 1;               // 0 = Auto, 1 = NTSC 720x480, 2 = PAL 720x576
    int vhsInputType = 0;                   // 0 = Composite (RCA), 1 = S-Video
    int vhsQualityPreset = 1;               // 0 = High 10Mbps, 1 = Standard 6Mbps, 2 = Compact 3.5Mbps
    int vhsAutoStopMinutes = 0;             // 0 = Manual, 30, 60, 120, 180, 240
    bool vhsDeinterlace = true;
    bool vhsOverscanMask = true;            // Masks bottom VHS head-switching static & side borders
    bool vhsMonitorAudio = true;            // Play VCR audio through PC speakers while monitoring/capturing
    bool vhsAutoStopBlueScreen = false;
    bool vhsUploadToGooglePhotos = false;
    bool vhsAutoSplitScenes = false;        // Auto-split into clips on significant scene change
    int vhsSceneSensitivity = 1;            // 0 = Low, 1 = Medium, 2 = High
    int vhsSceneMinSeconds = 10;            // Minimum clip duration before allowing another split
    int vhsColorRange = 0;                  // 0 = Full 0-255 (USB dongles), 1 = Limited TV 16-235
    int vhsBrightness = 0;                  // -50 .. +50
    int vhsContrast = 0;                    // -50 .. +50
    int vhsSaturation = 0;                  // -50 .. +50
    int vhsHue = 0;                         // -50 .. +50

    // Embedded MCP Server (Streamable HTTP on loopback for AI preview/calibration)
    bool enableMcpServer = true;
    int mcpServerPort = 47394;

    // Simulator settings (for testing without physical camcorder)
    bool simulatorPal = false; // false = NTSC, true = PAL
    TapeFormat simulatorFormat = TapeFormat::DV_SP;
    int simulatorDurationSec = 18; // fast end-to-end demo tape with 3 scenes + blank gap + simulated dropout

    // Persistence helpers
    static std::wstring DefaultConfigPath();
    static std::wstring DefaultCaptureFolder();
    bool Load(const std::wstring& path);
    bool Save(const std::wstring& path) const;

    // Clean filename formatter
    std::wstring FormatOutputFilename(
        const DvDateTime& dt,
        int clipIndex,
        bool isMaster,
        ContainerFormat fmt) const;
};

} // namespace dv
