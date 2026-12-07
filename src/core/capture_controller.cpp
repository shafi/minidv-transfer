#include "capture_controller.h"
#include "dv_parser.h"
#include "avi_reader.h"
#include "scene_splitter.h"
#include "dv_simulator.h"
#include "google_photos.h"
#include <algorithm>
#include <chrono>
#include <cstdio>

namespace dv {

namespace {

std::wstring CurrentClockString() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

bool TestFolderWritable(const std::wstring& folder) {
    if (!EnsureDirectoryExists(folder)) return false;
    std::wstring probe = folder + L"\\.minidv_write_test.tmp";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

} // namespace

CaptureController::CaptureController() {
    config_.outputFolder = CaptureConfig::DefaultCaptureFolder();
    config_.Load(CaptureConfig::DefaultConfigPath());
}

CaptureController::~CaptureController() {
    googleAuthCancel_.store(true);
    if (googleAuthThread_.joinable()) googleAuthThread_.join();
    StopActiveWorkflow();
    StopMonitor();
    config_.Save(CaptureConfig::DefaultConfigPath());
}

void CaptureController::PushLog(const std::wstring& msg, LogEntry::Level level) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    logs_.push_back({ CurrentClockString(), msg, level });
    while (logs_.size() > 250) logs_.pop_front();
}

void CaptureController::SetStage(OneClickStage st, const std::wstring& msg) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    stats_.stage = st;
    stats_.stageMessage = msg;
}

std::vector<DeviceInfo> CaptureController::RefreshDevices() {
    return EnumerateAllDvDevices();
}

bool CaptureController::SelectDevice(const std::wstring& deviceId) {
    StopActiveWorkflow();
    StopMonitor();

    backend_ = CreateDvBackend(deviceId);
    if (!backend_ || !backend_->Connect(deviceId)) {
        std::wstring err = backend_ ? backend_->LastError() : L"Unable to initialize backend.";
        PushLog(L"Device connection failed: " + err, LogEntry::Level::Error);
        return false;
    }

    ApplySimulatorSettings();
    PushLog(L"Connected to " + backend_->ActiveDevice().name, LogEntry::Level::Success);
    EnsureMonitorRunning();
    RunPreFlightChecks();
    return true;
}

void CaptureController::ApplySimulatorSettings() {
    if (!backend_) return;
    if (auto* sim = dynamic_cast<DvSimulatorBackend*>(backend_.get())) {
        sim->ConfigureTape(config_.simulatorPal, config_.simulatorFormat, config_.simulatorDurationSec);
    }
}

DeviceInfo CaptureController::ActiveDevice() const {
    if (!backend_) return {};
    return backend_->ActiveDevice();
}

bool CaptureController::IsDeviceConnected() const {
    return backend_ && backend_->IsConnected();
}

bool CaptureController::EnsureMonitorRunning() {
    if (!backend_ || !backend_->IsConnected()) return false;
    if (backend_->IsStreaming()) return true;

    usingDirectShowPreview_.store(false);
    auto rawCb = [this](const uint8_t* data, size_t size, bool isMpeg2Ts) {
        this->OnIncomingRawFrame(data, size, isMpeg2Ts);
    };
    IDvDeviceBackend::PreviewFrameCallback prevCb;
    if (config_.enableLivePreview) {
        prevCb = [this](const PreviewImage& img) {
            this->OnDirectShowPreviewFrame(img);
        };
    }
    return backend_->StartCaptureStream(rawCb, prevCb);
}

void CaptureController::StopMonitor() {
    if (backend_ && backend_->IsStreaming()) {
        backend_->StopCaptureStream();
    }
}

bool CaptureController::DeckPlay() {
    if (!backend_ || !config_.enableDeviceControl) return false;
    EnsureMonitorRunning();
    bool ok = backend_->SendTransportCommand(TransportMode::Playing);
    if (ok) PushLog(L"Deck: PLAY", LogEntry::Level::Info);
    return ok;
}

bool CaptureController::DeckPause() {
    if (!backend_ || !config_.enableDeviceControl) return false;
    bool ok = backend_->SendTransportCommand(TransportMode::Paused);
    if (ok) PushLog(L"Deck: PAUSE", LogEntry::Level::Info);
    return ok;
}

bool CaptureController::DeckStop() {
    if (!backend_ || !config_.enableDeviceControl) return false;
    bool ok = backend_->SendTransportCommand(TransportMode::Stopped);
    if (ok) PushLog(L"Deck: STOP", LogEntry::Level::Info);
    return ok;
}

bool CaptureController::DeckRewind() {
    if (!backend_ || !config_.enableDeviceControl) return false;
    EnsureMonitorRunning();
    bool ok = backend_->SendTransportCommand(TransportMode::Rewind);
    if (ok) PushLog(L"Deck: REWIND", LogEntry::Level::Info);
    return ok;
}

bool CaptureController::DeckFastForward() {
    if (!backend_ || !config_.enableDeviceControl) return false;
    EnsureMonitorRunning();
    bool ok = backend_->SendTransportCommand(TransportMode::FastForward);
    if (ok) PushLog(L"Deck: FAST FORWARD", LogEntry::Level::Info);
    return ok;
}

bool CaptureController::DeckStep(int delta) {
    if (!backend_ || !config_.enableDeviceControl) return false;
    return backend_->StepFrame(delta);
}

DeckStatus CaptureController::PollDeckStatus() {
    DeckStatus ds{};
    if (backend_ && backend_->IsConnected()) {
        ds = backend_->QueryDeckStatus();
    }
    std::lock_guard<std::mutex> lk(stateMutex_);
    stats_.transport = ds.mode;
    stats_.freeDiskSpaceGB = GetFreeDiskSpaceGB(config_.outputFolder);
    return ds;
}

