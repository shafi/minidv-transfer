#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <shellapi.h>

#include "google_photos.h"
#include "avi_writer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace dv {

namespace {

std::string WideToUtf8Gp(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], sz, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideGp(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

std::string JsonEscapeGp(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string UrlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

std::string UrlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            unsigned int val = 0;
            if (sscanf_s(s.substr(i + 1, 2).c_str(), "%2x", &val) == 1) {
                out.push_back(static_cast<char>(val));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string Base64UrlEncode(const uint8_t* data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kTbl[(v >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kTbl[v & 0x3F]);
    }
    return out;
}

// Extract a simple JSON string field value `"key": "value"` starting from `searchFrom`
bool ExtractJsonStringField(const std::string& json, const std::string& key, std::string& outVal, size_t searchFrom = 0) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle, searchFrom);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size() || json[pos] != '"') return false;
    pos++;

    std::string val;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') {
            outVal = val;
            return true;
        }
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
            case '"':  val.push_back('"'); break;
            case '\\': val.push_back('\\'); break;
            case '/':  val.push_back('/'); break;
            case 'n':  val.push_back('\n'); break;
            case 'r':  val.push_back('\r'); break;
            case 't':  val.push_back('\t'); break;
            default:   val.push_back(esc); break;
            }
        } else {
            val.push_back(c);
        }
    }
    return false;
}

struct HttpResponse {
    DWORD statusCode = 0;
    std::string body;
    std::wstring uploadUrl;
    std::wstring uploadStatus;
    uint64_t chunkGranularity = 0;
};

bool WinHttpRequestSimple(
    const std::wstring& host,
    INTERNET_PORT port,
    bool useHttps,
    const std::wstring& method,
    const std::wstring& pathAndQuery,
    const std::wstring& extraHeaders,
    const void* bodyData,
    DWORD bodySize,
    HttpResponse& outResp,
    std::wstring& outErr)
{
    outResp = HttpResponse{};
    HINTERNET hSession = WinHttpOpen(L"MiniDVTransfer/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        outErr = L"WinHttpOpen failed (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    WinHttpSetTimeouts(hSession, 15000, 15000, 60000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) {
        outErr = L"WinHttpConnect failed (" + std::to_wstring(GetLastError()) + L")";
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD flags = useHttps ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, method.c_str(), pathAndQuery.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        outErr = L"WinHttpOpenRequest failed (" + std::to_wstring(GetLastError()) + L")";
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    const wchar_t* hdrs = extraHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extraHeaders.c_str();
    DWORD hdrLen = extraHeaders.empty() ? 0 : static_cast<DWORD>(extraHeaders.size());
    BOOL ok = WinHttpSendRequest(hRequest, hdrs, hdrLen,
        const_cast<void*>(bodyData), bodySize, bodySize, 0);
    if (!ok || !WinHttpReceiveResponse(hRequest, nullptr)) {
        outErr = L"HTTP request failed (" + std::to_wstring(GetLastError()) + L")";
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD statusSize = sizeof(outResp.statusCode);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &outResp.statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

    auto queryHeaderStr = [&](const wchar_t* name) -> std::wstring {
        DWORD len = 0;
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CUSTOM, name, nullptr, &len, WINHTTP_NO_HEADER_INDEX);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
            std::wstring buf(len / sizeof(wchar_t), L'\0');
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CUSTOM, name, &buf[0], &len, WINHTTP_NO_HEADER_INDEX)) {
                while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
                return buf;
            }
        }
        return {};
    };

    outResp.uploadUrl = queryHeaderStr(L"X-Goog-Upload-URL");
    outResp.uploadStatus = queryHeaderStr(L"X-Goog-Upload-Status");
    std::wstring granStr = queryHeaderStr(L"X-Goog-Upload-Chunk-Granularity");
    if (!granStr.empty()) {
        try { outResp.chunkGranularity = std::stoull(granStr); } catch (...) {}
    }

    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
        size_t oldSize = outResp.body.size();
        outResp.body.resize(oldSize + avail);
        DWORD readBytes = 0;
        if (!WinHttpReadData(hRequest, &outResp.body[oldSize], avail, &readBytes)) break;
        outResp.body.resize(oldSize + readBytes);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

bool SaveRefreshToken(const std::string& refreshToken) {
    if (refreshToken.empty()) return false;
    std::string b64 = GooglePhotosClient::ProtectTokenToBase64(refreshToken);
    if (b64.empty()) return false;

    std::wstring p = GooglePhotosClient::TokenFilePath();
    auto slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) EnsureDirectoryExists(p.substr(0, slash));

    std::ofstream f(p, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!f.is_open()) return false;
    f.write(b64.data(), static_cast<std::streamsize>(b64.size()));
    return f.good();
}

