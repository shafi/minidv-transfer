#include "config.h"
#include <shlobj.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <iomanip>

namespace dv {

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

static std::wstring SanitizeFilenamePart(const std::wstring& in) {
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*') {
            out.push_back(L'_');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && (out.back() == L'.' || out.back() == L' ')) out.pop_back();
    if (out.empty()) out = L"Capture";
    return out;
}

std::wstring CaptureConfig::DefaultCaptureFolder() {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &path)) && path) {
        std::wstring result = std::wstring(path) + L"\\MiniDV_Captures";
        CoTaskMemFree(path);
        return result;
    }
    return L"C:\\MiniDV_Captures";
}

std::wstring CaptureConfig::DefaultConfigPath() {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)) && path) {
        std::wstring dir = std::wstring(path) + L"\\MiniDVTransfer";
        CoTaskMemFree(path);
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\settings.ini";
    }
    return L"minidv_settings.ini";
}

static void ReplaceAll(std::wstring& str, const std::wstring& from, const std::wstring& to) {
    size_t pos = 0;
    while ((pos = str.find(from, pos)) != std::wstring::npos) {
        str.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::wstring CaptureConfig::FormatOutputFilename(
    const DvDateTime& dt,
    int clipIndex,
    bool isMaster,
    ContainerFormat fmt) const
{
    std::wstring ext = L".avi";
    if (fmt == ContainerFormat::RawDv) ext = L".dv";
    else if (fmt == ContainerFormat::Mpeg2Ts) ext = L".m2t";

    std::wstring base = SanitizeFilenamePart(baseFilename);
    if (isMaster) {
        std::wstring name = base + L"_MASTER";
        if (dt.valid) {
            name += L"_" + Utf8ToWide(dt.ToFilenameDate());
        }
        return name + ext;
    }

    std::wstring result = filenameTemplate.empty() ? L"{base}_{date}_{time}" : filenameTemplate;

    wchar_t idxBuf[16];
    swprintf_s(idxBuf, L"%03d", clipIndex);

    ReplaceAll(result, L"{base}", base);
    ReplaceAll(result, L"{index}", idxBuf);

    if (dt.valid) {
        ReplaceAll(result, L"{date}", Utf8ToWide(dt.ToFilenameDate()));
        ReplaceAll(result, L"{time}", Utf8ToWide(dt.ToFilenameTime()));
    } else {
        ReplaceAll(result, L"{date}", L"undated");
        ReplaceAll(result, L"{time}", idxBuf);
    }

    // Collapse double underscores or trailing dots (specifically avoiding classic WinDV's extra dots)
    result = SanitizeFilenamePart(result);
    if (result.find(idxBuf) == std::wstring::npos && !dt.valid) {
        result += L"_" + std::wstring(idxBuf);
    }
    return result + ext;
}

bool CaptureConfig::Save(const std::wstring& path) const {
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f.is_open()) return false;

    f << "outputFolder=" << WideToUtf8(outputFolder) << "\n";
    f << "baseFilename=" << WideToUtf8(baseFilename) << "\n";
    f << "filenameTemplate=" << WideToUtf8(filenameTemplate) << "\n";
    f << "createTapeSubfolder=" << (createTapeSubfolder ? 1 : 0) << "\n";
    f << "containerFormat=" << static_cast<int>(containerFormat) << "\n";
    f << "discontinuityThresholdSec=" << discontinuityThresholdSec << "\n";
    f << "maxAviFrames=" << maxAviFrames << "\n";
    f << "everyNthFrame=" << everyNthFrame << "\n";
    f << "ringBufferFrames=" << ringBufferFrames << "\n";
    f << "enableDeviceControl=" << (enableDeviceControl ? 1 : 0) << "\n";
    f << "enableLivePreview=" << (enableLivePreview ? 1 : 0) << "\n";
    f << "showOsdOverlay=" << (showOsdOverlay ? 1 : 0) << "\n";
    f << "aspectOverride=" << static_cast<int>(aspectOverride) << "\n";
    f << "deinterlace=" << static_cast<int>(deinterlace) << "\n";
    f << "autoRewindBeforeCapture=" << (autoRewindBeforeCapture ? 1 : 0) << "\n";
    f << "signalLockProbeBeforeCapture=" << (signalLockProbeBeforeCapture ? 1 : 0) << "\n";
    f << "rideThroughBlankTape=" << (rideThroughBlankTape ? 1 : 0) << "\n";
    f << "endOfTapeBlankTimeoutSec=" << endOfTapeBlankTimeoutSec << "\n";
    f << "applyRecordingDateTimestamp=" << (applyRecordingDateTimestamp ? 1 : 0) << "\n";
    f << "runErrorAnalysisReport=" << (runErrorAnalysisReport ? 1 : 0) << "\n";
    f << "autoSplitScenesAfterMaster=" << (autoSplitScenesAfterMaster ? 1 : 0) << "\n";
    f << "autoRewindOnComplete=" << (autoRewindOnComplete ? 1 : 0) << "\n";
    f << "prefer4ChannelAudio=" << (prefer4ChannelAudio ? 1 : 0) << "\n";
    f << "uploadScenesToGooglePhotos=" << (uploadScenesToGooglePhotos ? 1 : 0) << "\n";
    f << "googlePhotosCreateAlbum=" << (googlePhotosCreateAlbum ? 1 : 0) << "\n";
    f << "googlePhotosAlbumName=" << WideToUtf8(googlePhotosAlbumName) << "\n";
    f << "googlePhotosTranscodeMp4=" << (googlePhotosTranscodeMp4 ? 1 : 0) << "\n";
    f << "googleClientId=" << WideToUtf8(googleClientId) << "\n";
    f << "googleClientSecret=" << WideToUtf8(googleClientSecret) << "\n";
    f << "ffmpegPath=" << WideToUtf8(ffmpegPath) << "\n";
    f << "vhsTapeName=" << WideToUtf8(vhsTapeName) << "\n";
    f << "vhsManualDate=" << WideToUtf8(vhsManualDate) << "\n";
    f << "vhsOutputFormat=" << vhsOutputFormat << "\n";
    f << "vhsVideoStandard=" << vhsVideoStandard << "\n";
    f << "vhsInputType=" << vhsInputType << "\n";
    f << "vhsQualityPreset=" << vhsQualityPreset << "\n";
    f << "vhsAutoStopMinutes=" << vhsAutoStopMinutes << "\n";
    f << "vhsDeinterlace=" << (vhsDeinterlace ? 1 : 0) << "\n";
    f << "vhsOverscanMask=" << (vhsOverscanMask ? 1 : 0) << "\n";
    f << "vhsMonitorAudio=" << (vhsMonitorAudio ? 1 : 0) << "\n";
    f << "vhsAutoStopBlueScreen=" << (vhsAutoStopBlueScreen ? 1 : 0) << "\n";
    f << "vhsUploadToGooglePhotos=" << (vhsUploadToGooglePhotos ? 1 : 0) << "\n";
    f << "vhsAutoSplitScenes=" << (vhsAutoSplitScenes ? 1 : 0) << "\n";
    f << "vhsSceneSensitivity=" << vhsSceneSensitivity << "\n";
    f << "vhsSceneMinSeconds=" << vhsSceneMinSeconds << "\n";
    f << "vhsColorRange=" << vhsColorRange << "\n";
    f << "vhsBrightness=" << vhsBrightness << "\n";
    f << "vhsContrast=" << vhsContrast << "\n";
    f << "vhsSaturation=" << vhsSaturation << "\n";
    f << "vhsHue=" << vhsHue << "\n";
    f << "enableMcpServer=" << (enableMcpServer ? 1 : 0) << "\n";
    f << "mcpServerPort=" << mcpServerPort << "\n";
    f << "simulatorPal=" << (simulatorPal ? 1 : 0) << "\n";
    f << "simulatorDurationSec=" << simulatorDurationSec << "\n";
    return true;
}

bool CaptureConfig::Load(const std::wstring& path) {
    if (outputFolder.empty()) outputFolder = DefaultCaptureFolder();
    std::ifstream f(path);
    if (!f.is_open()) return false;

    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        auto asInt = [&]() { try { return std::stoi(val); } catch (...) { return 0; } };
        auto asU64 = [&]() { try { return std::stoull(val); } catch (...) { return 0ULL; } };

        if (key == "outputFolder" && !val.empty()) outputFolder = Utf8ToWide(val);
        else if (key == "baseFilename" && !val.empty()) baseFilename = Utf8ToWide(val);
        else if (key == "filenameTemplate" && !val.empty()) filenameTemplate = Utf8ToWide(val);
        else if (key == "createTapeSubfolder") createTapeSubfolder = (asInt() != 0);
        else if (key == "containerFormat") containerFormat = static_cast<ContainerFormat>(std::clamp(asInt(), 0, 3));
        else if (key == "discontinuityThresholdSec") discontinuityThresholdSec = std::clamp(asInt(), 0, 3600);
        else if (key == "maxAviFrames") maxAviFrames = std::clamp(asU64(), 100ULL, 10000000ULL);
        else if (key == "everyNthFrame") everyNthFrame = std::clamp(asInt(), 1, 1000);
        else if (key == "ringBufferFrames") ringBufferFrames = std::clamp(asInt(), 32, 2048);
        else if (key == "enableDeviceControl") enableDeviceControl = (asInt() != 0);
        else if (key == "enableLivePreview") enableLivePreview = (asInt() != 0);
        else if (key == "showOsdOverlay") showOsdOverlay = (asInt() != 0);
        else if (key == "aspectOverride") aspectOverride = static_cast<AspectOverride>(std::clamp(asInt(), 0, 2));
        else if (key == "deinterlace") deinterlace = static_cast<DeinterlaceMode>(std::clamp(asInt(), 0, 2));
        else if (key == "autoRewindBeforeCapture") autoRewindBeforeCapture = (asInt() != 0);
        else if (key == "signalLockProbeBeforeCapture") signalLockProbeBeforeCapture = (asInt() != 0);
        else if (key == "rideThroughBlankTape") rideThroughBlankTape = (asInt() != 0);
        else if (key == "endOfTapeBlankTimeoutSec") endOfTapeBlankTimeoutSec = std::clamp(asInt(), 3, 120);
        else if (key == "applyRecordingDateTimestamp") applyRecordingDateTimestamp = (asInt() != 0);
        else if (key == "runErrorAnalysisReport") runErrorAnalysisReport = (asInt() != 0);
        else if (key == "autoSplitScenesAfterMaster") autoSplitScenesAfterMaster = (asInt() != 0);
        else if (key == "autoRewindOnComplete") autoRewindOnComplete = (asInt() != 0);
        else if (key == "prefer4ChannelAudio") prefer4ChannelAudio = (asInt() != 0);
        else if (key == "uploadScenesToGooglePhotos") uploadScenesToGooglePhotos = (asInt() != 0);
        else if (key == "googlePhotosCreateAlbum") googlePhotosCreateAlbum = (asInt() != 0);
        else if (key == "googlePhotosAlbumName") googlePhotosAlbumName = Utf8ToWide(val);
        else if (key == "googlePhotosTranscodeMp4") googlePhotosTranscodeMp4 = (asInt() != 0);
        else if (key == "googleClientId") googleClientId = Utf8ToWide(val);
        else if (key == "googleClientSecret") googleClientSecret = Utf8ToWide(val);
        else if (key == "ffmpegPath") ffmpegPath = Utf8ToWide(val);
        else if (key == "vhsTapeName" && !val.empty()) vhsTapeName = Utf8ToWide(val);
        else if (key == "vhsManualDate") vhsManualDate = Utf8ToWide(val);
        else if (key == "vhsOutputFormat") vhsOutputFormat = std::clamp(asInt(), 0, 1);
        else if (key == "vhsVideoStandard") vhsVideoStandard = std::clamp(asInt(), 0, 2);
        else if (key == "vhsInputType") vhsInputType = std::clamp(asInt(), 0, 1);
        else if (key == "vhsQualityPreset") vhsQualityPreset = std::clamp(asInt(), 0, 2);
        else if (key == "vhsAutoStopMinutes") vhsAutoStopMinutes = std::clamp(asInt(), 0, 360);
        else if (key == "vhsDeinterlace") vhsDeinterlace = (asInt() != 0);
        else if (key == "vhsOverscanMask") vhsOverscanMask = (asInt() != 0);
        else if (key == "vhsMonitorAudio") vhsMonitorAudio = (asInt() != 0);
        else if (key == "vhsAutoStopBlueScreen") vhsAutoStopBlueScreen = (asInt() != 0);
        else if (key == "vhsUploadToGooglePhotos") vhsUploadToGooglePhotos = (asInt() != 0);
        else if (key == "vhsAutoSplitScenes") vhsAutoSplitScenes = (asInt() != 0);
        else if (key == "vhsSceneSensitivity") vhsSceneSensitivity = std::clamp(asInt(), 0, 2);
        else if (key == "vhsSceneMinSeconds") vhsSceneMinSeconds = std::clamp(asInt(), 1, 300);
        else if (key == "vhsColorRange") vhsColorRange = std::clamp(asInt(), 0, 1);
        else if (key == "vhsBrightness") vhsBrightness = std::clamp(asInt(), -50, 50);
        else if (key == "vhsContrast") vhsContrast = std::clamp(asInt(), -50, 50);
        else if (key == "vhsSaturation") vhsSaturation = std::clamp(asInt(), -50, 50);
        else if (key == "vhsHue") vhsHue = std::clamp(asInt(), -50, 50);
        else if (key == "enableMcpServer") enableMcpServer = (asInt() != 0);
        else if (key == "mcpServerPort") mcpServerPort = std::clamp(asInt(), 1024, 65535);
        else if (key == "simulatorPal") simulatorPal = (asInt() != 0);
        else if (key == "simulatorDurationSec") simulatorDurationSec = std::clamp(asInt(), 5, 300);
    }
    return true;
}

} // namespace dv