std::vector<PreFlightItem> CaptureController::RunPreFlightChecks() {
    std::vector<PreFlightItem> items;

    // 1. Device status
    {
        PreFlightItem it;
        it.label = L"IEEE 1394 DV Device";
        if (IsDeviceConnected()) {
            it.status = PreFlightItem::Status::Pass;
            it.detail = backend_->ActiveDevice().name;
        } else {
            it.status = PreFlightItem::Status::Fail;
            it.detail = L"No FireWire DV/HDV device connected";
        }
        items.push_back(std::move(it));
    }

    // 2. Tape & AV/C control
    {
        PreFlightItem it;
        it.label = L"Tape & AV/C Deck Status";
        if (IsDeviceConnected()) {
            DeckStatus ds = backend_->QueryDeckStatus();
            if (ds.tapePresent) {
                it.status = PreFlightItem::Status::Pass;
                it.detail = L"Cassette loaded (" + Utf8ToWideLocal(TransportModeName(ds.mode)) + L")";
            } else {
                it.status = PreFlightItem::Status::Fail;
                it.detail = L"No tape detected in camcorder/deck";
            }
        } else {
            it.status = PreFlightItem::Status::Fail;
            it.detail = L"Connect device first";
        }
        items.push_back(std::move(it));
    }

    // 3. Output folder writable
    {
        PreFlightItem it;
        it.label = L"Capture Destination";
        if (TestFolderWritable(config_.outputFolder)) {
            it.status = PreFlightItem::Status::Pass;
            it.detail = config_.outputFolder;
        } else {
            it.status = PreFlightItem::Status::Fail;
            it.detail = L"Folder is not writable: " + config_.outputFolder;
        }
        items.push_back(std::move(it));
    }

    // 4. Free disk space (MiniDV = ~13 GB/hr, DVCPRO50 = ~26 GB/hr)
    {
        PreFlightItem it;
        it.label = L"Available Disk Space";
        double freeGB = GetFreeDiskSpaceGB(config_.outputFolder);
        wchar_t buf[64];
        swprintf_s(buf, L"%.1f GB free (~%.1f hrs DV capacity)", freeGB, freeGB / 13.0);
        it.detail = buf;
        if (freeGB >= 15.0) {
            it.status = PreFlightItem::Status::Pass;
        } else if (freeGB >= 0.5) {
            it.status = PreFlightItem::Status::Warn;
            it.detail += L" — <15 GB (short tapes only)";
        } else {
            it.status = PreFlightItem::Status::Fail;
            it.detail += L" — Critically low!";
        }
        items.push_back(std::move(it));
    }

    // 5. Container & Preservation Pipeline
    {
        PreFlightItem it;
        it.label = L"Archive Pipeline";
        it.status = PreFlightItem::Status::Pass;
        std::wstring d = Utf8ToWideLocal(ContainerFormatName(config_.containerFormat));
        if (config_.autoSplitScenesAfterMaster) d += L" + Lossless Scene Split";
        if (config_.runErrorAnalysisReport) d += L" + DVRescue Report";
        if (config_.uploadScenesToGooglePhotos) {
            if (IsGooglePhotosSignedIn() && !config_.googleClientId.empty()) {
                d += L" + Google Photos";
            } else {
                it.status = PreFlightItem::Status::Warn;
                d += L" + Google Photos (Sign in via Settings!)";
            }
        }
        it.detail = d;
        items.push_back(std::move(it));
    }

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        preflight_ = items;
    }
    return items;
}

void CaptureController::OnDirectShowPreviewFrame(const PreviewImage& img) {
    usingDirectShowPreview_.store(true);
    if (!config_.enableLivePreview) return;
    std::lock_guard<std::mutex> lk(previewMutex_);
    latestPreview_ = img;
    previewVersion_++;
}

void CaptureController::OnIncomingRawFrame(const uint8_t* data, size_t size, bool isMpeg2Ts) {
    if (!data || size == 0) return;

    uint64_t idx = incomingFrameCounter_.fetch_add(1);
    DvFrameMetadata meta = DvParser::ParseFrame(data, size, idx);
    if (isMpeg2Ts) meta.isMpeg2Ts = true;

    ExtractedPcmAudio pcm;
    if (!meta.isMpeg2Ts) {
        pcm = DvParser::ExtractPcmAudio(data, size, meta, config_.prefer4ChannelAudio);
        meta.audioErrorSamples = pcm.errorSampleCount;
        for (int c = 0; c < 4; ++c) meta.peakDb[c] = pcm.peakDb[c];
    }

    if (meta.isBlank) {
        consecutiveBlankFrames_.fetch_add(1);
    } else {
        consecutiveBlankFrames_.store(0);
    }
    framesSinceLastSignal_.store(0);

    // Signal lock detection during pre-capture probe
    if (signalProbeActive_.load() && !meta.isBlank && meta.standard != VideoStandard::Unknown) {
        lockedStandard_ = meta.standard;
        lockedFormat_ = meta.format;
        if (meta.audio.valid) {
            lockedAudioRate_ = meta.audio.sampleRate;
            lockedAudioCh_ = (config_.prefer4ChannelAudio && meta.audio.channels >= 4) ? 4 : 2;
        }
        signalLocked_.store(true);
    }

    // Update live stats & software fallback preview
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.latestFrame = meta;
    }

    if (config_.enableLivePreview && !usingDirectShowPreview_.load()) {
        // Throttle software preview slightly on very high-speed bursts (still 25-30fps normal)
        PreviewImage img = DvParser::DecodePreviewBgra(data, size, meta, config_.deinterlace);
        std::lock_guard<std::mutex> lk(previewMutex_);
        latestPreview_ = std::move(img);
        previewVersion_++;
    }

    // If actively capturing, push frame into RAM Ring Buffer (classic WinDV every-N-th-frame honored!)
    if (writerAccepting_.load()) {
        int nth = std::max(1, config_.everyNthFrame);
        if (nth == 1 || (idx % static_cast<uint64_t>(nth)) == 0) {
            QueuedFrame qf;
            qf.rawData.assign(data, data + size);
            qf.isMpeg2Ts = meta.isMpeg2Ts;
            qf.meta = meta;
            qf.pcm = std::move(pcm);
            EnqueueFrameForWriter(std::move(qf));
        }
    }
}

void CaptureController::EnqueueFrameForWriter(QueuedFrame&& qf) {
    std::lock_guard<std::mutex> lk(queueMutex_);
    int cap = std::clamp(config_.ringBufferFrames, 32, 2048);
    if (static_cast<int>(ringQueue_.size()) >= cap) {
        // Ring buffer overflow — count dropped frame instead of stalling FireWire thread
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.droppedFrames++;
        return;
    }
    ringQueue_.push_back(std::move(qf));
    {
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.bufferUsedFrames = static_cast<int>(ringQueue_.size());
        stats_.bufferCapacityFrames = cap;
    }
    queueCv_.notify_one();
}

void CaptureController::FlushAndStopWriter() {
    writerAccepting_.store(false);
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        writerStop_.store(true);
    }
    queueCv_.notify_all();
    if (writerThread_.joinable()) {
        writerThread_.join();
    }
}