std::string LoadRefreshToken() {
    std::ifstream f(GooglePhotosClient::TokenFilePath(), std::ios::in | std::ios::binary);
    if (!f.is_open()) return {};
    std::ostringstream oss;
    oss << f.rdbuf();
    return GooglePhotosClient::UnprotectTokenFromBase64(oss.str());
}

std::wstring FileNameFromPath(const std::wstring& path) {
    auto slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? path : path.substr(slash + 1);
}

std::wstring ExtensionLower(const std::wstring& path) {
    auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return {};
    std::wstring ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    return ext;
}

} // namespace

std::wstring GooglePhotosClient::TokenFilePath() {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)) && path) {
        std::wstring dir = std::wstring(path) + L"\\MiniDVTransfer";
        CoTaskMemFree(path);
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\gphotos_token.dat";
    }
    return L"gphotos_token.dat";
}

bool GooglePhotosClient::HasSavedCredentials() {
    return !LoadRefreshToken().empty();
}

void GooglePhotosClient::SignOut() {
    DeleteFileW(TokenFilePath().c_str());
}

std::string GooglePhotosClient::ProtectTokenToBase64(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    inBlob.cbData = static_cast<DWORD>(plain.size());
    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, L"MiniDVTransferGooglePhotos", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return {};
    }

    DWORD b64Len = 0;
    CryptBinaryToStringA(outBlob.pbData, outBlob.cbData,
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &b64Len);
    std::string out(b64Len, '\0');
    if (b64Len > 0) {
        CryptBinaryToStringA(outBlob.pbData, outBlob.cbData,
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &out[0], &b64Len);
        while (!out.empty() && out.back() == '\0') out.pop_back();
    }
    LocalFree(outBlob.pbData);
    return out;
}

std::string GooglePhotosClient::UnprotectTokenFromBase64(const std::string& b64) {
    if (b64.empty()) return {};
    DWORD binLen = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()),
                              CRYPT_STRING_BASE64, nullptr, &binLen, nullptr, nullptr) || binLen == 0) {
        return {};
    }
    std::vector<BYTE> bin(binLen);
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()),
                              CRYPT_STRING_BASE64, bin.data(), &binLen, nullptr, nullptr)) {
        return {};
    }

    DATA_BLOB inBlob{ binLen, bin.data() };
    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return {};
    }
    std::string plain(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    LocalFree(outBlob.pbData);
    return plain;
}

bool GooglePhotosClient::GeneratePkcePair(std::string& outVerifier, std::string& outChallenge) {
    std::array<uint8_t, 32> rnd{};
    if (BCryptGenRandom(nullptr, rnd.data(), static_cast<ULONG>(rnd.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return false;
    }
    outVerifier = Base64UrlEncode(rnd.data(), rnd.size());

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;

    std::array<uint8_t, 32> digest{};
    bool ok = false;
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(outVerifier.data())),
                           static_cast<ULONG>(outVerifier.size()), 0) == 0 &&
            BCryptFinishHash(hHash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
            outChallenge = Base64UrlEncode(digest.data(), digest.size());
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool GooglePhotosClient::ImportClientSecretsJson(
    const std::wstring& jsonPath,
    std::wstring& outClientId,
    std::wstring& outClientSecret,
    std::wstring& outError)
{
    std::ifstream f(jsonPath, std::ios::in | std::ios::binary);
    if (!f.is_open()) {
        outError = L"Could not open client_secret JSON file.";
        return false;
    }
    std::ostringstream oss;
    oss << f.rdbuf();
    std::string json = oss.str();

    size_t startPos = json.find("\"installed\"");
    if (startPos == std::string::npos) startPos = json.find("\"web\"");
    if (startPos == std::string::npos) startPos = 0;

    std::string cid, csec;
    if (!ExtractJsonStringField(json, "client_id", cid, startPos) || cid.empty()) {
        outError = L"JSON file does not contain a valid OAuth \"client_id\".";
        return false;
    }
    // client_secret is optional for some public desktop OAuth clients, though standard Desktop apps include it
    ExtractJsonStringField(json, "client_secret", csec, startPos);

    outClientId = Utf8ToWideGp(cid);
    outClientSecret = Utf8ToWideGp(csec);
    return true;
}

std::string GooglePhotosClient::FormatUtcIso8601(const DvDateTime& dt) {
    if (!dt.valid || dt.year < 1980 || dt.year > 2099) return {};
    SYSTEMTIME localSt{};
    localSt.wYear = static_cast<WORD>(dt.year);
    localSt.wMonth = static_cast<WORD>(dt.month);
    localSt.wDay = static_cast<WORD>(dt.day);
    localSt.wHour = static_cast<WORD>(dt.hour);
    localSt.wMinute = static_cast<WORD>(dt.minute);
    localSt.wSecond = static_cast<WORD>(dt.second);

    SYSTEMTIME utcSt{};
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &localSt, &utcSt)) {
        utcSt = localSt;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
        utcSt.wYear, utcSt.wMonth, utcSt.wDay, utcSt.wHour, utcSt.wMinute, utcSt.wSecond);
    return buf;
}

