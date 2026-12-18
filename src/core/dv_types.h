#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <ctime>
#include <cstdio>
#include <cmath>
#include <windows.h>

namespace dv {

constexpr size_t kDifBlockSize = 80;
constexpr size_t kDifBlocksPerSequence = 150;
constexpr size_t kDifSequenceBytes = kDifBlockSize * kDifBlocksPerSequence; // 12,000 bytes
constexpr size_t kNtscDvFrameBytes = 10 * kDifSequenceBytes;              // 120,000 bytes
constexpr size_t kPalDvFrameBytes = 12 * kDifSequenceBytes;               // 144,000 bytes
constexpr size_t kNtscDvcpro50FrameBytes = 20 * kDifSequenceBytes;        // 240,000 bytes
constexpr size_t kPalDvcpro50FrameBytes = 24 * kDifSequenceBytes;         // 288,000 bytes

enum class VideoStandard {
    Unknown = 0,
    NTSC_525_60,
    PAL_625_50
};

enum class TapeFormat {
    Unknown = 0,
    DV_SP,
    DV_LP,
    DVCAM,
    DVCPRO25,
    DVCPRO50,
    Digital8,
    HDV_1080i,
    HDV_720p,
    MicroMV
};

enum class AspectRatio {
    Unknown = 0,
    Ratio_4_3,
    Ratio_16_9
};

enum class ContainerFormat {
    AviType2 = 0, // Separate DV video + uncompressed PCM audio (most compatible)
    AviType1,     // Interleaved DV stream (classic WinDV Type-1)
    RawDv,        // Raw concatenated DIF frames (.dv)
    Mpeg2Ts       // Raw MPEG-2 Transport Stream (.m2t for HDV / MicroMV)
};

enum class CaptureMode {
    OneClickPreservation = 0,
    ClassicCapture,
    RecordToDv,
    AnalyzeAndSplit,
    VhsCapture
};

enum class TransportMode {
    Unknown = 0,
    Stopped,
    Playing,
    Paused,
    FastForward,
    Rewind,
    Recording,
    NoTape,
    EndOfTape
};

enum class AspectOverride {
    Auto = 0,
    Force_4_3,
    Force_16_9
};

enum class DeinterlaceMode {
    Off = 0,
    Blend,
    BobTopField
};

enum class OneClickStage {
    Idle = 0,
    PreFlightChecks,
    RewindingToStart,
    SignalLockProbe,
    RewindingAfterProbe,
    CapturingMaster,
    FinalizingFile,
    AnalyzingTapeHealth,
    SplittingScenes,
    UploadingGooglePhotos,
    RewindingOnFinish,
    Completed,
    Failed,
    Cancelled
};

struct DvTimecode {
    bool valid = false;
    int hours = 0;
    int minutes = 0;
    int seconds = 0;
    int frames = 0;
    bool dropFrame = false;

    std::string ToString() const {
        if (!valid) return "--:--:--:--";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d%c%02d",
            hours, minutes, seconds, dropFrame ? ';' : ':', frames);
        return buf;
    }

    int64_t ToFrameNumber(int nominalFps) const {
        if (!valid) return -1;
        return ((static_cast<int64_t>(hours) * 3600 + minutes * 60 + seconds) * nominalFps) + frames;
    }
};

struct DvDateTime {
    bool valid = false;
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

    std::string ToDisplayString() const {
        if (!valid) return "----/--/-- --:--:--";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
            year, month, day, hour, minute, second);
        return buf;
    }

    std::string ToFilenameDate() const {
        if (!valid) return "0000-00-00";
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
        return buf;
    }

    std::string ToFilenameTime() const {
        if (!valid) return "00-00-00";
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%02d-%02d-%02d", hour, minute, second);
        return buf;
    }

    int64_t ToEpochSeconds() const {
        if (!valid) return -1;
        std::tm t{};
        t.tm_year = year - 1900;
        t.tm_mon = month - 1;
        t.tm_mday = day;
        t.tm_hour = hour;
        t.tm_min = minute;
        t.tm_sec = second;
        t.tm_isdst = -1;
        return static_cast<int64_t>(_mkgmtime(&t));
    }

    int64_t DiffSeconds(const DvDateTime& other) const {
        if (!valid || !other.valid) return 0;
        return std::llabs(ToEpochSeconds() - other.ToEpochSeconds());
    }

    bool ToFileTime(FILETIME& outFt) const {
        if (!valid || year < 1980 || year > 2099) return false;
        SYSTEMTIME st{};
        st.wYear = static_cast<WORD>(year);
        st.wMonth = static_cast<WORD>(month);
        st.wDay = static_cast<WORD>(day);
        st.wHour = static_cast<WORD>(hour);
        st.wMinute = static_cast<WORD>(minute);
        st.wSecond = static_cast<WORD>(second);
        SYSTEMTIME utcSt{};
        if (!TzSpecificLocalTimeToSystemTime(nullptr, &st, &utcSt)) return false;
        return SystemTimeToFileTime(&utcSt, &outFt) != FALSE;
    }
};

