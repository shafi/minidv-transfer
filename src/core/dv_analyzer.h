#pragma once

#include "dv_types.h"
#include <string>
#include <vector>

namespace dv {

class DvAnalyzer {
public:
    explicit DvAnalyzer(int discontinuityThresholdSec = 2);

    void Reset(int discontinuityThresholdSec = 2);

    // Feed a parsed frame (mutates meta.timecodeBreak & meta.dateTimeDiscontinuity as detected).
    // Returns true if this frame starts a new scene boundary.
    bool ProcessFrame(DvFrameMetadata& meta);

    // Finalize report and compact timeline buckets for UI rendering.
    TapeHealthReport BuildReport(const std::wstring& sourceFile, int maxTimelineBuckets = 320) const;

    // Live incremental accessors for real-time UI updates.
    uint64_t TotalFrames() const { return totalFrames_; }
    uint64_t ErrorFrames() const { return errorFrames_; }
    uint64_t BlankFrames() const { return blankFrames_; }
    uint64_t SceneCount() const { return scenes_.size(); }
    const std::vector<SceneSegment>& Scenes() const { return scenes_; }
    std::vector<TimelineBucket> GetLiveTimeline(int maxBuckets = 240) const;

    // Export DVRescue-compatible XML & JSON preservation reports.
    static bool ExportDvRescueXml(const TapeHealthReport& report, const std::wstring& xmlPath);
    static bool ExportJsonReport(const TapeHealthReport& report, const std::wstring& jsonPath);

private:
    struct FrameMiniRecord {
        bool hasError = false;
        bool isBlank = false;
        bool isSceneStart = false;
        int concealedBlocks = 0;
    };

    int thresholdSec_ = 2;
    VideoStandard standard_ = VideoStandard::Unknown;
    TapeFormat format_ = TapeFormat::Unknown;

    uint64_t totalFrames_ = 0;
    uint64_t cleanFrames_ = 0;
    uint64_t errorFrames_ = 0;
    uint64_t blankFrames_ = 0;
    uint64_t totalConcealedBlocks_ = 0;
    uint64_t totalAudioErrors_ = 0;
    uint64_t timecodeBreaks_ = 0;

    DvDateTime earliestDate_;
    bool hasPrev_ = false;
    DvFrameMetadata prevMeta_;

    std::vector<SceneSegment> scenes_;
    std::vector<ErrorEvent> errorEvents_;
    std::vector<FrameMiniRecord> records_;
};

} // namespace dv
