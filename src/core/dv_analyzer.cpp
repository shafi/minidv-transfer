#include "dv_analyzer.h"
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cmath>

namespace dv {

namespace {

std::string WideToUtf8Simple(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

std::string XmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':  out += "&amp;"; break;
        case '<':  out += "&lt;"; break;
        case '>':  out += "&gt;"; break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

} // namespace

DvAnalyzer::DvAnalyzer(int discontinuityThresholdSec)
    : thresholdSec_(discontinuityThresholdSec) {}

void DvAnalyzer::Reset(int discontinuityThresholdSec) {
    thresholdSec_ = discontinuityThresholdSec;
    standard_ = VideoStandard::Unknown;
    format_ = TapeFormat::Unknown;
    totalFrames_ = 0;
    cleanFrames_ = 0;
    errorFrames_ = 0;
    blankFrames_ = 0;
    totalConcealedBlocks_ = 0;
    totalAudioErrors_ = 0;
    timecodeBreaks_ = 0;
    earliestDate_ = {};
    hasPrev_ = false;
    prevMeta_ = {};
    scenes_.clear();
    errorEvents_.clear();
    records_.clear();
}

bool DvAnalyzer::ProcessFrame(DvFrameMetadata& meta) {
    if (standard_ == VideoStandard::Unknown && meta.standard != VideoStandard::Unknown) {
        standard_ = meta.standard;
    }
    if (format_ == TapeFormat::Unknown && meta.format != TapeFormat::Unknown) {
        format_ = meta.format;
    }

    if (meta.recDateTime.valid) {
        if (!earliestDate_.valid || meta.recDateTime.ToEpochSeconds() < earliestDate_.ToEpochSeconds()) {
            earliestDate_ = meta.recDateTime;
        }
    }

    bool startNewScene = false;
    std::string splitReason;

    if (!hasPrev_) {
        startNewScene = true;
        splitReason = "TapeStart";
    } else {
        // 1. Hardware REC_ST scene start flag
        if (meta.recStart && !prevMeta_.recStart && !meta.isBlank) {
            startNewScene = true;
            splitReason = "REC_ST";
        }

        // 2. Recording date/time discontinuity (classic WinDV discontinuity threshold!)
        if (thresholdSec_ > 0 && meta.recDateTime.valid && prevMeta_.recDateTime.valid) {
            int64_t diff = meta.recDateTime.DiffSeconds(prevMeta_.recDateTime);
            if (diff > thresholdSec_) {
                meta.dateTimeDiscontinuity = true;
                if (!startNewScene) {
                    startNewScene = true;
                    splitReason = "DateTimeGap(" + std::to_string(diff) + "s)";
                }
            }
        }

        // 3. SMPTE timecode jump / non-contiguous jump
        if (meta.timecode.valid && prevMeta_.timecode.valid) {
            int fps = meta.NominalFps();
            int64_t currTc = meta.timecode.ToFrameNumber(fps);
            int64_t prevTc = prevMeta_.timecode.ToFrameNumber(fps);
            int64_t delta = currTc - prevTc;
            // Allow normal +1 frame (or +2/+3 for NTSC drop-frame minute boundary)
            if (delta < 0 || delta > 4) {
                meta.timecodeBreak = true;
                timecodeBreaks_++;
                if (thresholdSec_ > 0 && !startNewScene && !meta.isBlank) {
                    startNewScene = true;
                    splitReason = "TimecodeJump";
                }
            }
        }

        // 4. Returning from a blank unrecorded section into recorded footage
        if (prevMeta_.isBlank && !meta.isBlank && !startNewScene && thresholdSec_ > 0) {
            startNewScene = true;
            splitReason = "PostBlankResume";
        }
    }

    // Update totals
    totalFrames_++;
    bool hasErr = meta.HasErrors();
    if (meta.isBlank) {
        blankFrames_++;
    } else if (hasErr) {
        errorFrames_++;
    } else {
        cleanFrames_++;
    }

    totalConcealedBlocks_ += static_cast<uint64_t>(meta.concealedVideoBlocks);
    totalAudioErrors_ += static_cast<uint64_t>(meta.audioErrorSamples);

    if (hasErr && errorEvents_.size() < 2000) {
        ErrorEvent ev;
        ev.frameIndex = meta.frameIndex;
        ev.timecode = meta.timecode;
        ev.recDateTime = meta.recDateTime;
        ev.concealedBlocks = meta.concealedVideoBlocks;
        ev.audioErrors = meta.audioErrorSamples;
        std::ostringstream oss;
        if (meta.concealedVideoBlocks > 0) {
            oss << meta.concealedVideoBlocks << " concealed video blocks (STA!=0)";
        }
        if (meta.audioErrorSamples > 0) {
            if (!oss.str().empty()) oss << ", ";
            oss << meta.audioErrorSamples << " audio concealment samples";
        }
        if (meta.missingDifBlocks > 0) {
            if (!oss.str().empty()) oss << ", ";
            oss << meta.missingDifBlocks << " corrupt DIF headers";
        }
        ev.description = oss.str();
        errorEvents_.push_back(std::move(ev));
    }

    // Manage scene list
    if (startNewScene || scenes_.empty()) {
        // Avoid creating spurious tiny 1-frame scenes for blank frames unless it's frame 0
        if (!scenes_.empty() && meta.isBlank) {
            startNewScene = false;
        } else {
            SceneSegment seg;
            seg.sceneIndex = static_cast<int>(scenes_.size()) + 1;
            seg.startFrame = meta.frameIndex;
            seg.endFrame = meta.frameIndex;
            seg.startTimecode = meta.timecode;
            seg.endTimecode = meta.timecode;
            seg.recDateTime = meta.recDateTime;
            seg.splitReason = splitReason;
            scenes_.push_back(seg);
        }
    }

    if (!scenes_.empty()) {
        auto& curr = scenes_.back();
        curr.endFrame = meta.frameIndex;
        if (meta.timecode.valid) {
            if (!curr.startTimecode.valid) curr.startTimecode = meta.timecode;
            curr.endTimecode = meta.timecode;
        }
        if (!curr.recDateTime.valid && meta.recDateTime.valid) {
            curr.recDateTime = meta.recDateTime;
        }
        if (hasErr) curr.errorFrames++;
        if (meta.isBlank) curr.blankFrames++;
    }

    FrameMiniRecord rec;
    rec.hasError = hasErr;
    rec.isBlank = meta.isBlank;
    rec.isSceneStart = startNewScene;
    rec.concealedBlocks = meta.concealedVideoBlocks;
    records_.push_back(rec);

    if (!meta.isBlank) {
        prevMeta_ = meta;
        hasPrev_ = true;
    } else if (!hasPrev_) {
        prevMeta_ = meta;
        hasPrev_ = true;
    } else {
        // Keep last valid timestamp/timecode across blanks so returning from blank detects date/TC jumps!
        prevMeta_.isBlank = true;
    }

    return startNewScene;
}

std::vector<TimelineBucket> DvAnalyzer::GetLiveTimeline(int maxBuckets) const {
    std::vector<TimelineBucket> out;
    if (records_.empty() || maxBuckets <= 0) return out;

    const size_t n = records_.size();
    const size_t bucketCount = std::min<size_t>(n, static_cast<size_t>(maxBuckets));
    out.resize(bucketCount);

    for (size_t i = 0; i < n; ++i) {
        size_t b = (i * bucketCount) / n;
        auto& bk = out[b];
        if (bk.totalFrames == 0) bk.startFrame = i;
        bk.endFrame = i;
        bk.totalFrames++;
        if (records_[i].hasError) bk.errorFrames++;
        if (records_[i].isBlank) bk.blankFrames++;
        bk.concealedBlocks += records_[i].concealedBlocks;
        if (records_[i].isSceneStart && i > 0) bk.hasSceneCut = true;
    }
    return out;
}

TapeHealthReport DvAnalyzer::BuildReport(const std::wstring& sourceFile, int maxTimelineBuckets) const {
    TapeHealthReport r;
    r.sourceFile = sourceFile;
    r.standard = standard_;
    r.format = format_;
    r.totalFrames = totalFrames_;
    r.cleanFrames = cleanFrames_;
    r.errorFrames = errorFrames_;
    r.blankFrames = blankFrames_;
    r.totalConcealedBlocks = totalConcealedBlocks_;
    r.totalAudioErrors = totalAudioErrors_;
    r.timecodeBreaks = timecodeBreaks_;
    double fps = (standard_ == VideoStandard::PAL_625_50) ? 25.0 : (30000.0 / 1001.0);
    r.durationSeconds = (totalFrames_ > 0) ? (static_cast<double>(totalFrames_) / fps) : 0.0;
    uint64_t recordedFrames = (totalFrames_ > blankFrames_) ? (totalFrames_ - blankFrames_) : 0;
    if (recordedFrames > 0) {
        double errRatio = static_cast<double>(errorFrames_) / static_cast<double>(recordedFrames);
        r.healthScore = std::clamp(100.0 * (1.0 - errRatio), 0.0, 100.0);
    } else {
        r.healthScore = 100.0;
    }
    r.earliestDateTime = earliestDate_;
    r.scenes = scenes_;
    r.errorEvents = errorEvents_;
    r.timeline = GetLiveTimeline(maxTimelineBuckets);
    return r;
}

bool DvAnalyzer::ExportDvRescueXml(const TapeHealthReport& r, const std::wstring& xmlPath) {
    std::ofstream f(xmlPath, std::ios::out | std::ios::trunc);
    if (!f.is_open()) return false;

    f << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    f << "<dvrescue xmlns=\"https://mediaarea.net/dvrescue\" version=\"1.0\">\n";
    f << "  <creator>\n";
    f << "    <program>MiniDV Transfer (Re-imagined WinDV)</program>\n";
    f << "    <version>1.0.0</version>\n";
    f << "  </creator>\n";
    f << "  <media ref=\"" << XmlEscape(WideToUtf8Simple(r.sourceFile)) << "\" format=\""
      << XmlEscape(TapeFormatName(r.format)) << "\" standard=\""
      << XmlEscape(VideoStandardName(r.standard)) << "\">\n";
    f << "    <summary total_frames=\"" << r.totalFrames
      << "\" clean_frames=\"" << r.cleanFrames
      << "\" error_frames=\"" << r.errorFrames
      << "\" blank_frames=\"" << r.blankFrames
      << "\" concealed_blocks=\"" << r.totalConcealedBlocks
      << "\" audio_errors=\"" << r.totalAudioErrors
      << "\" timecode_breaks=\"" << r.timecodeBreaks
      << "\" health_score=\"" << std::fixed << std::setprecision(2) << r.healthScore << "\" />\n";
    f << "    <scenes count=\"" << r.scenes.size() << "\">\n";
    for (const auto& s : r.scenes) {
        f << "      <scene index=\"" << s.sceneIndex
          << "\" start_frame=\"" << s.startFrame
          << "\" end_frame=\"" << s.endFrame
          << "\" start_tc=\"" << XmlEscape(s.startTimecode.ToString())
          << "\" end_tc=\"" << XmlEscape(s.endTimecode.ToString())
          << "\" rec_datetime=\"" << XmlEscape(s.recDateTime.ToDisplayString())
          << "\" reason=\"" << XmlEscape(s.splitReason)
          << "\" error_frames=\"" << s.errorFrames
          << "\" />\n";
    }
    f << "    </scenes>\n";
    f << "    <frames_with_errors count=\"" << r.errorEvents.size() << "\">\n";
    for (const auto& e : r.errorEvents) {
        f << "      <frame n=\"" << e.frameIndex
          << "\" tc=\"" << XmlEscape(e.timecode.ToString())
          << "\" rdt=\"" << XmlEscape(e.recDateTime.ToDisplayString())
          << "\" sta_concealed=\"" << e.concealedBlocks
          << "\" aud_errors=\"" << e.audioErrors << "\">"
          << XmlEscape(e.description) << "</frame>\n";
    }
    f << "    </frames_with_errors>\n";
    f << "  </media>\n";
    f << "</dvrescue>\n";
    return true;
}

bool DvAnalyzer::ExportJsonReport(const TapeHealthReport& r, const std::wstring& jsonPath) {
    std::ofstream f(jsonPath, std::ios::out | std::ios::trunc);
    if (!f.is_open()) return false;

    f << "{\n";
    f << "  \"generator\": \"MiniDV Transfer (Re-imagined WinDV) 1.0\",\n";
    f << "  \"sourceFile\": \"" << JsonEscape(WideToUtf8Simple(r.sourceFile)) << "\",\n";
    f << "  \"videoStandard\": \"" << JsonEscape(VideoStandardName(r.standard)) << "\",\n";
    f << "  \"tapeFormat\": \"" << JsonEscape(TapeFormatName(r.format)) << "\",\n";
    f << "  \"earliestRecordingDate\": \"" << JsonEscape(r.earliestDateTime.ToDisplayString()) << "\",\n";
    f << "  \"totalFrames\": " << r.totalFrames << ",\n";
    f << "  \"cleanFrames\": " << r.cleanFrames << ",\n";
    f << "  \"errorFrames\": " << r.errorFrames << ",\n";
    f << "  \"blankFrames\": " << r.blankFrames << ",\n";
    f << "  \"totalConcealedBlocks\": " << r.totalConcealedBlocks << ",\n";
    f << "  \"totalAudioErrors\": " << r.totalAudioErrors << ",\n";
    f << "  \"timecodeBreaks\": " << r.timecodeBreaks << ",\n";
    f << "  \"durationSeconds\": " << std::fixed << std::setprecision(2) << r.durationSeconds << ",\n";
    f << "  \"healthScore\": " << std::fixed << std::setprecision(2) << r.healthScore << ",\n";
    f << "  \"scenes\": [\n";
    for (size_t i = 0; i < r.scenes.size(); ++i) {
        const auto& s = r.scenes[i];
        f << "    {\"index\": " << s.sceneIndex
          << ", \"startFrame\": " << s.startFrame
          << ", \"endFrame\": " << s.endFrame
          << ", \"startTimecode\": \"" << JsonEscape(s.startTimecode.ToString()) << "\""
          << ", \"endTimecode\": \"" << JsonEscape(s.endTimecode.ToString()) << "\""
          << ", \"recordingDateTime\": \"" << JsonEscape(s.recDateTime.ToDisplayString()) << "\""
          << ", \"splitReason\": \"" << JsonEscape(s.splitReason) << "\""
          << ", \"errorFrames\": " << s.errorFrames
          << ", \"outputPath\": \"" << JsonEscape(WideToUtf8Simple(s.outputPath)) << "\"}"
          << (i + 1 < r.scenes.size() ? "," : "") << "\n";
    }
    f << "  ]\n";
    f << "}\n";
    return true;
}

} // namespace dv