std::string GooglePhotosClient::BuildBatchCreateJson(
    const std::string& albumId,
    const std::string& uploadToken,
    const std::string& fileName,
    const std::string& description)
{
    std::ostringstream oss;
    oss << "{";
    if (!albumId.empty()) {
        oss << "\"albumId\":\"" << JsonEscapeGp(albumId) << "\",";
    }
    oss << "\"newMediaItems\":[{";
    if (!description.empty()) {
        oss << "\"description\":\"" << JsonEscapeGp(description) << "\",";
    }
    oss << "\"simpleMediaItem\":{\"fileName\":\"" << JsonEscapeGp(fileName)
        << "\",\"uploadToken\":\"" << JsonEscapeGp(uploadToken) << "\"}}]}";
    return oss.str();
}

std::wstring GooglePhotosClient::FindFfmpegExecutable(const std::wstring& configuredPath) {
    if (!configuredPath.empty() && GetFileAttributesW(configuredPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return configuredPath;
    }
    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        return found;
    }
    return {};
}

bool GooglePhotosClient::AuthorizeInteractive(
    const std::wstring& clientId,
    const std::wstring& clientSecret,
    const std::function<void(const std::wstring&)>& onStatus,
    const std::atomic<bool>& cancelFlag,
    std::wstring& outError)
{
    if (clientId.empty()) {
        outError = L"Import your Google OAuth client_secret.json first.";
        return false;
    }

    std::string verifier, challenge;
    if (!GeneratePkcePair(verifier, challenge)) {
        outError = L"Failed to generate PKCE security challenge.";
        return false;
    }

    std::array<uint8_t, 16> stateBytes{};
    BCryptGenRandom(nullptr, stateBytes.data(), static_cast<ULONG>(stateBytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    std::string expectedState = Base64UrlEncode(stateBytes.data(), stateBytes.size());

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        outError = L"WSAStartup failed.";
        return false;
    }

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        WSACleanup();
        outError = L"Could not open local OAuth loopback socket.";
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listenSock, 4) != 0) {
        closesocket(listenSock);
        WSACleanup();
        outError = L"Failed to bind local OAuth callback port.";
        return false;
    }

    int addrLen = sizeof(addr);
    getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen);
    int port = ntohs(addr.sin_port);
    std::string redirectUri = "http://127.0.0.1:" + std::to_string(port) + "/callback";

    std::string authUrl = "https://accounts.google.com/o/oauth2/v2/auth?"
        "client_id=" + UrlEncode(WideToUtf8Gp(clientId)) +
        "&redirect_uri=" + UrlEncode(redirectUri) +
        "&response_type=code" +
        "&scope=" + UrlEncode(kUploadScope) +
        "&access_type=offline&prompt=consent" +
        "&code_challenge=" + UrlEncode(challenge) +
        "&code_challenge_method=S256" +
        "&state=" + UrlEncode(expectedState);

    if (onStatus) onStatus(L"Opening browser for Google Photos sign-in...");
    ShellExecuteW(nullptr, L"open", Utf8ToWideGp(authUrl).c_str(), nullptr, nullptr, SW_SHOWNORMAL);

    std::string authCode;
    std::string oauthErr;
    auto startWait = std::chrono::steady_clock::now();

    while (!cancelFlag.load()) {
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startWait).count();
        if (elapsed > 180.0) {
            oauthErr = "Timed out waiting for Google sign-in in browser (180s).";
            break;
        }

        fd_set readSet{};
        FD_ZERO(&readSet);
        FD_SET(listenSock, &readSet);
        timeval tv{ 0, 200000 }; // 200ms
        int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        SOCKET clientSock = accept(listenSock, nullptr, nullptr);
        if (clientSock == INVALID_SOCKET) continue;

        char reqBuf[4096]{};
        int n = recv(clientSock, reqBuf, sizeof(reqBuf) - 1, 0);
        std::string req(n > 0 ? reqBuf : "");

        // Ignore favicon requests
        if (req.find("GET /callback") == std::string::npos) {
            const char* notFound = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            send(clientSock, notFound, static_cast<int>(std::strlen(notFound)), 0);
            closesocket(clientSock);
            continue;
        }

        // Parse query string
        size_t qPos = req.find('?');
        size_t spPos = req.find(' ', qPos == std::string::npos ? 0 : qPos);
        std::string query = (qPos != std::string::npos && spPos != std::string::npos)
            ? req.substr(qPos + 1, spPos - qPos - 1) : "";

        auto getParam = [&](const std::string& key) -> std::string {
            size_t p = 0;
            while (p < query.size()) {
                size_t amp = query.find('&', p);
                std::string pair = (amp == std::string::npos) ? query.substr(p) : query.substr(p, amp - p);
                size_t eq = pair.find('=');
                if (eq != std::string::npos && pair.substr(0, eq) == key) {
                    return UrlDecode(pair.substr(eq + 1));
                }
                if (amp == std::string::npos) break;
                p = amp + 1;
            }
            return {};
        };

        std::string code = getParam("code");
        std::string state = getParam("state");
        std::string errParam = getParam("error");

        std::string htmlBody;
        if (!errParam.empty()) {
            oauthErr = "Google sign-in denied: " + errParam;
            htmlBody = "<html><body style='font-family:Segoe UI,sans-serif;background:#0f1117;color:#f1f5f9;padding:40px'>"
                       "<h2>Authorization Cancelled</h2><p>You may close this tab and return to MiniDV Transfer.</p></body></html>";
        } else if (state != expectedState || code.empty()) {
            oauthErr = "Invalid OAuth state or missing authorization code.";
            htmlBody = "<html><body style='font-family:Segoe UI,sans-serif;background:#0f1117;color:#f1f5f9;padding:40px'>"
                       "<h2>Authorization Failed</h2><p>State mismatch. Please try signing in again.</p></body></html>";
        } else {
            authCode = code;
            htmlBody = "<html><body style='font-family:Segoe UI,sans-serif;background:#0f1117;color:#f1f5f9;padding:40px'>"
                       "<h2 style='color:#10b981'>MiniDV Transfer Connected to Google Photos</h2>"
                       "<p>Authorization succeeded. You can close this browser tab and return to the app.</p></body></html>";
        }

        std::ostringstream httpResp;
        httpResp << "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 << "Connection: close\r\nContent-Length: " << htmlBody.size() << "\r\n\r\n" << htmlBody;
        std::string respStr = httpResp.str();
        send(clientSock, respStr.data(), static_cast<int>(respStr.size()), 0);
        closesocket(clientSock);
        break;
    }

    closesocket(listenSock);
    WSACleanup();

    if (cancelFlag.load()) {
        outError = L"Google sign-in cancelled.";
        return false;
    }
    if (authCode.empty()) {
        outError = Utf8ToWideGp(oauthErr.empty() ? "No authorization code received." : oauthErr);
        return false;
    }

    if (onStatus) onStatus(L"Exchanging authorization code for refresh token...");

    std::string form =
        "code=" + UrlEncode(authCode) +
        "&client_id=" + UrlEncode(WideToUtf8Gp(clientId)) +
        (clientSecret.empty() ? "" : ("&client_secret=" + UrlEncode(WideToUtf8Gp(clientSecret)))) +
        "&redirect_uri=" + UrlEncode(redirectUri) +
        "&code_verifier=" + UrlEncode(verifier) +
        "&grant_type=authorization_code";

    HttpResponse hr;
    std::wstring httpErr;
    if (!WinHttpRequestSimple(L"oauth2.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"POST", L"/token", L"Content-Type: application/x-www-form-urlencoded\r\n",
            form.data(), static_cast<DWORD>(form.size()), hr, httpErr)) {
        outError = httpErr;
        return false;
    }

    if (hr.statusCode < 200 || hr.statusCode >= 300) {
        outError = L"Token exchange failed (HTTP " + std::to_wstring(hr.statusCode) + L"): " + Utf8ToWideGp(hr.body);
        return false;
    }

    std::string refreshToken;
    if (!ExtractJsonStringField(hr.body, "refresh_token", refreshToken) || refreshToken.empty()) {
        outError = L"Google did not return a refresh_token. Revoke prior app access in your Google Account and retry.";
        return false;
    }

    if (!SaveRefreshToken(refreshToken)) {
        outError = L"Failed to save DPAPI-encrypted Google Photos refresh token.";
        return false;
    }
    return true;
}