void CaptureController::DiskWriterLoop(bool singleMasterMode, const std::wstring& sessionFolder) {
    DvMediaWriter writer;
    uint64_t framesInCurrentFile = 0;
    int clipIndex = 1;
    DvDateTime currentFileDate{};
    DvDateTime tapeEarliestDate{};

    auto startTime = std::chrono::steady_clock::now();
    uint64_t totalCaptured = 0;
    uint64_t totalBytesWritten = 0;

    auto openNextFile = [&](const DvFrameMetadata& m) -> bool {
        if (writer.IsOpen()) {
            writer.Close(config_.applyRecordingDateTimestamp, currentFileDate);
        }
        ContainerFormat fmt = m.isMpeg2Ts ? ContainerFormat::Mpeg2Ts : config_.containerFormat;
        int audioRate = m.audio.valid ? m.audio.sampleRate : lockedAudioRate_;
        int audioCh = (config_.prefer4ChannelAudio && m.audio.channels >= 4) ? 4 : 2;
        VideoStandard stdUse = (m.standard != VideoStandard::Unknown) ? m.standard : lockedStandard_;
        if (stdUse == VideoStandard::Unknown) stdUse = VideoStandard::NTSC_525_60;
        TapeFormat tfUse = (m.format != TapeFormat::Unknown) ? m.format : lockedFormat_;

        std::wstring fname = config_.FormatOutputFilename(m.recDateTime, clipIndex, singleMasterMode, fmt);
        std::wstring fullPath = sessionFolder + L"\\" + fname;

        if (!writer.Open(fullPath, fmt, stdUse, tfUse, audioRate, audioCh, m.recDateTime)) {
            PushLog(L"Failed to open output file: " + fullPath, LogEntry::Level::Error);
            return false;
        }
        framesInCurrentFile = 0;
        currentFileDate = m.recDateTime;
        if (singleMasterMode) currentMasterFilePath_ = fullPath;

        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.activeOutputFile = fullPath;
            stats_.filesCreated++;
        }
        PushLog(L"Writing -> " + fname, LogEntry::Level::Info);
        clipIndex++;
        return true;
    };

    while (true) {
        QueuedFrame qf;
        {
            std::unique_lock<std::mutex> lk(queueMutex_);
            queueCv_.wait(lk, [&]() { return !ringQueue_.empty() || writerStop_.load(); });
            if (ringQueue_.empty() && writerStop_.load()) break;
            qf = std::move(ringQueue_.front());
            ringQueue_.pop_front();
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.bufferUsedFrames = static_cast<int>(ringQueue_.size());
        }

        // Re-index frame sequentially within the capture session
        qf.meta.frameIndex = totalCaptured;
        bool sceneBoundary = false;
        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            sceneBoundary = liveAnalyzer_.ProcessFrame(qf.meta);
            stats_.scenesDetected = liveAnalyzer_.SceneCount();
            stats_.errorFrames = liveAnalyzer_.ErrorFrames();
            stats_.blankFrames = liveAnalyzer_.BlankFrames();
            stats_.totalConcealedBlocks += qf.meta.concealedVideoBlocks;
            stats_.totalAudioErrors += qf.meta.audioErrorSamples;
        }

        if (qf.meta.recDateTime.valid) {
            if (!currentFileDate.valid) currentFileDate = qf.meta.recDateTime;
            if (!tapeEarliestDate.valid || qf.meta.recDateTime.ToEpochSeconds() < tapeEarliestDate.ToEpochSeconds()) {
                tapeEarliestDate = qf.meta.recDateTime;
            }
        }

        // Classic WinDV mode: split live on discontinuity threshold OR Max AVI size in frames
        bool needSplit = false;
        if (!writer.IsOpen()) {
            needSplit = true;
        } else if (!singleMasterMode) {
            if (config_.discontinuityThresholdSec > 0 && sceneBoundary && framesInCurrentFile > 0) {
                needSplit = true;
            }
            if (config_.maxAviFrames > 0 && framesInCurrentFile >= config_.maxAviFrames) {
                needSplit = true;
            }
        }

        if (needSplit) {
            if (!openNextFile(qf.meta)) break;
        }

        bool ok = false;
        if (qf.isMpeg2Ts) {
            ok = writer.WriteRawBytes(qf.rawData.data(), qf.rawData.size());
        } else {
            ok = writer.WriteDvFrame(qf.rawData.data(), qf.rawData.size(), &qf.pcm);
        }

        if (!ok) {
            PushLog(L"Disk write error! Stopping capture to protect archive.", LogEntry::Level::Error);
            cancelRequested_.store(true);
            break;
        }

        totalCaptured++;
        framesInCurrentFile++;
        totalBytesWritten += qf.rawData.size() +
            (config_.containerFormat == ContainerFormat::AviType2 && !qf.isMpeg2Ts
                ? qf.pcm.samples.size() * sizeof(int16_t) : 0);

        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - startTime).count();

        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.capturedFrames = totalCaptured;
            stats_.bytesWritten = totalBytesWritten;
            stats_.elapsedSeconds = elapsed;
            stats_.dataRateMBps = (elapsed > 0.1) ? (static_cast<double>(totalBytesWritten) / (1024.0 * 1024.0) / elapsed) : 0.0;
            if (backend_) {
                uint64_t hwDrop = backend_->HardwareDroppedFrames();
                if (hwDrop > stats_.droppedFrames) stats_.droppedFrames = hwDrop;
            }
        }
    }

    if (writer.IsOpen()) {
        DvDateTime stampDate = singleMasterMode ? tapeEarliestDate : currentFileDate;
        writer.Close(config_.applyRecordingDateTimestamp, stampDate);
    }
}

bool CaptureController::StartOneClickPreservation() {
    if (workflowRunning_.load()) return false;
    if (!IsDeviceConnected()) {
        PushLog(L"Connect a FireWire DV camcorder or Virtual Simulator first.", LogEntry::Level::Error);
        return false;
    }

    if (workflowThread_.joinable()) workflowThread_.join();
    cancelRequested_.store(false);
    workflowRunning_.store(true);
    ApplySimulatorSettings();

    workflowThread_ = std::thread(&CaptureController::OneClickWorker, this);
    return true;
}

