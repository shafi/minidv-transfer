#pragma once

#include "dv_types.h"
#include "vhs_types.h"
#include "dv_parser.h"
#include "config.h"
#include "capture_controller.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct IBaseFilter;
struct IGraphBuilder;
struct IMediaControl;

namespace dv {

class VhsMediaWriter;

class VhsCaptureController {
public:
    explicit VhsCaptureController(CaptureConfig& sharedConfig);
    ~VhsCaptureController();

    VhsCaptureController(const VhsCaptureController&) = delete;
    VhsCaptureController& operator=(const VhsCaptureController&) = delete;

    // Device discovery
    void RefreshDevices();
    std::vector<VhsVideoDevice> VideoDevices() const;
    std::vector<VhsAudioDevice> AudioDevices() const;

    bool SelectVideoDevice(const std::wstring& deviceId);
    bool SelectAudioDevice(int waveInId);
    VhsVideoDevice ActiveVideoDevice() const;
    VhsAudioDevice ActiveAudioDevice() const;

    // Live preview monitor (runs DirectShow USB video + WinMM waveIn VU/speaker monitor)
    bool StartMonitor();
    void StopMonitor();
    void RestartMonitorIfActive();

    // Recording workflow
    bool StartRecording();
    void StopRecording();
    bool IsRecording() const { return isRecording_.load(); }
    bool IsMonitoring() const { return isMonitoring_.load(); }

    // Apply live toggles (audio monitor, color range, hardware ProcAmp) immediately
    void ApplyLiveSettings();
    void ResetPictureAdjustments();

    // Thread-safe snapshots for Direct2D UI & MCP server
    CaptureConfig& Config() { return config_; }
    const CaptureConfig& Config() const { return config_; }
    VhsStats GetStatsSnapshot() const;
    VhsProcAmpSnapshot GetProcAmpSnapshot() const;
    std::vector<LogEntry> GetLogSnapshot(size_t maxEntries = 10) const;
    bool CopyLatestPreview(PreviewImage& outImg, uint64_t& inOutVersion) const;
    std::vector<std::wstring> CompletedSceneFiles() const;

private:
    struct PendingSample {
        bool isVideo = true;
        bool isBlueOrBlank = false;
        int64_t timestamp100ns = 0;
        int64_t duration100ns = 0;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> videoBgra;
        std::vector<int16_t> audioPcm;
    };

    void PushLog(const std::wstring& msg, LogEntry::Level level = LogEntry::Level::Info);
    void HandleIncomingVideoBgra(std::vector<uint8_t>&& bgraTopDown, int w, int h, const std::wstring& pixFmtName);
    void HandleIncomingAudioPcm(const int16_t* stereoSamples, size_t sampleFrames);

    // DirectShow USB video capture
    bool StartHardwareVideo();
    void StopHardwareVideo();
    void ApplyHardwareProcAmpLocked();
    void ApplyHardwareProcAmp();

    // WinMM waveIn / waveOut audio capture & speaker monitor
    bool StartHardwareAudio();
    void StopHardwareAudio();
    static void CALLBACK WaveInProc(void* hwi, UINT uMsg, DWORD_PTR dwInstance, DWORD_PTR dwParam1, DWORD_PTR dwParam2);

    // Virtual VCR Simulator
    void StartSimulator();
    void StopSimulator();
    void SimulatorLoop();

    // Writer thread & seamless scene rotation helpers
    void WriterLoop();
    std::wstring BuildVhsOutputPath(int sceneIndex, bool isMultiScene) const;
    bool OpenNextSceneWriter(int sceneIndex, int64_t clipOffsetSec, std::wstring& outPath, std::wstring& outErr);
    void FinalizeRecordingAndUpload();

    CaptureConfig& config_;

    mutable std::mutex stateMutex_;
    std::vector<VhsVideoDevice> videoDevices_;
    std::vector<VhsAudioDevice> audioDevices_;
    VhsVideoDevice activeVideo_;
    VhsAudioDevice activeAudio_;
    VhsStats stats_;
    VhsProcAmpSnapshot procAmpSnapshot_;
    std::deque<LogEntry> logs_;

    // Preview double-buffer
    mutable std::mutex previewMutex_;
    PreviewImage latestPreview_;
    uint64_t previewVersion_ = 0;

    // Recording writer queue
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<PendingSample> writeQueue_;
    std::unique_ptr<VhsMediaWriter> writer_;
    std::thread writerThread_;
    std::atomic<bool> writerStop_{ false };

    std::atomic<bool> isMonitoring_{ false };
    std::atomic<bool> isRecording_{ false };
    std::atomic<bool> cancelRecording_{ false };
    std::atomic<bool> fullRangeYuv_{ true };
    std::atomic<bool> hwBrightSupported_{ false };
    std::atomic<bool> hwContrSupported_{ false };
    std::atomic<bool> hwSatSupported_{ false };
    std::atomic<bool> hwHueSupported_{ false };

    std::chrono::steady_clock::time_point recordStartClock_{};
    int64_t lastVideoTimestamp100ns_ = 0;
    int consecutiveBlueFrames_ = 0;

    // Session state for multi-scene auto-splitting & Google Photos upload
    int activeRecWidth_ = 720;
    int activeRecHeight_ = 480;
    int activeRecFpsNum_ = 30000;
    int activeRecFpsDen_ = 1001;
    int currentSceneIndex_ = 1;
    int64_t clipStartTs100ns_ = -1;
    int64_t lastClipVideoTs100ns_ = -1;
    int64_t lastClipAudioTs100ns_ = -1;
    uint64_t sessionTotalFrames_ = 0;
    uint64_t sessionCompletedBytes_ = 0;
    DvDateTime sessionBaseManualDate_;
    std::wstring sessionFolder_;
    std::wstring sessionSafeBase_;
    std::vector<SceneSegment> recordedScenes_;
    std::vector<std::wstring> completedSceneFiles_;
    std::atomic<bool> finalizing_{ false };

    // DirectShow COM objects
    std::mutex dsMutex_;
    IBaseFilter* dsSource_ = nullptr;
    IGraphBuilder* dsGraph_ = nullptr;
    IMediaControl* dsControl_ = nullptr;
    IBaseFilter* dsSink_ = nullptr;

    // WinMM waveIn / waveOut handles (stored as void* to keep header light)
    std::mutex audioMutex_;
    void* hWaveIn_ = nullptr;
    void* hWaveOut_ = nullptr;
    std::vector<std::vector<uint8_t>> waveInBuffers_;
    std::vector<void*> waveInHeaders_;
    std::vector<std::vector<uint8_t>> waveOutBuffers_;
    std::vector<void*> waveOutHeaders_;
    size_t waveOutNextIdx_ = 0;
    std::atomic<bool> audioClosing_{ false };

    // Virtual VCR simulator
    std::atomic<bool> simStop_{ false };
    std::thread simThread_;

    // Auto-stop / post-capture watcher thread
    std::thread monitorWatcherThread_;
};

} // namespace dv