bool GooglePhotosClient::RefreshAccessToken(
    const std::wstring& clientId,
    const std::wstring& clientSecret,
    std::string& outAccessToken,
    std::wstring& outError)
{
    std::string refreshToken = LoadRefreshToken();
    if (refreshToken.empty()) {
        outError = L"Not signed in to Google Photos. Sign in via Settings first.";
        return false;
    }
    if (clientId.empty()) {
        outError = L"Missing Google OAuth Client ID.";
        return false;
    }

    std::string form =
        "client_id=" + UrlEncode(WideToUtf8Gp(clientId)) +
        (clientSecret.empty() ? "" : ("&client_secret=" + UrlEncode(WideToUtf8Gp(clientSecret)))) +
        "&refresh_token=" + UrlEncode(refreshToken) +
        "&grant_type=refresh_token";

    HttpResponse hr;
    if (!WinHttpRequestSimple(L"oauth2.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"POST", L"/token", L"Content-Type: application/x-www-form-urlencoded\r\n",
            form.data(), static_cast<DWORD>(form.size()), hr, outError)) {
        return false;
    }
    if (hr.statusCode < 200 || hr.statusCode >= 300 ||
        !ExtractJsonStringField(hr.body, "access_token", outAccessToken) || outAccessToken.empty()) {
        outError = L"OAuth token refresh failed (HTTP " + std::to_wstring(hr.statusCode) + L"): " + Utf8ToWideGp(hr.body);
        return false;
    }
    return true;
}