struct DvAudioInfo {
    bool valid = false;
    int sampleRate = 48000;
    int bitDepth = 16;
    int channels = 2; // 2 or 4 (e.g., 32kHz 12-bit 4-ch or DVCPRO50 48kHz 16-bit 4-ch)
    bool locked = true;
    int samplesPerFrame = 1600;
};

struct DvFrameMetadata {
    uint64_t frameIndex = 0;
    size_t byteSize = 0;
    VideoStandard standard = VideoStandard::Unknown;
    TapeFormat format = TapeFormat::Unknown;
    AspectRatio aspect = AspectRatio::Ratio_4_3;
    bool interlaced = true;
    bool recStart = false;   // Hardware REC_ST scene start flag from VAUX 0x61
    bool isBlank = false;    // Unrecorded / zero / blank tape section
    bool isMpeg2Ts = false;  // True for HDV / MicroMV transport stream packets

    DvTimecode timecode;
    DvDateTime recDateTime;
    DvAudioInfo audio;

    // DVRescue-style per-frame error counters
    int totalVideoBlocks = 0;
    int concealedVideoBlocks = 0; // Video DIF blocks with STA != 0
    int audioErrorSamples = 0;    // Audio samples with 0x8000 concealment code
    int missingDifBlocks = 0;     // Corrupted/invalid DIF headers
    bool timecodeBreak = false;
    bool dateTimeDiscontinuity = false;

    // Live audio levels in dBFS (-60.0 to 0.0)
    float peakDb[4] = { -60.0f, -60.0f, -60.0f, -60.0f };

    bool HasErrors() const {
        return concealedVideoBlocks > 0 || audioErrorSamples > 0 || missingDifBlocks > 0;
    }

    double FrameRate() const {
        return (standard == VideoStandard::PAL_625_50) ? 25.0 : (30000.0 / 1001.0);
    }

    int NominalFps() const {
        return (standard == VideoStandard::PAL_625_50) ? 25 : 30;
    }

    int Width() const { return 720; }
    int Height() const { return (standard == VideoStandard::PAL_625_50) ? 576 : 480; }
};

struct SceneSegment {
    int sceneIndex = 0;
    uint64_t startFrame = 0;
    uint64_t endFrame = 0; // inclusive
    DvTimecode startTimecode;
    DvTimecode endTimecode;
    DvDateTime recDateTime;
    std::string splitReason;
    std::wstring outputPath;
    uint64_t errorFrames = 0;
    uint64_t blankFrames = 0;

    uint64_t FrameCount() const {
        return (endFrame >= startFrame) ? (endFrame - startFrame + 1) : 0;
    }
};

struct ErrorEvent {
    uint64_t frameIndex = 0;
    DvTimecode timecode;
    DvDateTime recDateTime;
    int concealedBlocks = 0;
    int audioErrors = 0;
    std::string description;
};

struct TimelineBucket {
    uint64_t startFrame = 0;
    uint64_t endFrame = 0;
    int totalFrames = 0;
    int errorFrames = 0;
    int blankFrames = 0;
    int concealedBlocks = 0;
    bool hasSceneCut = false;
};

struct TapeHealthReport {
    std::wstring sourceFile;
    VideoStandard standard = VideoStandard::Unknown;
    TapeFormat format = TapeFormat::Unknown;
    uint64_t totalFrames = 0;
    uint64_t cleanFrames = 0;
    uint64_t errorFrames = 0;
    uint64_t blankFrames = 0;
    uint64_t totalConcealedBlocks = 0;
    uint64_t totalAudioErrors = 0;
    uint64_t timecodeBreaks = 0;
    double durationSeconds = 0.0;
    double healthScore = 100.0;
    DvDateTime earliestDateTime;
    std::vector<SceneSegment> scenes;
    std::vector<ErrorEvent> errorEvents;
    std::vector<TimelineBucket> timeline;
};

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
    std::wstring friendlySubtitle;
    bool isSimulator = false;
    bool supportsAvcControl = false;
    bool supportsDvIn = false;
    bool isHdvCapable = false;
};

struct PreFlightItem {
    std::wstring label;
    std::wstring detail;
    enum class Status { Pending, Pass, Warn, Fail } status = Status::Pending;
};

