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