bool GooglePhotosClient::CreateAlbum(
    const std::string& accessToken,
    const std::string& title,
    std::string& outAlbumId,
    std::wstring& outError)
{
    std::string body = "{\"album\":{\"title\":\"" + JsonEscapeGp(title) + "\"}}";
    std::wstring hdrs = L"Authorization: Bearer " + Utf8ToWideGp(accessToken) +
                        L"\r\nContent-Type: application/json\r\n";

    HttpResponse hr;
    if (!WinHttpRequestSimple(L"photoslibrary.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"POST", L"/v1/albums", hdrs, body.data(), static_cast<DWORD>(body.size()), hr, outError)) {
        return false;
    }
    if (hr.statusCode < 200 || hr.statusCode >= 300 ||
        !ExtractJsonStringField(hr.body, "id", outAlbumId) || outAlbumId.empty()) {
        outError = L"Failed to create Google Photos album (HTTP " + std::to_wstring(hr.statusCode) + L"): " + Utf8ToWideGp(hr.body);
        return false;
    }
    return true;
}

namespace {

std::wstring AlbumCacheFilePath() {
    std::wstring tok = GooglePhotosClient::TokenFilePath();
    auto slash = tok.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? L"gphotos_albums.ini" : (tok.substr(0, slash) + L"\\gphotos_albums.ini");
}

std::string LookupCachedAlbumId(const std::string& title) {
    std::ifstream f(AlbumCacheFilePath());
    if (!f.is_open()) return {};
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (line.substr(0, eq) == title) {
            std::string id = line.substr(eq + 1);
            while (!id.empty() && (id.back() == '\r' || id.back() == '\n')) id.pop_back();
            return id;
        }
    }
    return {};
}

void SaveCachedAlbumId(const std::string& title, const std::string& albumId) {
    if (title.empty() || albumId.empty()) return;
    std::vector<std::string> lines;
    {
        std::ifstream f(AlbumCacheFilePath());
        std::string line;
        while (std::getline(f, line)) {
            auto eq = line.find('=');
            if (eq != std::string::npos && line.substr(0, eq) != title) {
                lines.push_back(line);
            }
        }
    }
    lines.push_back(title + "=" + albumId);
    std::ofstream f(AlbumCacheFilePath(), std::ios::out | std::ios::trunc);
    for (const auto& l : lines) f << l << "\n";
}

std::string FindAlbumIdInListJson(const std::string& json, const std::string& targetTitle) {
    size_t pos = json.find("\"albums\"");
    if (pos == std::string::npos) return {};
    pos = json.find('[', pos);
    if (pos == std::string::npos) return {};
    while (pos < json.size()) {
        size_t objStart = json.find('{', pos);
        if (objStart == std::string::npos) break;
        int depth = 0;
        bool inStr = false;
        size_t objEnd = objStart;
        for (; objEnd < json.size(); ++objEnd) {
            char c = json[objEnd];
            if (c == '"' && (objEnd == 0 || json[objEnd - 1] != '\\')) inStr = !inStr;
            else if (!inStr) {
                if (c == '{') depth++;
                else if (c == '}') {
                    depth--;
                    if (depth == 0) break;
                }
            }
        }
        if (objEnd >= json.size()) break;
        std::string obj = json.substr(objStart, objEnd - objStart + 1);
        std::string t, id;
        if (ExtractJsonStringField(obj, "title", t) && ExtractJsonStringField(obj, "id", id)) {
            if (t == targetTitle && !id.empty()) return id;
        }
        pos = objEnd + 1;
    }
    return {};
}

} // namespace