void CaptureController::OneClickWorker() {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_ = CaptureStats{};
        stats_.isRunning = true;
        stats_.activeMode = CaptureMode::OneClickPreservation;
        stats_.bufferCapacityFrames = config_.ringBufferFrames;
        liveAnalyzer_.Reset(config_.discontinuityThresholdSec > 0 ? config_.discontinuityThresholdSec : 2);
        latestReport_ = TapeHealthReport{};
    }
    currentMasterFilePath_.clear();

    // 1. Pre-flight checks
    SetStage(OneClickStage::PreFlightChecks, L"Verifying FireWire device, tape, folder, and disk space...");
    PushLog(L"=== Starting 1-Click Automated Tape Preservation ===", LogEntry::Level::Info);
    auto checks = RunPreFlightChecks();
    for (const auto& c : checks) {
        if (c.status == PreFlightItem::Status::Fail) {
            PushLog(L"Pre-flight failed: " + c.label + L" — " + c.detail, LogEntry::Level::Error);
            SetStage(OneClickStage::Failed, L"Pre-flight failed: " + c.detail);
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.isRunning = false;
            stats_.lastError = c.detail;
            workflowRunning_.store(false);
            return;
        }
    }

    // Prepare session folder
    currentSessionFolder_ = config_.outputFolder;
    if (config_.createTapeSubfolder) {
        currentSessionFolder_ += L"\\" + config_.baseFilename;
    }
    EnsureDirectoryExists(currentSessionFolder_);
    EnsureMonitorRunning();

    auto waitRewindComplete = [&](OneClickStage st, const std::wstring& msg) {
        SetStage(st, msg);
        PushLog(msg, LogEntry::Level::Info);
        const bool isSim = backend_->ActiveDevice().isSimulator;

        if (isSim) {
            backend_->SendTransportCommand(TransportMode::Rewind);
            auto startWait = std::chrono::steady_clock::now();
            while (!cancelRequested_.load()) {
                DeckStatus ds = backend_->QueryDeckStatus();
                if (ds.atBeginningOfTape || ds.mode == TransportMode::Stopped) break;
                if (std::chrono::duration<double>(std::chrono::steady_clock::now() - startWait).count() > 240.0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            backend_->SendTransportCommand(TransportMode::Stopped);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            return;
        }

        // Real hardware IEEE 1394 deck:
        // 1. Stop cleanly first (especially after Play/Probe) so the deck engages full-speed rewind.
        backend_->SendTransportCommand(TransportMode::Stopped);
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        backend_->SendTransportCommand(TransportMode::Rewind);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        auto startWait = std::chrono::steady_clock::now();
        bool sawRewinding = false;
        bool retriedRewind = false;
        int consecutiveStopped = 0;
        int lastPrintedSec = -1;

        while (!cancelRequested_.load()) {
            DeckStatus ds = backend_->QueryDeckStatus();
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startWait).count();

            int elSec = static_cast<int>(elapsed);
            if (elSec != lastPrintedSec) {
                lastPrintedSec = elSec;
                wchar_t elBuf[160];
                swprintf_s(elBuf, L"%ls (%02d:%02d)...", msg.c_str(), elSec / 60, elSec % 60);
                SetStage(st, elBuf);
            }

            if (ds.mode == TransportMode::Rewind) {
                sawRewinding = true;
                consecutiveStopped = 0;
            } else if (ds.mode == TransportMode::Stopped) {
                consecutiveStopped++;
                if (sawRewinding) {
                    if (consecutiveStopped >= 4) {
                        PushLog(L"Rewind reached physical beginning of tape (BOT).", LogEntry::Level::Success);
                        break;
                    }
                } else {
                    if (elapsed >= 1.2 && !retriedRewind) {
                        backend_->SendTransportCommand(TransportMode::Rewind);
                        retriedRewind = true;
                        consecutiveStopped = 0;
                    } else if (elapsed >= 3.5 && consecutiveStopped >= 5) {
                        PushLog(L"Tape already at beginning (BOT).", LogEntry::Level::Info);
                        break;
                    }
                }
            }
            // Unknown / transient busy states: keep waiting without incrementing consecutiveStopped

            if (elapsed > 360.0) {
                PushLog(L"Rewind safety timeout (360s) reached.", LogEntry::Level::Warn);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        backend_->SendTransportCommand(TransportMode::Stopped);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
    };

    // 2. Rewind tape to start
    if (config_.autoRewindBeforeCapture && config_.enableDeviceControl && !cancelRequested_.load()) {
        waitRewindComplete(OneClickStage::RewindingToStart, L"Rewinding tape to beginning (BOT)...");
    }

    // 3. Signal lock probe (play briefly to lock PAL/NTSC & DV/DVCAM/DVCPRO/HDV)
    lockedStandard_ = VideoStandard::Unknown;
    lockedFormat_ = TapeFormat::Unknown;
    lockedAudioRate_ = 48000;
    lockedAudioCh_ = 2;

    if (config_.signalLockProbeBeforeCapture && !cancelRequested_.load()) {
        SetStage(OneClickStage::SignalLockProbe, L"Playing briefly to establish PAL/NTSC signal lock...");
        PushLog(L"Probing tape for reliable PAL/NTSC & format signal lock...", LogEntry::Level::Info);
        signalLocked_.store(false);
        signalProbeActive_.store(true);
        if (config_.enableDeviceControl) backend_->SendTransportCommand(TransportMode::Playing);

        auto probeStart = std::chrono::steady_clock::now();
        while (!cancelRequested_.load()) {
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - probeStart).count();
            if (signalLocked_.load() && sec >= 1.2) break;
            if (sec >= 4.0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        signalProbeActive_.store(false);
        if (config_.enableDeviceControl) backend_->SendTransportCommand(TransportMode::Stopped);

        if (signalLocked_.load()) {
            PushLog(L"Signal locked: " + Utf8ToWideLocal(VideoStandardName(lockedStandard_)) +
                    L" / " + Utf8ToWideLocal(TapeFormatName(lockedFormat_)), LogEntry::Level::Success);
        } else {
            PushLog(L"Signal probe saw blank leader — will auto-lock when recorded footage starts.", LogEntry::Level::Warn);
        }

        // 4. Rewind again to BOT before starting capture graph
        if (config_.autoRewindBeforeCapture && config_.enableDeviceControl && !cancelRequested_.load()) {
            waitRewindComplete(OneClickStage::RewindingAfterProbe, L"Rewinding back to start of tape for clean capture...");
        }
    }

    if (cancelRequested_.load()) {
        SetStage(OneClickStage::Cancelled, L"Preservation cancelled by user.");
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        workflowRunning_.store(false);
        return;
    }

    // 5. Continuous Master Capture (rides smoothly through blank sections, stops at physical EOT!)
    SetStage(OneClickStage::CapturingMaster, L"Capturing continuous lossless preservation master...");
    PushLog(L"Capturing entire tape continuously (smart blank-tape ride-through active)...", LogEntry::Level::Info);

    incomingFrameCounter_.store(0);
    consecutiveBlankFrames_.store(0);
    framesSinceLastSignal_.store(0);
    writerStop_.store(false);
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        ringQueue_.clear();
    }
    writerAccepting_.store(true);
    writerThread_ = std::thread(&CaptureController::DiskWriterLoop, this, true, currentSessionFolder_);

    if (config_.enableDeviceControl) {
        backend_->SendTransportCommand(TransportMode::Playing);
    }

    int nominalFps = (lockedStandard_ == VideoStandard::PAL_625_50) ? 25 : 30;
    uint64_t blankEotFrames = static_cast<uint64_t>(std::max(3, config_.endOfTapeBlankTimeoutSec) * nominalFps);
    auto captureStartTime = std::chrono::steady_clock::now();
    auto lastFrameSeenTime = captureStartTime;
    uint64_t lastSeenCounter = 0;
    int consecutiveStoppedInCapture = 0;

    while (!cancelRequested_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DeckStatus ds = backend_->QueryDeckStatus();
        double captureElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - captureStartTime).count();

        uint64_t curCnt = incomingFrameCounter_.load();
        if (curCnt != lastSeenCounter) {
            lastSeenCounter = curCnt;
            lastFrameSeenTime = std::chrono::steady_clock::now();
        }
        double noPacketSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - lastFrameSeenTime).count();

        // Physical End-of-Tape detection
        if (ds.atEndOfTape || ds.mode == TransportMode::EndOfTape) {
            PushLog(L"Physical End-of-Tape (EOT) reached — stopping capture cleanly.", LogEntry::Level::Success);
            break;
        }
        // Deck stopped unexpectedly after capture began (require 500ms confirmation & 2.5s spin-up grace)
        if (ds.mode == TransportMode::Stopped) {
            consecutiveStoppedInCapture++;
            if (curCnt > 10 && captureElapsed >= 2.5 && consecutiveStoppedInCapture >= 5) {
                PushLog(L"Camcorder transport stopped — finishing capture.", LogEntry::Level::Info);
                break;
            }
        } else {
            consecutiveStoppedInCapture = 0;
        }
        // Sustained blank tail timeout (when rideThroughBlankTape is active, only stops after full timeout!)
        if (!config_.rideThroughBlankTape && consecutiveBlankFrames_.load() >= static_cast<uint64_t>(nominalFps * 2)) {
            PushLog(L"Blank section detected (ride-through disabled) — stopping.", LogEntry::Level::Warn);
            break;
        }
        if (curCnt > 30 && consecutiveBlankFrames_.load() >= blankEotFrames) {
            PushLog(L"Sustained blank tape tail (" + std::to_wstring(config_.endOfTapeBlankTimeoutSec) +
                    L"s) — confirmed end of recording.", LogEntry::Level::Success);
            break;
        }
        if (curCnt > 10 && noPacketSec > std::max(5.0, static_cast<double>(config_.endOfTapeBlankTimeoutSec))) {
            PushLog(L"No incoming FireWire packets for " + std::to_wstring(static_cast<int>(noPacketSec)) + L"s — ending capture.", LogEntry::Level::Warn);
            break;
        }
    }

    if (config_.enableDeviceControl) {
        backend_->SendTransportCommand(TransportMode::Stopped);
    }

    // 6. Finalize AVI file & stamp MiniDV recording date
    SetStage(OneClickStage::FinalizingFile, L"Flushing RAM buffer, finalizing OpenDML AVI & stamping date...");
    PushLog(L"Finalizing preservation master and applying MiniDV recording date...", LogEntry::Level::Info);
    FlushAndStopWriter();

    // 7. Build DVRescue-style Error Analysis & Tape Health Report
    SetStage(OneClickStage::AnalyzingTapeHealth, L"Generating DVRescue-style tape health & error report...");
    TapeHealthReport report;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        report = liveAnalyzer_.BuildReport(currentMasterFilePath_, 320);
        latestReport_ = report;
    }

    if (config_.runErrorAnalysisReport && !currentMasterFilePath_.empty()) {
        std::wstring reportBase = currentSessionFolder_ + L"\\" + config_.baseFilename;
        DvAnalyzer::ExportDvRescueXml(report, reportBase + L"_dvrescue.xml");
        DvAnalyzer::ExportJsonReport(report, reportBase + L"_report.json");
        wchar_t msg[160];
        swprintf_s(msg, L"DV Health: %.1f%% clean (%llu frames, %llu errors, %llu blanks, %zu scenes)",
            report.healthScore, report.totalFrames, report.errorFrames, report.blankFrames, report.scenes.size());
        PushLog(msg, report.errorFrames > 0 ? LogEntry::Level::Warn : LogEntry::Level::Success);
    }

    // 8. Automatic Post-Capture Lossless Scene Splitting
    if (config_.autoSplitScenesAfterMaster && !cancelRequested_.load() &&
        !currentMasterFilePath_.empty() && config_.containerFormat != ContainerFormat::Mpeg2Ts)
    {
        SetStage(OneClickStage::SplittingScenes, L"Losslessly splitting preservation master into scenes...");
        PushLog(L"Splitting master into individual lossless scene clips...", LogEntry::Level::Info);
        bool cancelBool = false;
        SplitResult splitRes = SceneSplitter::SplitMasterFile(
            currentMasterFilePath_,
            currentSessionFolder_,
            config_,
            &report,
            [this](double p, const std::wstring& msg) {
                std::lock_guard<std::mutex> lk(stateMutex_);
                stats_.progressRatio = p;
                stats_.stageMessage = msg;
            },
            &cancelBool);

        if (splitRes.success) {
            {
                std::lock_guard<std::mutex> lk(stateMutex_);
                latestReport_ = splitRes.report;
                stats_.filesCreated += splitRes.createdFiles.size();
            }
            PushLog(L"Created " + std::to_wstring(splitRes.createdFiles.size()) +
                    L" lossless scene clips in " + currentSessionFolder_ + L"\\Scenes", LogEntry::Level::Success);

            if (config_.uploadScenesToGooglePhotos && !cancelRequested_.load() && !splitRes.createdFiles.empty()) {
                SetStage(OneClickStage::UploadingGooglePhotos, L"Uploading scene clips to Google Photos...");
                std::wstring effectiveAlbum = !config_.googlePhotosAlbumName.empty()
                    ? config_.googlePhotosAlbumName : config_.baseFilename;
                PushLog(L"Starting Google Photos upload for " + std::to_wstring(splitRes.createdFiles.size()) +
                        (config_.googlePhotosCreateAlbum ? (L" scene(s) -> album \"" + effectiveAlbum + L"\"...") : L" scene(s)..."),
                    LogEntry::Level::Info);
                GooglePhotosUploadResult gpRes = GooglePhotosClient::UploadScenes(
                    config_,
                    effectiveAlbum,
                    splitRes.report.scenes,
                    [this](double p, const std::wstring& msg) {
                        std::lock_guard<std::mutex> lk(stateMutex_);
                        stats_.progressRatio = p;
                        stats_.stageMessage = msg;
                    },
                    [this](const std::wstring& msg, bool isErr) {
                        PushLog(msg, isErr ? LogEntry::Level::Warn : LogEntry::Level::Info);
                    },
                    cancelRequested_);
                if (gpRes.uploadedCount > 0) {
                    PushLog(L"Uploaded " + std::to_wstring(gpRes.uploadedCount) + L" scene(s) to Google Photos.", LogEntry::Level::Success);
                } else if (!gpRes.errorMessage.empty()) {
                    PushLog(L"Google Photos upload warning: " + gpRes.errorMessage, LogEntry::Level::Warn);
                }
            }
        } else {
            PushLog(L"Scene split warning: " + splitRes.errorMessage, LogEntry::Level::Warn);
        }
    }

    // Optional: Auto-rewind tape upon completion
    if (config_.autoRewindOnComplete && config_.enableDeviceControl && !cancelRequested_.load()) {
        waitRewindComplete(OneClickStage::RewindingOnFinish, L"Rewinding tape back to start on completion...");
    }

    if (cancelRequested_.load()) {
        SetStage(OneClickStage::Cancelled, L"Stopped — captured footage safely finalized.");
        PushLog(L"Workflow stopped by user. Master file was safely finalized.", LogEntry::Level::Warn);
    } else {
        SetStage(OneClickStage::Completed, L"Preservation complete! Master + scenes + health report saved.");
        PushLog(L"=== 1-Click Tape Preservation Complete! ===", LogEntry::Level::Success);
    }

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        stats_.progressRatio = 1.0;
    }
    workflowRunning_.store(false);
}