struct CaptureStats {
    bool isRunning = false;
    CaptureMode activeMode = CaptureMode::OneClickPreservation;
    OneClickStage stage = OneClickStage::Idle;
    std::wstring stageMessage;

    uint64_t capturedFrames = 0;
    uint64_t droppedFrames = 0;
    uint64_t errorFrames = 0;
    uint64_t blankFrames = 0;
    uint64_t totalConcealedBlocks = 0;
    uint64_t totalAudioErrors = 0;
    uint64_t bytesWritten = 0;
    uint64_t scenesDetected = 0;
    uint64_t filesCreated = 0;

    int bufferUsedFrames = 0;
    int bufferCapacityFrames = 250;
    double dataRateMBps = 0.0;
    double elapsedSeconds = 0.0;
    double freeDiskSpaceGB = 0.0;
    double progressRatio = 0.0; // 0..1 for Record-to-DV / Splitting / Analysis

    TransportMode transport = TransportMode::Stopped;
    DvFrameMetadata latestFrame;
    std::wstring activeOutputFile;
    std::wstring lastError;
};

inline const char* VideoStandardName(VideoStandard s) {
    switch (s) {
    case VideoStandard::NTSC_525_60: return "NTSC 525/60 (29.97 fps)";
    case VideoStandard::PAL_625_50:  return "PAL 625/50 (25.00 fps)";
    default: return "Detecting...";
    }
}

inline const char* TapeFormatName(TapeFormat f) {
    switch (f) {
    case TapeFormat::DV_SP:     return "DV (SP)";
    case TapeFormat::DV_LP:     return "DV (LP)";
    case TapeFormat::DVCAM:     return "DVCAM";
    case TapeFormat::DVCPRO25:  return "DVCPRO25";
    case TapeFormat::DVCPRO50:  return "DVCPRO50 (4-ch)";
    case TapeFormat::Digital8:  return "Digital8";
    case TapeFormat::HDV_1080i: return "HDV 1080i";
    case TapeFormat::HDV_720p:  return "HDV 720p";
    case TapeFormat::MicroMV:   return "MicroMV (Exp)";
    default: return "Auto / Unknown";
    }
}

inline const char* ContainerFormatName(ContainerFormat c) {
    switch (c) {
    case ContainerFormat::AviType2: return "Type-2 AVI (OpenDML)";
    case ContainerFormat::AviType1: return "Type-1 AVI (OpenDML)";
    case ContainerFormat::RawDv:    return "Raw DV Stream (.dv)";
    case ContainerFormat::Mpeg2Ts:  return "HDV / MPEG-2 TS (.m2t)";
    default: return "Type-2 AVI";
    }
}

inline const char* TransportModeName(TransportMode t) {
    switch (t) {
    case TransportMode::Stopped:     return "STOPPED";
    case TransportMode::Playing:     return "PLAY";
    case TransportMode::Paused:      return "PAUSED";
    case TransportMode::FastForward: return "FAST FWD";
    case TransportMode::Rewind:      return "REWIND";
    case TransportMode::Recording:   return "RECORDING";
    case TransportMode::NoTape:      return "NO TAPE";
    case TransportMode::EndOfTape:   return "END OF TAPE";
    default: return "STANDBY";
    }
}

inline const char* OneClickStageName(OneClickStage st) {
    switch (st) {
    case OneClickStage::Idle:                return "Ready";
    case OneClickStage::PreFlightChecks:     return "1/8 Pre-flight checks";
    case OneClickStage::RewindingToStart:    return "2/8 Rewinding tape to start";
    case OneClickStage::SignalLockProbe:     return "3/8 Establishing PAL/NTSC signal lock";
    case OneClickStage::RewindingAfterProbe: return "4/8 Rewinding to start of tape";
    case OneClickStage::CapturingMaster:     return "5/8 Capturing preservation master";
    case OneClickStage::FinalizingFile:      return "6/8 Finalizing AVI & stamping date";
    case OneClickStage::AnalyzingTapeHealth:   return "7/8 Running DV error analysis";
    case OneClickStage::SplittingScenes:       return "8/8 Splitting lossless scenes";
    case OneClickStage::UploadingGooglePhotos: return "Uploading scenes to Google Photos";
    case OneClickStage::RewindingOnFinish:     return "Rewinding tape on completion";
    case OneClickStage::Completed:           return "Preservation complete";
    case OneClickStage::Failed:              return "Failed";
    case OneClickStage::Cancelled:           return "Cancelled";
    default: return "Ready";
    }
}

} // namespace dv
