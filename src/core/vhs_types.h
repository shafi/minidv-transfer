#pragma once

#include <cstdint>
#include <string>

namespace dv {

enum class VhsOutputFormat {
    Mp4H264 = 0,       // H.264 + AAC MP4 via Windows Media Foundation (Recommended)
    AviYuy2Lossless    // Lossless 4:2:2 YUY2 + 48kHz PCM OpenDML AVI 2.0
};

enum class VhsInputType {
    CompositeRca = 0,
    SVideo
};

enum class VhsQualityPreset {
    High10Mbps = 0,
    Standard6Mbps,
    Compact3_5Mbps
};

struct VhsVideoDevice {
    std::wstring id;
    std::wstring name;
    std::wstring subtitle;
    bool isSimulator = false;
};

struct VhsAudioDevice {
    int waveInId = -1; // >=0 for real WinMM waveIn device, -2 for simulator
    std::wstring name;
    bool isSimulator = false;
};

struct VhsProcAmpInfo {
    bool supported = false;
    long minVal = 0;
    long maxVal = 0;
    long stepVal = 1;
    long defaultVal = 0;
    long currentVal = 0;
};

struct VhsProcAmpSnapshot {
    VhsProcAmpInfo brightness;
    VhsProcAmpInfo contrast;
    VhsProcAmpInfo saturation;
    VhsProcAmpInfo hue;
};

struct VhsStats {
    bool isRunning = false;
    bool isMonitoring = false;
    bool signalLocked = false;
    bool blueScreenDetected = false;
    int width = 720;
    int height = 480;
    double fps = 29.97;
    std::wstring pixelFormat = L"YUY2";
    uint64_t capturedFrames = 0;
    uint64_t droppedFrames = 0;
    uint64_t bytesWritten = 0;
    double elapsedSeconds = 0.0;
    int autoStopRemainingSec = -1; // -1 = manual / off
    float peakDb[2] = { -60.0f, -60.0f };
    double freeDiskSpaceGB = 0.0;
    double progressRatio = 0.0;
    int scenesCreated = 0;
    float lastSceneChangeScore = 0.0f;
    bool hwProcAmpAvailable = false;
    std::wstring activeOutputFile;
    std::wstring statusMessage;
    std::wstring lastError;
};

} // namespace dv
