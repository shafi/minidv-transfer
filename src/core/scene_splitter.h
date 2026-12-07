#pragma once

#include "dv_types.h"
#include "config.h"
#include <functional>
#include <string>
#include <vector>

namespace dv {

struct SplitResult {
    bool success = false;
    std::wstring errorMessage;
    TapeHealthReport report;
    std::vector<std::wstring> createdFiles;
    std::wstring xmlReportPath;
    std::wstring jsonReportPath;
};

class SceneSplitter {
public:
    using ProgressCallback = std::function<void(double progress01, const std::wstring& statusMsg)>;

    // Analyze an existing AVI / Raw .dv file (computes full DVRescue-style health report + scenes).
    static bool AnalyzeFile(
        const std::wstring& sourceFile,
        int discontinuityThresholdSec,
        TapeHealthReport& outReport,
        ProgressCallback onProgress = nullptr,
        const bool* cancelFlag = nullptr);

    // Losslessly split a Preservation Master AVI / Raw .dv into individual scene clips (zero re-encoding!).
    // Also writes DVRescue XML & JSON reports if configured and stamps each clip's MiniDV recording date.
    static SplitResult SplitMasterFile(
        const std::wstring& masterFile,
        const std::wstring& outputFolder,
        const CaptureConfig& config,
        const TapeHealthReport* precomputedReport = nullptr,
        ProgressCallback onProgress = nullptr,
        const bool* cancelFlag = nullptr);
};

} // namespace dv