bool CaptureController::StartClassicCapture() {
    if (workflowRunning_.load()) return false;
    if (!IsDeviceConnected()) {
        PushLog(L"Connect a FireWire DV camcorder or Virtual Simulator first.", LogEntry::Level::Error);
        return false;
    }

    if (workflowThread_.joinable()) workflowThread_.join();
    cancelRequested_.store(false);
    workflowRunning_.store(true);
    ApplySimulatorSettings();

    workflowThread_ = std::thread(&CaptureController::ClassicCaptureWorker, this);
    return true;
}

void CaptureController::ClassicCaptureWorker() {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_ = CaptureStats{};
        stats_.isRunning = true;
        stats_.activeMode = CaptureMode::ClassicCapture;
        stats_.bufferCapacityFrames = config_.ringBufferFrames;
        liveAnalyzer_.Reset(config_.discontinuityThresholdSec);
    }

    currentSessionFolder_ = config_.outputFolder;
    EnsureDirectoryExists(currentSessionFolder_);
    EnsureMonitorRunning();

    SetStage(OneClickStage::CapturingMaster, L"Classic WinDV Capture active...");
    PushLog(L"Started Classic Capture (" + Utf8ToWideLocal(ContainerFormatName(config_.containerFormat)) +
            L", Discontinuity=" + std::to_wstring(config_.discontinuityThresholdSec) + L"s, Every " +
            std::to_wstring(config_.everyNthFrame) + L" frame)", LogEntry::Level::Info);

    incomingFrameCounter_.store(0);
    consecutiveBlankFrames_.store(0);
    writerStop_.store(false);
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        ringQueue_.clear();
    }
    writerAccepting_.store(true);
    writerThread_ = std::thread(&CaptureController::DiskWriterLoop, this, false, currentSessionFolder_);

    if (config_.enableDeviceControl) {
        backend_->SendTransportCommand(TransportMode::Playing);
    }

    while (!cancelRequested_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DeckStatus ds = backend_->QueryDeckStatus();
        if (ds.atEndOfTape || ds.mode == TransportMode::EndOfTape) {
            PushLog(L"End-of-Tape reached — stopping Classic Capture.", LogEntry::Level::Success);
            break;
        }
    }

    if (config_.enableDeviceControl) {
        backend_->SendTransportCommand(TransportMode::Stopped);
    }

    FlushAndStopWriter();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        latestReport_ = liveAnalyzer_.BuildReport(stats_.activeOutputFile, 320);
        stats_.isRunning = false;
        stats_.stage = cancelRequested_.load() ? OneClickStage::Cancelled : OneClickStage::Completed;
        stats_.stageMessage = L"Classic capture finished (" + std::to_wstring(stats_.filesCreated) + L" file(s)).";
    }
    PushLog(L"Classic capture finalized.", LogEntry::Level::Success);
    workflowRunning_.store(false);
}

