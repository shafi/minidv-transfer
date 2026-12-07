#include "scene_splitter.h"
#include "avi_reader.h"
#include "avi_writer.h"
#include "dv_parser.h"
#include "dv_analyzer.h"
#include <algorithm>

namespace dv {

bool SceneSplitter::AnalyzeFile(
    const std::wstring& sourceFile,
    int discontinuityThresholdSec,
    TapeHealthReport& outReport,
    ProgressCallback onProgress,
    const bool* cancelFlag)
{
    DvMediaReader reader;
    if (!reader.Open(sourceFile)) return false;

    DvAnalyzer analyzer(discontinuityThresholdSec > 0 ? discontinuityThresholdSec : 2);
    std::vector<uint8_t> frameBuf;
    const uint64_t total = reader.TotalFrames();

    for (uint64_t i = 0; i < total; ++i) {
        if (cancelFlag && *cancelFlag) return false;
        if (!reader.ReadFrame(i, frameBuf)) break;

        DvFrameMetadata meta = DvParser::ParseFrame(frameBuf.data(), frameBuf.size(), i);
        ExtractedPcmAudio pcm = DvParser::ExtractPcmAudio(frameBuf.data(), frameBuf.size(), meta, true);
        meta.audioErrorSamples = pcm.errorSampleCount;
        for (int c = 0; c < 4; ++c) meta.peakDb[c] = pcm.peakDb[c];

        analyzer.ProcessFrame(meta);

        if (onProgress && (i % 30 == 0 || i + 1 == total)) {
            double p = (total > 0) ? static_cast<double>(i + 1) / static_cast<double>(total) : 1.0;
            onProgress(p, L"Analyzing frame " + std::to_wstring(i + 1) + L" / " + std::to_wstring(total));
        }
    }

    outReport = analyzer.BuildReport(sourceFile, 320);
    return true;
}

SplitResult SceneSplitter::SplitMasterFile(
    const std::wstring& masterFile,
    const std::wstring& outputFolder,
    const CaptureConfig& config,
    const TapeHealthReport* precomputedReport,
    ProgressCallback onProgress,
    const bool* cancelFlag)
{
    SplitResult res;

    DvMediaReader reader;
    if (!reader.Open(masterFile)) {
        res.errorMessage = L"Could not open master DV file for scene splitting.";
        return res;
    }

    if (precomputedReport && precomputedReport->totalFrames > 0) {
        res.report = *precomputedReport;
    } else {
        int thresh = (config.discontinuityThresholdSec > 0) ? config.discontinuityThresholdSec : 2;
        if (!AnalyzeFile(masterFile, thresh, res.report,
            [&](double p, const std::wstring& msg) {
                if (onProgress) onProgress(p * 0.4, msg);
            }, cancelFlag))
        {
            res.errorMessage = L"Analysis cancelled or failed.";
            return res;
        }
    }

    EnsureDirectoryExists(outputFolder);
    std::wstring scenesDir = outputFolder + L"\\Scenes";
    EnsureDirectoryExists(scenesDir);

    std::vector<uint8_t> frameBuf;
    const uint64_t totalFrames = reader.TotalFrames();
    uint64_t writtenSoFar = 0;

    for (size_t sIdx = 0; sIdx < res.report.scenes.size(); ++sIdx) {
        if (cancelFlag && *cancelFlag) {
            res.errorMessage = L"Scene splitting cancelled.";
            return res;
        }

        auto& scene = res.report.scenes[sIdx];
        if (scene.FrameCount() == 0) continue;

        // Skip scenes that are 100% blank frames
        if (scene.blankFrames >= scene.FrameCount()) continue;

        // Probe first recorded frame of scene to get exact audio params
        int audioRate = 48000;
        int audioCh = 2;
        if (reader.ReadFrame(scene.startFrame, frameBuf)) {
            DvFrameMetadata m0 = DvParser::ParseFrame(frameBuf.data(), frameBuf.size(), scene.startFrame);
            if (m0.audio.valid) {
                audioRate = m0.audio.sampleRate;
                audioCh = (config.prefer4ChannelAudio && m0.audio.channels >= 4) ? 4 : 2;
            }
        }

        ContainerFormat outFmt = (config.containerFormat == ContainerFormat::Mpeg2Ts)
            ? ContainerFormat::AviType2
            : config.containerFormat;

        std::wstring filename = config.FormatOutputFilename(scene.recDateTime, scene.sceneIndex, false, outFmt);
        std::wstring fullPath = scenesDir + L"\\" + filename;

        // Ensure unique filename if two scenes share the exact same second
        if (GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            auto dot = fullPath.find_last_of(L'.');
            std::wstring suffix = L"_S" + std::to_wstring(scene.sceneIndex);
            if (dot != std::wstring::npos) {
                fullPath.insert(dot, suffix);
            } else {
                fullPath += suffix;
            }
        }

        DvMediaWriter writer;
        if (!writer.Open(fullPath, outFmt, res.report.standard, res.report.format, audioRate, audioCh, scene.recDateTime)) {
            res.errorMessage = L"Failed to create scene file: " + fullPath;
            return res;
        }

        for (uint64_t f = scene.startFrame; f <= scene.endFrame && f < totalFrames; ++f) {
            if (cancelFlag && *cancelFlag) {
                writer.Close(false, {});
                res.errorMessage = L"Scene splitting cancelled.";
                return res;
            }
            if (!reader.ReadFrame(f, frameBuf)) break;

            if (outFmt == ContainerFormat::AviType2) {
                DvFrameMetadata fm = DvParser::ParseFrame(frameBuf.data(), frameBuf.size(), f);
                ExtractedPcmAudio pcm = DvParser::ExtractPcmAudio(frameBuf.data(), frameBuf.size(), fm, audioCh == 4);
                writer.WriteDvFrame(frameBuf.data(), frameBuf.size(), &pcm);
            } else {
                writer.WriteDvFrame(frameBuf.data(), frameBuf.size(), nullptr);
            }

            writtenSoFar++;
            if (onProgress && (writtenSoFar % 25 == 0 || f == scene.endFrame)) {
                double p = 0.4 + 0.6 * (totalFrames > 0 ? static_cast<double>(writtenSoFar) / static_cast<double>(totalFrames) : 1.0);
                onProgress(std::min(1.0, p),
                    L"Writing Scene " + std::to_wstring(scene.sceneIndex) + L"/" + std::to_wstring(res.report.scenes.size()));
            }
        }

        writer.Close(config.applyRecordingDateTimestamp, scene.recDateTime);
        scene.outputPath = fullPath;
        res.createdFiles.push_back(fullPath);
    }

    // Export DVRescue XML & JSON preservation reports next to the master file
    if (config.runErrorAnalysisReport) {
        std::wstring reportBase = outputFolder + L"\\" + config.baseFilename;
        res.xmlReportPath = reportBase + L"_dvrescue.xml";
        res.jsonReportPath = reportBase + L"_report.json";
        DvAnalyzer::ExportDvRescueXml(res.report, res.xmlReportPath);
        DvAnalyzer::ExportJsonReport(res.report, res.jsonReportPath);
    }

    res.success = true;
    return res;
}

} // namespace dv
