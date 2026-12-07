#pragma once

#include "dv_types.h"
#include "config.h"
#include "dv_backend.h"
#include "dv_analyzer.h"
#include "avi_writer.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dv {

struct LogEntry {
    std::wstring timestamp;
    std::wstring message;
    enum class Level { Info, Success, Warn, Error } level = Level::Info;
};

class CaptureController {
public:
    CaptureController();
    ~CaptureController();

    // Device discovery & connection
    std::vector<DeviceInfo> RefreshDevices();
    bool SelectDevice(const std::wstring& deviceId);
    DeviceInfo ActiveDevice() const;
    bool IsDeviceConnected() const;

    // Configuration
    CaptureConfig& Config() { return config_; }
    const CaptureConfig& Config() const { return config_; }
    void ApplySimulatorSettings();

    // Live AV/C Deck transport controls
    bool DeckPlay();
    bool DeckPause();
    bool DeckStop();
    bool DeckRewind();
    bool DeckFastForward();
    bool DeckStep(int delta);
    DeckStatus PollDeckStatus();

    // Start/stop idle live preview monitor (when user plays tape without capturing)
    bool EnsureMonitorRunning();
    void StopMonitor();

    // Pre-flight check snapshot (updates checklist shown in 1-Click panel)
    std::vector<PreFlightItem> RunPreFlightChecks();

    // The 4 transfer / archival workflows:
    bool StartOneClickPreservation();
    bool StartClassicCapture();
    bool StartRecordToDv(const std::wstring& sourceFile);
    bool StartAnalyzeExistingFile(const std::wstring& sourceFile, bool alsoSplitScenes);

    // Gracefully stop/cancel any running workflow
    void StopActiveWorkflow();
    bool IsBusy() const { return workflowRunning_.load(); }

    // Google Photos integration
    bool IsGooglePhotosSignedIn() const;
    bool IsGooglePhotosAuthBusy() const { return googleAuthBusy_.load(); }
    bool ImportGoogleClientSecrets(const std::wstring& jsonPath);
    bool StartGooglePhotosSignIn();
    void SignOutGooglePhotos();
    bool StartUploadScenesToGooglePhotos(const std::wstring& folderOrEmpty);

    // Thread-safe snapshots for the 60fps Direct2D UI
    CaptureStats GetStatsSnapshot() const;
    TapeHealthReport GetLatestReportSnapshot() const;
    std::vector<TimelineBucket> GetLiveTimelineSnapshot(int maxBuckets = 240) const;
    std::vector<PreFlightItem> GetPreFlightSnapshot() const;
    std::vector<LogEntry> GetLogSnapshot(size_t maxEntries = 80) const;
    bool CopyLatestPreview(PreviewImage& outImg, uint64_t& inOutVersion) const;

private:
    struct QueuedFrame {
        std::vector<uint8_t> rawData;
        bool isMpeg2Ts = false;
        DvFrameMetadata meta;
        ExtractedPcmAudio pcm;
    };

    void PushLog(const std::wstring& msg, LogEntry::Level level = LogEntry::Level::Info);
    void SetStage(OneClickStage st, const std::wstring& msg);

    // Incoming raw frame callback from DirectShow / Simulator
    void OnIncomingRawFrame(const uint8_t* data, size_t size, bool isMpeg2Ts);
    void OnDirectShowPreviewFrame(const PreviewImage& img);

    // Dedicated RAM ring-buffer disk writer thread
    void DiskWriterLoop(bool singleMasterMode, const std::wstring& sessionFolder);
    void EnqueueFrameForWriter(QueuedFrame&& qf);
    void FlushAndStopWriter();

    // Worker entry points
    void OneClickWorker();
    void ClassicCaptureWorker();
    void RecordToDvWorker(std::wstring sourceFile);
    void AnalyzeFileWorker(std::wstring sourceFile, bool alsoSplitScenes);
    void UploadGooglePhotosWorker(std::wstring folderOrEmpty);

    CaptureConfig config_;
    std::unique_ptr<IDvDeviceBackend> backend_;

    mutable std::mutex stateMutex_;
    CaptureStats stats_;
    TapeHealthReport latestReport_;
    std::vector<PreFlightItem> preflight_;
    std::deque<LogEntry> logs_;
    DvAnalyzer liveAnalyzer_;

    // Preview image double-buffer
    mutable std::mutex previewMutex_;
    PreviewImage latestPreview_;
    uint64_t previewVersion_ = 0;
    std::atomic<bool> usingDirectShowPreview_{ false };

    // RAM Ring Buffer queue (classic WinDV anti-drop protection!)
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<QueuedFrame> ringQueue_;
    std::atomic<bool> writerAccepting_{ false };
    std::atomic<bool> writerStop_{ false };
    std::thread writerThread_;

    // Capture session state
    std::atomic<bool> workflowRunning_{ false };
    std::atomic<bool> cancelRequested_{ false };
    std::atomic<bool> signalProbeActive_{ false };
    std::atomic<bool> signalLocked_{ false };
    VideoStandard lockedStandard_ = VideoStandard::Unknown;
    TapeFormat lockedFormat_ = TapeFormat::Unknown;
    int lockedAudioRate_ = 48000;
    int lockedAudioCh_ = 2;

    std::atomic<uint64_t> incomingFrameCounter_{ 0 };
    std::atomic<uint64_t> consecutiveBlankFrames_{ 0 };
    std::atomic<uint64_t> framesSinceLastSignal_{ 0 };
    std::wstring currentMasterFilePath_;
    std::wstring currentSessionFolder_;

    std::thread workflowThread_;
    std::atomic<bool> googleAuthBusy_{ false };
    std::atomic<bool> googleAuthCancel_{ false };
    std::thread googleAuthThread_;
};

} // namespace dv