bool CaptureController::StartRecordToDv(const std::wstring& sourceFile) {
    if (workflowRunning_.load()) return false;
    if (!IsDeviceConnected()) {
        PushLog(L"Connect a DV-In capable FireWire camcorder or Virtual Simulator first.", LogEntry::Level::Error);
        return false;
    }
    if (sourceFile.empty()) {
        PushLog(L"Select a DV-AVI or .dv file to record to tape.", LogEntry::Level::Error);
        return false;
    }

    if (workflowThread_.joinable()) workflowThread_.join();
    cancelRequested_.store(false);
    workflowRunning_.store(true);
    workflowThread_ = std::thread(&CaptureController::RecordToDvWorker, this, sourceFile);
    return true;
}

void CaptureController::RecordToDvWorker(std::wstring sourceFile) {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_ = CaptureStats{};
        stats_.isRunning = true;
        stats_.activeMode = CaptureMode::RecordToDv;
        stats_.activeOutputFile = sourceFile;
    }

    SetStage(OneClickStage::CapturingMaster, L"Opening DV source file for Record-to-DV...");
    DvMediaReader reader;
    if (!reader.Open(sourceFile)) {
        PushLog(L"Could not open DV source file: " + sourceFile, LogEntry::Level::Error);
        SetStage(OneClickStage::Failed, L"Failed to open DV-AVI / .dv file.");
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        workflowRunning_.store(false);
        return;
    }

    StopMonitor();
    if (!backend_->StartTransmitToDv(reader.Standard(), reader.Format())) {
        PushLog(L"DV-In transmit failed: " + backend_->LastError(), LogEntry::Level::Error);
        SetStage(OneClickStage::Failed, backend_->LastError());
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        workflowRunning_.store(false);
        EnsureMonitorRunning();
        return;
    }

    const uint64_t total = reader.TotalFrames();
    const bool isPal = (reader.Standard() == VideoStandard::PAL_625_50);
    const auto frameDur = std::chrono::microseconds(isPal ? 40000 : 33367);
    auto startClock = std::chrono::steady_clock::now();

    PushLog(L"Recording " + std::to_wstring(total) + L" frames back to DV tape over IEEE 1394...", LogEntry::Level::Info);
    std::vector<uint8_t> frameBuf;

    for (uint64_t i = 0; i < total && !cancelRequested_.load(); ++i) {
        if (!reader.ReadFrame(i, frameBuf)) break;

        DvFrameMetadata meta = DvParser::ParseFrame(frameBuf.data(), frameBuf.size(), i);
        if (config_.enableLivePreview) {
            PreviewImage img = DvParser::DecodePreviewBgra(frameBuf.data(), frameBuf.size(), meta, config_.deinterlace);
            std::lock_guard<std::mutex> plk(previewMutex_);
            latestPreview_ = std::move(img);
            previewVersion_++;
        }

        if (!backend_->PushTransmitFrame(frameBuf.data(), frameBuf.size())) {
            PushLog(L"Error transmitting frame " + std::to_wstring(i) + L" to camcorder.", LogEntry::Level::Error);
            break;
        }

        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startClock).count();
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.capturedFrames = i + 1;
            stats_.bytesWritten += frameBuf.size();
            stats_.elapsedSeconds = elapsed;
            stats_.progressRatio = (total > 0) ? static_cast<double>(i + 1) / static_cast<double>(total) : 1.0;
            stats_.latestFrame = meta;
            stats_.transport = TransportMode::Recording;
            stats_.stageMessage = L"Recording to DV Tape: frame " + std::to_wstring(i + 1) + L" / " + std::to_wstring(total);
        }

        // Pace hardware FireWire transmit to native DV frame rate (simulator paces itself)
        if (!backend_->ActiveDevice().isSimulator) {
            auto target = startClock + frameDur * static_cast<long long>(i + 1);
            std::this_thread::sleep_until(target);
        }
    }

    backend_->StopTransmitToDv();
    EnsureMonitorRunning();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        stats_.stage = cancelRequested_.load() ? OneClickStage::Cancelled : OneClickStage::Completed;
        stats_.stageMessage = cancelRequested_.load()
            ? L"Record to DV cancelled."
            : L"Record to DV complete (" + std::to_wstring(stats_.capturedFrames) + L" frames written to tape).";
    }
    PushLog(L"Record to DV finished.", LogEntry::Level::Success);
    workflowRunning_.store(false);
}

