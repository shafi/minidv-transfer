#pragma once

#include "dv_types.h"
#include "config.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace dv {

struct GooglePhotosUploadResult {
    bool success = false;
    int uploadedCount = 0;
    int skippedCount = 0;
    int failedCount = 0;
    std::string albumId;
    std::wstring errorMessage;
};

class GooglePhotosClient {
public:
    using ProgressCallback = std::function<void(double progress01, const std::wstring& statusMsg)>;
    using LogCallback = std::function<void(const std::wstring& msg, bool isError)>;

    static constexpr const char* kUploadScope =
        "https://www.googleapis.com/auth/photoslibrary.appendonly "
        "https://www.googleapis.com/auth/photoslibrary.readonly.appcreateddata";

    // Token persistence (DPAPI-encrypted refresh token in %LOCALAPPDATA%\MiniDVTransfer\gphotos_token.dat)
    static std::wstring TokenFilePath();
    static bool HasSavedCredentials();
    static void SignOut();

    // Testable helpers
    static bool ImportClientSecretsJson(
        const std::wstring& jsonPath,
        std::wstring& outClientId,
        std::wstring& outClientSecret,
        std::wstring& outError);

    static std::string ProtectTokenToBase64(const std::string& plain);
    static std::string UnprotectTokenFromBase64(const std::string& b64);
    static bool GeneratePkcePair(std::string& outVerifier, std::string& outChallenge);
    static std::string FormatUtcIso8601(const DvDateTime& dt);
    static std::string BuildBatchCreateJson(
        const std::string& albumId,
        const std::string& uploadToken,
        const std::string& fileName,
        const std::string& description);
    static std::wstring FindFfmpegExecutable(const std::wstring& configuredPath);

    // OAuth 2.0 + PKCE Interactive Browser Flow with Loopback HTTP Server
    static bool AuthorizeInteractive(
        const std::wstring& clientId,
        const std::wstring& clientSecret,
        const std::function<void(const std::wstring&)>& onStatus,
        const std::atomic<bool>& cancelFlag,
        std::wstring& outError);

    // Refresh access token using saved DPAPI refresh token
    static bool RefreshAccessToken(
        const std::wstring& clientId,
        const std::wstring& clientSecret,
        std::string& outAccessToken,
        std::wstring& outError);

    // Google Photos Library API operations
    static bool CreateAlbum(
        const std::string& accessToken,
        const std::string& title,
        std::string& outAlbumId,
        std::wstring& outError);

    static bool FindOrCreateAlbum(
        const std::string& accessToken,
        const std::string& title,
        std::string& outAlbumId,
        bool& outCreatedNew,
        std::wstring& outError);

    static bool UploadFileResumable(
        const std::string& accessToken,
        const std::wstring& filePath,
        const std::string& mimeType,
        const std::string& uploadFileName,
        std::string& outUploadToken,
        const std::function<void(uint64_t bytesSent, uint64_t totalBytes)>& onBytes,
        const std::atomic<bool>& cancelFlag,
        std::wstring& outError);

    static bool BatchCreateMediaItem(
        const std::string& accessToken,
        const std::string& albumId,
        const std::string& uploadToken,
        const std::string& fileName,
        const std::string& description,
        std::wstring& outError);

    static bool TranscodeSceneToMp4(
        const std::wstring& ffmpegExe,
        const std::wstring& inputAvi,
        const std::wstring& outputMp4,
        const DvDateTime& recDateTime,
        const std::atomic<bool>& cancelFlag,
        std::wstring& outError);

    // High-level orchestrator for uploading split scene clips to Google Photos
    static GooglePhotosUploadResult UploadScenes(
        const CaptureConfig& config,
        const std::wstring& albumTitle,
        const std::vector<SceneSegment>& scenes,
        ProgressCallback onProgress,
        LogCallback onLog,
        const std::atomic<bool>& cancelFlag);
};

} // namespace dv