bool GooglePhotosClient::FindOrCreateAlbum(
    const std::string& accessToken,
    const std::string& title,
    std::string& outAlbumId,
    bool& outCreatedNew,
    std::wstring& outError)
{
    outCreatedNew = false;

    // 1. Check remote app-created albums list first (up to 50 recent albums)
    std::wstring hdrs = L"Authorization: Bearer " + Utf8ToWideGp(accessToken) + L"\r\n";
    HttpResponse listResp;
    std::wstring listErr;
    if (WinHttpRequestSimple(L"photoslibrary.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"GET", L"/v1/albums?pageSize=50", hdrs, nullptr, 0, listResp, listErr) &&
        listResp.statusCode >= 200 && listResp.statusCode < 300)
    {
        std::string found = FindAlbumIdInListJson(listResp.body, title);
        if (!found.empty()) {
            outAlbumId = found;
            SaveCachedAlbumId(title, found);
            return true;
        }
    }

    // 2. Fallback to local cache if list API was unavailable or scope didn't include readonly.appcreateddata
    std::string cached = LookupCachedAlbumId(title);
    if (!cached.empty()) {
        outAlbumId = cached;
        return true;
    }

    // 3. Create new album and cache its ID
    if (CreateAlbum(accessToken, title, outAlbumId, outError)) {
        outCreatedNew = true;
        SaveCachedAlbumId(title, outAlbumId);
        return true;
    }
    return false;
}

bool GooglePhotosClient::UploadFileResumable(
    const std::string& accessToken,
    const std::wstring& filePath,
    const std::string& mimeType,
    const std::string& uploadFileName,
    std::string& outUploadToken,
    const std::function<void(uint64_t bytesSent, uint64_t totalBytes)>& onBytes,
    const std::atomic<bool>& cancelFlag,
    std::wstring& outError)
{
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        outError = L"Could not open file for upload: " + filePath;
        return false;
    }

    LARGE_INTEGER fileSizeLi{};
    if (!GetFileSizeEx(hFile, &fileSizeLi) || fileSizeLi.QuadPart <= 0) {
        CloseHandle(hFile);
        outError = L"Empty or unreadable file: " + filePath;
        return false;
    }
    const uint64_t totalBytes = static_cast<uint64_t>(fileSizeLi.QuadPart);

    // 1. Start resumable upload session
    std::wstring startHdrs =
        L"Authorization: Bearer " + Utf8ToWideGp(accessToken) + L"\r\n" +
        L"Content-Type: application/octet-stream\r\n" +
        L"X-Goog-Upload-Command: start\r\n" +
        L"X-Goog-Upload-Content-Type: " + Utf8ToWideGp(mimeType) + L"\r\n" +
        L"X-Goog-Upload-File-Name: " + Utf8ToWideGp(uploadFileName) + L"\r\n" +
        L"X-Goog-Upload-Protocol: resumable\r\n" +
        L"X-Goog-Upload-Raw-Size: " + std::to_wstring(totalBytes) + L"\r\n";

    HttpResponse startResp;
    if (!WinHttpRequestSimple(L"photoslibrary.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"POST", L"/v1/uploads", startHdrs, nullptr, 0, startResp, outError)) {
        CloseHandle(hFile);
        return false;
    }
    if (startResp.statusCode < 200 || startResp.statusCode >= 300 || startResp.uploadUrl.empty()) {
        CloseHandle(hFile);
        outError = L"Resumable upload start failed (HTTP " + std::to_wstring(startResp.statusCode) + L"): " + Utf8ToWideGp(startResp.body);
        return false;
    }

    // Crack the returned upload URL
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{}, pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(startResp.uploadUrl.c_str(), 0, 0, &uc)) {
        CloseHandle(hFile);
        outError = L"Invalid upload URL returned by Google Photos.";
        return false;
    }
    std::wstring uploadHost(hostBuf);
    std::wstring uploadPath(pathBuf);

    // Determine chunk size (multiple of granularity if provided, default 8 MB)
    uint64_t chunkSize = 8ULL * 1024ULL * 1024ULL;
    if (startResp.chunkGranularity > 0) {
        uint64_t mult = std::max<uint64_t>(1ULL, chunkSize / startResp.chunkGranularity);
        chunkSize = mult * startResp.chunkGranularity;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(std::min<uint64_t>(chunkSize, totalBytes)));
    uint64_t offset = 0;

    while (offset < totalBytes) {
        if (cancelFlag.load()) {
            CloseHandle(hFile);
            outError = L"Upload cancelled.";
            return false;
        }

        DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(chunkSize, totalBytes - offset));
        DWORD bytesRead = 0;
        if (!ReadFile(hFile, buf.data(), toRead, &bytesRead, nullptr) || bytesRead == 0) {
            CloseHandle(hFile);
            outError = L"Failed reading file during upload.";
            return false;
        }
        bool isFinal = (offset + bytesRead >= totalBytes);
        std::wstring cmd = isFinal ? L"upload, finalize" : L"upload";
        std::wstring chunkHdrs =
            L"Authorization: Bearer " + Utf8ToWideGp(accessToken) + L"\r\n" +
            L"X-Goog-Upload-Command: " + cmd + L"\r\n" +
            L"X-Goog-Upload-Offset: " + std::to_wstring(offset) + L"\r\n";

        HttpResponse chunkResp;
        if (!WinHttpRequestSimple(uploadHost, uc.nPort, uc.nScheme == INTERNET_SCHEME_HTTPS,
                L"POST", uploadPath, chunkHdrs, buf.data(), bytesRead, chunkResp, outError)) {
            CloseHandle(hFile);
            return false;
        }

        if (chunkResp.statusCode < 200 || chunkResp.statusCode >= 300) {
            CloseHandle(hFile);
            outError = L"Chunk upload failed (HTTP " + std::to_wstring(chunkResp.statusCode) + L"): " + Utf8ToWideGp(chunkResp.body);
            return false;
        }

        offset += bytesRead;
        if (onBytes) onBytes(offset, totalBytes);

        if (isFinal) {
            outUploadToken = chunkResp.body;
            while (!outUploadToken.empty() && (outUploadToken.back() == '\r' || outUploadToken.back() == '\n')) {
                outUploadToken.pop_back();
            }
        }
    }

    CloseHandle(hFile);
    if (outUploadToken.empty()) {
        outError = L"Google Photos upload did not return an uploadToken.";
        return false;
    }
    return true;
}