bool CaptureController::StartAnalyzeExistingFile(const std::wstring& sourceFile, bool alsoSplitScenes) {
    if (workflowRunning_.load()) return false;
    if (sourceFile.empty()) {
        PushLog(L"Select an existing DV-AVI or .dv file to analyze.", LogEntry::Level::Error);
        return false;
    }

    if (workflowThread_.joinable()) workflowThread_.join();
    cancelRequested_.store(false);
    workflowRunning_.store(true);
    workflowThread_ = std::thread(&CaptureController::AnalyzeFileWorker, this, sourceFile, alsoSplitScenes);
    return true;
}

void CaptureController::AnalyzeFileWorker(std::wstring sourceFile, bool alsoSplitScenes) {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_ = CaptureStats{};
        stats_.isRunning = true;
        stats_.activeMode = CaptureMode::AnalyzeAndSplit;
        stats_.activeOutputFile = sourceFile;
    }

    SetStage(OneClickStage::AnalyzingTapeHealth, L"Inspecting DV file & running DVRescue error scan...");
    PushLog(L"Analyzing file: " + sourceFile, LogEntry::Level::Info);

    // Also render first frame into the preview monitor!
    DvMediaReader reader;
    if (reader.Open(sourceFile)) {
        std::vector<uint8_t> f0;
        if (reader.ReadFrame(0, f0)) {
            DvFrameMetadata m0 = DvParser::ParseFrame(f0.data(), f0.size(), 0);
            PreviewImage img = DvParser::DecodePreviewBgra(f0.data(), f0.size(), m0, config_.deinterlace);
            {
                std::lock_guard<std::mutex> plk(previewMutex_);
                latestPreview_ = std::move(img);
                previewVersion_++;
            }
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.latestFrame = m0;
        }
        reader.Close();
    }

    bool cancelBool = false;
    TapeHealthReport report;
    bool ok = SceneSplitter::AnalyzeFile(
        sourceFile,
        config_.discontinuityThresholdSec > 0 ? config_.discontinuityThresholdSec : 2,
        report,
        [this, &cancelBool, alsoSplitScenes](double p, const std::wstring& msg) {
            cancelBool = cancelRequested_.load();
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.progressRatio = alsoSplitScenes ? (p * 0.4) : p;
            stats_.stageMessage = msg;
        },
        &cancelBool);

    if (!ok) {
        PushLog(L"Failed to analyze DV file (ensure it is a valid Type-1/Type-2 DV-AVI or raw .dv).", LogEntry::Level::Error);
        SetStage(OneClickStage::Failed, L"File analysis failed.");
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        workflowRunning_.store(false);
        return;
    }

    // Derive output folder next to source file
    std::wstring outDir = config_.outputFolder;
    auto slash = sourceFile.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        outDir = sourceFile.substr(0, slash);
    }

    if (config_.applyRecordingDateTimestamp && report.earliestDateTime.valid) {
        ApplyRecordingTimestamp(sourceFile, report.earliestDateTime);
    }

    if (alsoSplitScenes && !cancelRequested_.load()) {
        SetStage(OneClickStage::SplittingScenes, L"Losslessly splitting file into detected scenes...");
        SplitResult splitRes = SceneSplitter::SplitMasterFile(
            sourceFile,
            outDir,
            config_,
            &report,
            [this, &cancelBool, alsoSplitScenes](double p, const std::wstring& msg) {
                cancelBool = cancelRequested_.load();
                std::lock_guard<std::mutex> lk(stateMutex_);
                stats_.progressRatio = 0.4 + p * 0.6;
                stats_.stageMessage = msg;
            },
            &cancelBool);

        if (splitRes.success) {
            report = splitRes.report;
            PushLog(L"Split into " + std::to_wstring(splitRes.createdFiles.size()) +
                    L" lossless scene clips + DVRescue XML/JSON reports.", LogEntry::Level::Success);
        } else {
            PushLog(L"Split error: " + splitRes.errorMessage, LogEntry::Level::Error);
        }
    } else if (config_.runErrorAnalysisReport) {
        DvAnalyzer::ExportDvRescueXml(report, sourceFile + L"_dvrescue.xml");
        DvAnalyzer::ExportJsonReport(report, sourceFile + L"_report.json");
        PushLog(L"Exported DVRescue XML & JSON report next to source file.", LogEntry::Level::Success);
    }

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        latestReport_ = report;
        stats_.capturedFrames = report.totalFrames;
        stats_.errorFrames = report.errorFrames;
        stats_.blankFrames = report.blankFrames;
        stats_.scenesDetected = report.scenes.size();
        stats_.totalConcealedBlocks = report.totalConcealedBlocks;
        stats_.totalAudioErrors = report.totalAudioErrors;
        stats_.isRunning = false;
        stats_.progressRatio = 1.0;
        stats_.stage = OneClickStage::Completed;
        wchar_t doneMsg[160];
        swprintf_s(doneMsg, L"Analysis complete: %.1f%% health  •  %zu scenes  •  %llu error frames",
            report.healthScore, report.scenes.size(), report.errorFrames);
        stats_.stageMessage = doneMsg;
    }

    workflowRunning_.store(false);
}

void CaptureController::StopActiveWorkflow() {
    cancelRequested_.store(true);
    if (workflowThread_.joinable()) {
        workflowThread_.join();
    }
    FlushAndStopWriter();
    workflowRunning_.store(false);
}

bool CaptureController::IsGooglePhotosSignedIn() const {
    return GooglePhotosClient::HasSavedCredentials();
}

bool CaptureController::ImportGoogleClientSecrets(const std::wstring& jsonPath) {
    std::wstring cid, csec, err;
    if (!GooglePhotosClient::ImportClientSecretsJson(jsonPath, cid, csec, err)) {
        PushLog(L"Import client_secret.json failed: " + err, LogEntry::Level::Error);
        return false;
    }
    config_.googleClientId = cid;
    config_.googleClientSecret = csec;
    config_.Save(CaptureConfig::DefaultConfigPath());
    PushLog(L"Imported Google OAuth Client ID (" + cid.substr(0, std::min<size_t>(18, cid.size())) + L"...)", LogEntry::Level::Success);
    RunPreFlightChecks();
    return true;
}

bool CaptureController::StartGooglePhotosSignIn() {
    if (googleAuthBusy_.load()) return false;
    if (config_.googleClientId.empty()) {
        PushLog(L"Import your Google OAuth client_secret.json in Settings before signing in.", LogEntry::Level::Error);
        return false;
    }
    if (googleAuthThread_.joinable()) googleAuthThread_.join();
    googleAuthCancel_.store(false);
    googleAuthBusy_.store(true);
    googleAuthThread_ = std::thread([this]() {
        std::wstring err;
        bool ok = GooglePhotosClient::AuthorizeInteractive(
            config_.googleClientId,
            config_.googleClientSecret,
            [this](const std::wstring& st) { PushLog(st, LogEntry::Level::Info); },
            googleAuthCancel_,
            err);
        if (ok) {
            PushLog(L"Connected to Google Photos (photoslibrary.appendonly).", LogEntry::Level::Success);
            RunPreFlightChecks();
        } else {
            PushLog(L"Google Photos sign-in failed: " + err, LogEntry::Level::Error);
        }
        googleAuthBusy_.store(false);
    });
    return true;
}