bool GooglePhotosClient::BatchCreateMediaItem(
    const std::string& accessToken,
    const std::string& albumId,
    const std::string& uploadToken,
    const std::string& fileName,
    const std::string& description,
    std::wstring& outError)
{
    std::string body = BuildBatchCreateJson(albumId, uploadToken, fileName, description);
    std::wstring hdrs = L"Authorization: Bearer " + Utf8ToWideGp(accessToken) +
                        L"\r\nContent-Type: application/json\r\n";

    HttpResponse hr;
    if (!WinHttpRequestSimple(L"photoslibrary.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true,
            L"POST", L"/v1/mediaItems:batchCreate", hdrs, body.data(), static_cast<DWORD>(body.size()), hr, outError)) {
        return false;
    }
    if (hr.statusCode < 200 || hr.statusCode >= 300) {
        outError = L"mediaItems:batchCreate failed (HTTP " + std::to_wstring(hr.statusCode) + L"): " + Utf8ToWideGp(hr.body);
        return false;
    }

    // Verify nested status code wasn't an error (Google returns HTTP 200 with per-item status)
    if (hr.body.find("\"code\"") != std::string::npos && hr.body.find("\"message\"") != std::string::npos) {
        std::string msg;
        if (ExtractJsonStringField(hr.body, "message", msg) && msg != "Success" && msg != "OK") {
            outError = L"Google Photos rejected item: " + Utf8ToWideGp(msg);
            return false;
        }
    }
    return true;
}

bool GooglePhotosClient::TranscodeSceneToMp4(
    const std::wstring& ffmpegExe,
    const std::wstring& inputAvi,
    const std::wstring& outputMp4,
    const DvDateTime& recDateTime,
    const std::atomic<bool>& cancelFlag,
    std::wstring& outError)
{
    if (ffmpegExe.empty()) {
        outError = L"FFmpeg executable not found.";
        return false;
    }

    std::wstring args = L"\"" + ffmpegExe + L"\" -y -hide_banner -loglevel error -i \"" + inputAvi +
                        L"\" -vf bwdif=mode=frame -c:v libx264 -crf 18 -preset medium -pix_fmt yuv420p"
                        L" -c:a aac -b:a 192k -movflags +faststart";
    std::string utcIso = FormatUtcIso8601(recDateTime);
    if (!utcIso.empty()) {
        args += L" -metadata creation_time=\"" + Utf8ToWideGp(utcIso) + L"\"";
    }
    args += L" \"" + outputMp4 + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &args[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        outError = L"Failed to launch ffmpeg.exe (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    while (WaitForSingleObject(pi.hProcess, 150) == WAIT_TIMEOUT) {
        if (cancelFlag.load()) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            DeleteFileW(outputMp4.c_str());
            outError = L"Transcode cancelled.";
            return false;
        }
    }

    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exitCode != 0 || GetFileAttributesW(outputMp4.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outError = L"FFmpeg MP4 transcode failed (exit code " + std::to_wstring(exitCode) + L").";
        return false;
    }
    return true;
}