void CaptureController::SignOutGooglePhotos() {
    GooglePhotosClient::SignOut();
    PushLog(L"Signed out of Google Photos.", LogEntry::Level::Info);
    RunPreFlightChecks();
}

bool CaptureController::StartUploadScenesToGooglePhotos(const std::wstring& folderOrEmpty) {
    if (workflowRunning_.load()) return false;
    if (!IsGooglePhotosSignedIn() || config_.googleClientId.empty()) {
        PushLog(L"Sign in to Google Photos in Settings before uploading.", LogEntry::Level::Error);
        return false;
    }
    if (workflowThread_.joinable()) workflowThread_.join();
    cancelRequested_.store(false);
    workflowRunning_.store(true);
    workflowThread_ = std::thread(&CaptureController::UploadGooglePhotosWorker, this, folderOrEmpty);
    return true;
}

void CaptureController::UploadGooglePhotosWorker(std::wstring folderOrEmpty) {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_ = CaptureStats{};
        stats_.isRunning = true;
        stats_.activeMode = CaptureMode::AnalyzeAndSplit;
        stats_.stage = OneClickStage::UploadingGooglePhotos;
        stats_.stageMessage = L"Preparing scenes for Google Photos upload...";
    }

    std::vector<SceneSegment> scenesToUpload;
    std::wstring albumTitle = config_.baseFilename;

    if (folderOrEmpty.empty()) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        for (const auto& s : latestReport_.scenes) {
            if (!s.outputPath.empty() && GetFileAttributesW(s.outputPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                scenesToUpload.push_back(s);
            }
        }
    } else {
        auto slash = folderOrEmpty.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1 < folderOrEmpty.size()) {
            albumTitle = folderOrEmpty.substr(slash + 1);
            if (albumTitle == L"Scenes" && slash > 0) {
                auto pSlash = folderOrEmpty.find_last_of(L"\\/", slash - 1);
                if (pSlash != std::wstring::npos) {
                    albumTitle = folderOrEmpty.substr(pSlash + 1, slash - pSlash - 1);
                }
            }
        }
        std::vector<std::wstring> files;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((folderOrEmpty + L"\\*.*").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fn = fd.cFileName;
                std::wstring low = fn;
                std::transform(low.begin(), low.end(), low.begin(), ::towlower);
                if (low.find(L"_master") != std::wstring::npos) continue;
                auto dot = low.find_last_of(L'.');
                std::wstring ext = (dot == std::wstring::npos) ? L"" : low.substr(dot);
                if (ext == L".avi" || ext == L".mp4" || ext == L".m4v" || ext == L".dv") {
                    files.push_back(folderOrEmpty + L"\\" + fn);
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        std::sort(files.begin(), files.end());
        int idx = 1;
        for (const auto& p : files) {
            SceneSegment s;
            s.sceneIndex = idx++;
            s.outputPath = p;
            DvMediaReader reader;
            if (reader.Open(p)) {
                std::vector<uint8_t> f0;
                if (reader.ReadFrame(0, f0)) {
                    DvFrameMetadata m0 = DvParser::ParseFrame(f0.data(), f0.size(), 0);
                    s.recDateTime = m0.recDateTime;
                    s.startTimecode = m0.timecode;
                }
                reader.Close();
            }
            scenesToUpload.push_back(std::move(s));
        }
    }

    std::wstring effectiveAlbum = !config_.googlePhotosAlbumName.empty()
        ? config_.googlePhotosAlbumName : albumTitle;

    if (config_.googlePhotosCreateAlbum) {
        PushLog(L"Uploading " + std::to_wstring(scenesToUpload.size()) + L" scene(s) to Google Photos album \"" + effectiveAlbum + L"\"...", LogEntry::Level::Info);
    } else {
        PushLog(L"Uploading " + std::to_wstring(scenesToUpload.size()) + L" scene(s) to Google Photos library...", LogEntry::Level::Info);
    }

    GooglePhotosUploadResult res = GooglePhotosClient::UploadScenes(
        config_,
        effectiveAlbum,
        scenesToUpload,
        [this](double p, const std::wstring& msg) {
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.progressRatio = p;
            stats_.stageMessage = msg;
        },
        [this](const std::wstring& msg, bool isErr) {
            PushLog(msg, isErr ? LogEntry::Level::Warn : LogEntry::Level::Info);
        },
        cancelRequested_);

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        stats_.progressRatio = res.uploadedCount > 0 ? 1.0 : 0.0;
        stats_.stage = cancelRequested_.load() ? OneClickStage::Cancelled
            : (res.uploadedCount > 0 ? OneClickStage::Completed : OneClickStage::Failed);
        stats_.stageMessage = res.uploadedCount > 0
            ? (L"Uploaded " + std::to_wstring(res.uploadedCount) + L" scene(s) to Google Photos")
            : res.errorMessage;
    }
    if (res.uploadedCount > 0) {
        PushLog(L"Google Photos upload complete (" + std::to_wstring(res.uploadedCount) + L" uploaded, " +
                std::to_wstring(res.failedCount) + L" failed).", res.failedCount == 0 ? LogEntry::Level::Success : LogEntry::Level::Warn);
    } else {
        PushLog(L"Google Photos upload failed: " + res.errorMessage, LogEntry::Level::Error);
    }
    workflowRunning_.store(false);
}

CaptureStats CaptureController::GetStatsSnapshot() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return stats_;
}

TapeHealthReport CaptureController::GetLatestReportSnapshot() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return latestReport_;
}

std::vector<TimelineBucket> CaptureController::GetLiveTimelineSnapshot(int maxBuckets) const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (!latestReport_.timeline.empty() && !stats_.isRunning) {
        return latestReport_.timeline;
    }
    return liveAnalyzer_.GetLiveTimeline(maxBuckets);
}

std::vector<PreFlightItem> CaptureController::GetPreFlightSnapshot() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return preflight_;
}

std::vector<LogEntry> CaptureController::GetLogSnapshot(size_t maxEntries) const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    std::vector<LogEntry> out;
    size_t start = (logs_.size() > maxEntries) ? (logs_.size() - maxEntries) : 0;
    for (size_t i = start; i < logs_.size(); ++i) out.push_back(logs_[i]);
    return out;
}

bool CaptureController::CopyLatestPreview(PreviewImage& outImg, uint64_t& inOutVersion) const {
    std::lock_guard<std::mutex> lk(previewMutex_);
    if (previewVersion_ == inOutVersion || latestPreview_.bgra.empty()) return false;
    outImg = latestPreview_;
    inOutVersion = previewVersion_;
    return true;
}

} // namespace dv