GooglePhotosUploadResult GooglePhotosClient::UploadScenes(
    const CaptureConfig& config,
    const std::wstring& albumTitle,
    const std::vector<SceneSegment>& scenes,
    ProgressCallback onProgress,
    LogCallback onLog,
    const std::atomic<bool>& cancelFlag)
{
    GooglePhotosUploadResult res;

    std::vector<SceneSegment> validScenes;
    for (const auto& s : scenes) {
        if (!s.outputPath.empty() && GetFileAttributesW(s.outputPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            validScenes.push_back(s);
        }
    }
    if (validScenes.empty()) {
        res.errorMessage = L"No scene video files found to upload.";
        return res;
    }

    std::string accessToken;
    std::wstring err;
    if (!RefreshAccessToken(config.googleClientId, config.googleClientSecret, accessToken, err)) {
        res.errorMessage = err;
        return res;
    }

    std::wstring effectiveAlbum = !config.googlePhotosAlbumName.empty() ? config.googlePhotosAlbumName : albumTitle;
    if (config.googlePhotosCreateAlbum && !effectiveAlbum.empty()) {
        std::string albumId;
        bool createdNew = false;
        if (FindOrCreateAlbum(accessToken, WideToUtf8Gp(effectiveAlbum), albumId, createdNew, err)) {
            res.albumId = albumId;
            if (onLog) {
                onLog(std::wstring(createdNew ? L"Created" : L"Using existing") + L" Google Photos album: " + effectiveAlbum, false);
            }
        } else if (onLog) {
            onLog(L"Album creation skipped (" + err + L") — uploading to library.", true);
        }
    }

    std::wstring ffmpegExe = config.googlePhotosTranscodeMp4
        ? FindFfmpegExecutable(config.ffmpegPath) : std::wstring{};
    if (config.googlePhotosTranscodeMp4 && ffmpegExe.empty() && onLog) {
        onLog(L"FFmpeg not found in PATH — uploading scene AVI files directly.", false);
    }

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);

    const size_t total = validScenes.size();
    for (size_t i = 0; i < total; ++i) {
        if (cancelFlag.load()) {
            res.errorMessage = L"Google Photos upload cancelled.";
            return res;
        }

        const auto& sc = validScenes[i];
        std::wstring srcFile = sc.outputPath;
        std::wstring uploadPath = srcFile;
        std::wstring tempMp4;
        std::string mime = "video/avi";

        std::wstring ext = ExtensionLower(srcFile);
        if (ext == L".mp4" || ext == L".m4v") mime = "video/mp4";
        else if (ext == L".m2t" || ext == L".mts") mime = "video/mp2t";
        else if (ext == L".dv") {
            // Raw .dv requires FFmpeg transcode for Google Photos; skip if FFmpeg missing
            if (ffmpegExe.empty()) {
                if (onLog) onLog(L"Skipping raw .dv without FFmpeg: " + FileNameFromPath(srcFile), true);
                res.skippedCount++;
                continue;
            }
        }

        if (!ffmpegExe.empty() && ext != L".mp4" && ext != L".m4v") {
            std::wstring baseName = FileNameFromPath(srcFile);
            auto dot = baseName.find_last_of(L'.');
            if (dot != std::wstring::npos) baseName = baseName.substr(0, dot);
            tempMp4 = std::wstring(tempDir) + baseName + L"_gphotos_tmp.mp4";

            if (onProgress) {
                onProgress(static_cast<double>(i) / static_cast<double>(total),
                    L"Transcoding scene " + std::to_wstring(i + 1) + L"/" + std::to_wstring(total) + L" to MP4...");
            }
            if (TranscodeSceneToMp4(ffmpegExe, srcFile, tempMp4, sc.recDateTime, cancelFlag, err)) {
                uploadPath = tempMp4;
                mime = "video/mp4";
            } else {
                if (cancelFlag.load()) {
                    res.errorMessage = L"Upload cancelled.";
                    return res;
                }
                if (onLog) onLog(L"FFmpeg transcode failed (" + err + L") — uploading AVI directly.", true);
                tempMp4.clear();
            }
        }

        std::string uploadName = WideToUtf8Gp(FileNameFromPath(uploadPath));
        std::string uploadToken;
        auto onBytes = [&](uint64_t sent, uint64_t tot) {
            if (!onProgress || tot == 0) return;
            double itemFrac = static_cast<double>(sent) / static_cast<double>(tot);
            double overall = (static_cast<double>(i) + itemFrac) / static_cast<double>(total);
            onProgress(overall, L"Uploading scene " + std::to_wstring(i + 1) + L"/" + std::to_wstring(total) +
                L" (" + std::to_wstring(static_cast<int>(itemFrac * 100.0)) + L"%)...");
        };

        bool okUp = UploadFileResumable(accessToken, uploadPath, mime, uploadName, uploadToken, onBytes, cancelFlag, err);
        if (!tempMp4.empty()) DeleteFileW(tempMp4.c_str());

        if (!okUp) {
            res.failedCount++;
            if (onLog) onLog(L"Upload failed for " + FileNameFromPath(srcFile) + L": " + err, true);
            continue;
        }

        std::ostringstream desc;
        desc << "MiniDV Transfer";
        if (sc.recDateTime.valid) desc << " | Recorded: " << sc.recDateTime.ToDisplayString();
        if (sc.startTimecode.valid) desc << " | TC: " << sc.startTimecode.ToString();

        if (BatchCreateMediaItem(accessToken, res.albumId, uploadToken, uploadName, desc.str(), err)) {
            res.uploadedCount++;
            if (onLog) onLog(L"Uploaded to Google Photos: " + FileNameFromPath(uploadPath), false);
        } else {
            res.failedCount++;
            if (onLog) onLog(L"Google Photos registration failed for " + FileNameFromPath(uploadPath) + L": " + err, true);
        }
    }

    res.success = (res.uploadedCount > 0 && res.failedCount == 0);
    if (res.uploadedCount == 0 && res.failedCount > 0 && res.errorMessage.empty()) {
        res.errorMessage = L"All scene uploads failed — see log for details.";
    }
    return res;
}

} // namespace dv
